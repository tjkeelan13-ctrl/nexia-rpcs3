#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace uwp_work
{
	// Only the graphics driver call is timed. GLSL compilation, time
	// waiting for a worker, compute pipelines and callbacks are separate.
	struct pipeline_sample
	{
		std::uint32_t active{}, peak{}, oldest_ms{}, longest_ms{}, completed{}, deferred{}, queued{}, peak_queued{};
	};

	class pipeline_activity
	{
		using count = std::atomic<std::uint32_t>;
		using stamp = std::atomic<std::uint64_t>;
		static_assert(stamp::is_always_lock_free);
		// The automatic pool tops out at twelve workers. Extra slots cover
		// inline calls. On overflow count the call without blocking it.
		std::array<stamp, 32> starts{};
		count active{}, peak{}, longest{}, completed{}, deferred{}, queued{}, peak_queued{};

		static void raise(count& value, std::uint32_t n)
		{
			auto seen = value.load(std::memory_order_relaxed);
			while (seen < n && !value.compare_exchange_weak(seen, n, std::memory_order_relaxed)) {}
		}

		static std::uint32_t elapsed(std::uint64_t then, std::uint64_t now)
		{
			if (now <= then) return 0;
			return now - then > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(now - then);
		}

	public:
		struct ticket
		{
			std::uint64_t start;
			unsigned slot;
		};

		// Before the new device's workers start. Never reset on a pool
		// resize or on shutdown: a final diagnostic can follow a clean quit.
		void reset()
		{
			peak.store(0, std::memory_order_relaxed);
			longest.store(0, std::memory_order_relaxed);
			completed.store(0, std::memory_order_relaxed);
			deferred.store(0, std::memory_order_relaxed);
			queued.store(0, std::memory_order_relaxed);
			peak_queued.store(0, std::memory_order_relaxed);
		}

		ticket enter(std::uint64_t now)
		{
			unsigned i = 0;
			for (; i < starts.size(); ++i)
			{
				if (starts[i].load(std::memory_order_relaxed)) continue;
				std::uint64_t empty = 0;
				if (starts[i].compare_exchange_strong(empty, now + 1, std::memory_order_relaxed)) break;
			}
			raise(peak, active.fetch_add(1, std::memory_order_relaxed) + 1);
			return {now, i};
		}

		void leave(ticket call, std::uint64_t now)
		{
			if (call.slot < starts.size()) starts[call.slot].store(0, std::memory_order_relaxed);
			active.fetch_sub(1, std::memory_order_relaxed);
			raise(longest, elapsed(call.start, now));
			completed.fetch_add(1, std::memory_order_relaxed);
		}

		void queue_size(std::uint32_t n)
		{
			queued.store(n, std::memory_order_relaxed);
			raise(peak_queued, n);
		}

		void defer() { deferred.fetch_add(1, std::memory_order_relaxed); }

		// A lock-free sample, so a driver call can finish as we read it.
		// Never expose a timestamp or a thread identifier to diagnostics.
		pipeline_sample snapshot(std::uint64_t now) const
		{
			pipeline_sample result{};
			result.active = active.load(std::memory_order_relaxed);
			result.peak = peak.load(std::memory_order_relaxed);
			result.longest_ms = longest.load(std::memory_order_relaxed);
			result.completed = completed.load(std::memory_order_relaxed);
			result.deferred = deferred.load(std::memory_order_relaxed);
			result.queued = queued.load(std::memory_order_relaxed);
			result.peak_queued = peak_queued.load(std::memory_order_relaxed);
			if (result.active)
			{
				for (const auto& marker : starts)
				{
					const auto start = marker.load(std::memory_order_relaxed);
					const auto age = start ? elapsed(start - 1, now) : 0;
					if (age > result.oldest_ms) result.oldest_ms = age;
				}
			}
			return result;
		}
	};

	inline pipeline_activity graphics;

	class graphics_call
	{
		static std::uint64_t millis()
		{
			using namespace std::chrono;
			return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
		}
		const pipeline_activity::ticket token = graphics.enter(millis());

	public:
		graphics_call() = default;
		graphics_call(const graphics_call&) = delete;
		~graphics_call() { graphics.leave(token, millis()); }
	};
}
