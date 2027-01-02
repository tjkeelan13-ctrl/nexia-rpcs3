#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace uwp_queue_trace
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using sample = std::array<word, 6>;
	enum class source : unsigned { vblank, mix, none };
	inline thread_local source active = source::none;

	// A wake is only a hint. The sender must reacquire and revalidate
	// its context and perform the real send even after a notification.
	// Never take a queue, scheduler or context lock while holding gate.
	class space_signal
	{
		std::atomic<word> sequence{};
		std::mutex gate;
		std::condition_variable changed;
	public:
		word ticket() const noexcept { return sequence.load(std::memory_order_acquire); }

		void signal()
		{
			{
				std::lock_guard lock(gate);
				sequence.fetch_add(1, std::memory_order_release);
			}
			changed.notify_all();
		}

		bool wait(word before)
		{
			std::unique_lock lock(gate);
			return changed.wait_for(lock, std::chrono::milliseconds(12), [&]{ return before != ticket(); });
		}
	};

	inline space_signal blank_space;
	inline std::atomic<word> notified{}, expired{};

	inline void wait_for_blank(word before)
	{
		const bool woke = blank_space.wait(before);
		(woke ? notified : expired).fetch_add(1, std::memory_order_relaxed);
	}

	// The PPU last given an event on a full VBlank queue is a useful
	// candidate, not necessarily the next consumer. No thread pointers or
	// additional locks. A later full queue supersedes an earlier observation.
	struct receiver_observer
	{
		std::atomic<wide> live{};
		std::atomic<word> peak{};

		static word milliseconds() noexcept
		{
			using namespace std::chrono;
			return static_cast<word>(duration_cast<std::chrono::milliseconds>(steady_clock::now().time_since_epoch()).count());
		}

		wide begin(word id, word now = milliseconds()) noexcept
		{
			const wide ticket = (wide{now} << 32) | id;
			live.store(ticket, std::memory_order_relaxed);
			return ticket;
		}

		void end(wide ticket) noexcept
		{
			if (ticket) live.compare_exchange_strong(ticket, 0, std::memory_order_relaxed);
		}

		// The ID stays in process. Publish only the sampled age in ms,
		// highest one-based bit of the waiting call mask, and state bits.
		struct scan
		{
			wide ticket;
			word state{};
			word id() const noexcept { return static_cast<word>(ticket); }
			void match(bool waiting, bool suspended, bool paused, bool signaled,
				bool memory, bool stopped, word calls) noexcept
			{
				state = 2u | (word{waiting} << 2) | (word{suspended} << 3) |
					(word{paused} << 4) | (word{signaled} << 5) | (word{memory} << 6) |
					(word{stopped} << 7) | (static_cast<word>(std::bit_width(calls)) << 8);
			}
		};

		scan snapshot() const noexcept { return {live.load(std::memory_order_relaxed)}; }

		void observe(scan sample, wide now) noexcept
		{
			if (!sample.ticket || sample.ticket != live.load(std::memory_order_relaxed)) return;
			const word age = static_cast<word>(now) - static_cast<word>(sample.ticket >> 32);
			// The queue may have filled after the shell sampled its clock.
			if (!age || age > INT32_MAX) return;
			const word value = ((age > 0x3ffffu ? 0x3ffffu : age) << 14) |
				sample.state | word{sample.id() != 0};
			auto old = peak.load(std::memory_order_relaxed);
			while ((old >> 14) < (value >> 14) &&
				!peak.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
		}

		word read(bool consume) noexcept
		{
			return consume ? peak.exchange(0, std::memory_order_relaxed) : peak.load(std::memory_order_relaxed);
		}
	};

	inline receiver_observer receiver_peak;

	// Classify only the producer's send. Do not infer the event type from
	// a queue name, payload, user-supplied key or emulated address.
	class source_scope
	{
		const source prior = active;
	public:
		explicit source_scope(source kind) noexcept { active = kind; }
		source_scope(const source_scope&) = delete;
		source_scope& operator=(const source_scope&) = delete;
		~source_scope() { active = prior; }
	};

	namespace detail
	{
		struct totals
		{
			std::atomic<word> started{};
			std::atomic<wide> completed{};

			void record(wide elapsed) noexcept
			{
				const auto duration = elapsed > UINT32_MAX ? UINT32_MAX : static_cast<word>(elapsed);
				auto old = completed.load(std::memory_order_relaxed);
				// Keep the count and peak in the same reporting window.
				for (;;)
				{
					const auto peak = static_cast<word>(old);
					const wide next = (((old >> 32) + 1) << 32) | (duration > peak ? duration : peak);
					if (completed.compare_exchange_weak(old, next, std::memory_order_relaxed)) return;
				}
			}
		};
		inline std::array<totals, 2> counts{};
	}

	// Local to a PPU queue, protected by its existing mutex. The first
	// rejected send starts one interval. Later attempts leave it intact.
	// Never serialize these host observations into a guest savestate.
	struct pending
	{
		std::array<wide, 2> since{};
		wide watch{};
		word last_receiver{};

		~pending() { receiver_peak.end(watch); }

		void release_blank()
		{
			receiver_peak.end(watch);
			watch = 0;
			blank_space.signal();
		}

		void discard()
		{
			if (since[0]) release_blank();
			last_receiver = 0;
			since = {};
		}

		template <typename Clock>
		void full(Clock now) noexcept
		{
			if (active == source::none) return;
			const auto index = static_cast<unsigned>(active);
			if (since[index]) return;
			since[index] = now() + 1; // A zero clock value is valid.
			if (!index) watch = receiver_peak.begin(last_receiver);
			detail::counts[index].started.fetch_add(1, std::memory_order_relaxed);
		}

		template <typename Clock>
		void removed(Clock now, word id = 0) noexcept
		{
			last_receiver = id;
			if (!(since[0] | since[1])) return;
			const wide end = now();
			if (since[0]) release_blank();
			for (unsigned i = 0; i < since.size(); ++i)
			{
				if (!since[i]) continue;
				const wide begin = since[i] - 1;
				since[i] = 0;
				if (end >= begin) detail::counts[i].record(end - begin);
			}
		}
	};

	// One reader. Per source (VBlank, MIX), report intervals started,
	// intervals ended by a PPU receive, and peak time to free space in us.
	// A forced discard isn't a receive. Starts may span sample boundaries.
	inline sample take() noexcept
	{
		sample out{};
		for (unsigned i = 0; i < detail::counts.size(); ++i)
		{
			auto& c = detail::counts[i];
			out[3 * i] = c.started.exchange(0, std::memory_order_relaxed);
			const wide pair = c.completed.exchange(0, std::memory_order_relaxed);
			out[3 * i + 1] = static_cast<word>(pair >> 32);
			out[3 * i + 2] = static_cast<word>(pair);
		}
		return out;
	}
}
