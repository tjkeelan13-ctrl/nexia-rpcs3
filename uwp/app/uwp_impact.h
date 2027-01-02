#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string_view>

// MK9 can drop to the dashboard between two monitor polls. Record only
// fixed categories. A motor command is a timing clue, not a detected hit.
namespace uwp_impact
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	constexpr word tag = 0x48000000;
	constexpr bool tracked(word game) noexcept { return game == 5 || game == 6; }
	constexpr bool tagged(word value) noexcept
	{
		return (value & 0xf8000000u) == tag && ((value & 3) == 1 || (value & 3) == 2);
	}

	// One aligned store. A torn, stale or partial record is never evidence.
	struct record
	{
		char id[32];
		alignas(8) wide value;
	};
	static_assert(sizeof(record) == 40 && std::atomic_ref<wide>::is_always_lock_free);
	constexpr wide checked(word value) noexcept { return (wide(~value) << 32) | value; }
	constexpr word unpack(const record& r, std::string_view id) noexcept
	{
		const auto v = static_cast<word>(r.value);
		return std::string_view(r.id, 32) == id && checked(v) == r.value && tagged(v) ? v : 0;
	}

	enum class motor : word { idle, starting, applied, rejected, stopping, stopped, stop_failed, guest_requested };
	struct sample
	{
		word config{}, ports{}, age{}, error{}, since_error{}, work{}, display{};
		motor feedback{};

		constexpr word pack() const noexcept
		{
			return config | (word(feedback) << 6) | (age << 9) | (error << 13) |
				(since_error << 18) | (work << 21) | (display << 24);
		}
		void frame(bool pending, bool optimizing, bool pipeline) noexcept
		{
			work = word(pending) | (word(optimizing) << 1) | (word(pipeline) << 2);
			if (feedback != motor::idle && age < 15) ++age;
			if (error && since_error < 7) ++since_error;
		}
		// XInput serializes calls under the pad lock. Ignore routine zero
		// writes, including those sent to other controllers.
		bool request(word slot, bool on) noexcept
		{
			if (slot >= 32 || (!on && !(ports & (1u << slot)))) return false;
			if (on)
			{
				ports |= 1u << slot;
				age = 0;
			}
			else ports &= ~(1u << slot);
			feedback = on ? motor::starting : motor::stopping;
			return true;
		}
		void returned(bool ok) noexcept
		{
			if (feedback == motor::starting) feedback = ok ? motor::applied : motor::rejected;
			else if (feedback == motor::stopping) feedback = ok ? motor::stopped : motor::stop_failed;
		}
	};

	// Keep motor transitions ordered. Frame and error updates skip contention.
	// Never hold this guard across controller calls, logs or mapping changes.
	class recorder
	{
		std::mutex guard;
		std::atomic<word> epoch{}, latest{};
		word sequence{};
		record* mapped{};
		sample current{};

		template<bool transition = false, typename F>
		word update(word ticket, F change)
		{
			if (!ticket) return 0;
			std::unique_lock lock(guard, std::defer_lock);
			if constexpr (transition) lock.lock();
			else if (!lock.try_lock()) return 0;
			if (epoch.load(std::memory_order_relaxed) != ticket || !change(current)) return 0;
			publish();
			return ticket;
		}
		void publish()
		{
			const auto v = current.pack();
			latest.store(v, std::memory_order_relaxed);
			if (mapped) std::atomic_ref<wide>(mapped->value).store(checked(v), std::memory_order_relaxed);
		}
	public:
		word active() const noexcept { return epoch.load(std::memory_order_acquire); }
		// A fatal callback cannot take the guard. Reject subsequent
		// writes, including shutdown rumble cancellation, until detach.
		void freeze() noexcept { epoch.store(0, std::memory_order_release); }
		word read() const noexcept { return latest.load(std::memory_order_relaxed); }
		void begin(record* file, word game, word block, word decoder)
		{
			std::lock_guard lock(guard);
			if (!tracked(game)) return;
			mapped = file;
			current = {};
			current.config = tag | (game - 4) | ((block & 3) << 2) | ((decoder & 3) << 4);
			publish();
			if (!++sequence) ++sequence;
			epoch.store(sequence, std::memory_order_release);
		}
		record* detach()
		{
			std::lock_guard lock(guard);
			epoch.store(0, std::memory_order_release);
			latest.store(0, std::memory_order_relaxed);
			auto* old = mapped;
			mapped = nullptr;
			return old;
		}
		void frame(word ticket, bool pending, bool optimizing, bool pipeline)
		{
			update(ticket, [&](sample& s) { s.frame(pending, optimizing, pipeline); return true; });
		}
		// The host pad thread rate-limits vibration writes. Record a validated
		// guest request immediately without claiming a host call took place.
		void guest_request(bool on)
		{
			if (!on) return;
			update<true>(active(), [](sample& s)
			{
				if (s.feedback == motor::starting || s.feedback == motor::stopping) return false;
				s.feedback = motor::guest_requested;
				s.age = 0;
				return true;
			});
		}
		word request(word slot, bool on)
		{
			return update<true>(active(), [&](sample& s) { return s.request(slot, on); });
		}
		void returned(word ticket, bool ok)
		{
			update<true>(ticket, [&](sample& s) { s.returned(ok); return true; });
		}
		void shell(word phase)
		{
			update(active(), [&](sample& s) { s.display = phase & 7; return true; });
		}
		void error(word family)
		{
			update(active(), [&](sample& s)
			{
				if (family >= 31) return false;
				s.error = family + 1;
				s.since_error = 0;
				return true;
			});
		}
	};
	inline recorder events;
}
