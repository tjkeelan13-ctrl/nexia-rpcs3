#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_writer_timing
{
	using word = std::uint32_t;
	using us = std::uint64_t;
	using sample = std::array<word, 10>;

	enum metric : unsigned
	{
		onsets, whole, late, graphics, wrap_pressure, mix_pressure,
		failed_hold, next_index, eight_slots, peak_us
	};

	// Report counts by committed mixer slot, not by tag poll or port.
	// A running gap stays with the mixer across report boundaries. The
	// frame thread only consumes totals. No samples or identifiers leave.
	inline std::array<std::atomic<word>, 10> totals{};
	inline sample take()
	{
		sample out{};
		for (unsigned i = 0; i < out.size(); ++i)
			if (totals[i].load(std::memory_order_relaxed))
				out[i] = totals[i].exchange(0, std::memory_order_relaxed);
		return out;
	}

	struct tracker
	{
		static constexpr unsigned ports = 8;
		struct gap { us begin{}; word slots{}; };
		std::array<gap, ports> gaps{};
		word audible{}, open{}, failed{};
		bool delayed{};

		void reset()
		{
			audible = open = failed = 0;
			delayed = false;
		}

		void commit(us now, word active, word starts, word missing, word sound,
			word held, us opened, bool near_wrap, bool pressure, bool pending)
		{
			const bool woke_late = delayed;
			delayed = false;
			missing &= active;
			sound &= active & ~missing;
			const word continuing = active & ~starts;
			const word onset = audible & continuing & missing;
			audible = sound;
			open &= continuing;
			if (!open && !missing) return;

			const auto count = [](unsigned i) { totals[i].fetch_add(1, std::memory_order_relaxed); };
			if (missing && near_wrap) count(wrap_pressure);
			if (missing && pressure) count(mix_pressure);
			if (onset)
			{
				count(onsets);
				if (missing == active) count(whole);
				if (woke_late) count(late);
				if (pending) count(graphics);
				if (held & onset) count(failed_hold);
			}

			// Count a return only on the same port. A supplied silent
			// slot, stop or restart ends the episode without a recovery.
			if (failed & open & sound) count(next_index);
			failed = held & onset;
			open |= onset;
			bool eight = false;
			us peak = 0;
			for (unsigned i = 0; i < ports && open; ++i)
			{
				const word bit = 1u << i;
				if (!(open & bit)) continue;
				auto& g = gaps[i];
				if (onset & bit)
				{
					g = {(held & bit) && opened <= now ? opened : now, 1};
				}
				else if (missing & bit)
				{
					if (g.slots < 9) ++g.slots;
				}
				else if (sound & bit)
				{
					eight |= g.slots == 8;
					if (now >= g.begin && now - g.begin > peak) peak = now - g.begin;
				}
			}
			open &= missing;
			if (eight) count(eight_slots);
			if (peak)
			{
				const word value = peak > UINT32_MAX ? UINT32_MAX : static_cast<word>(peak);
				auto prior = totals[peak_us].load(std::memory_order_relaxed);
				while (prior < value && !totals[peak_us].compare_exchange_weak(prior, value, std::memory_order_relaxed)) {}
			}
		}
	};
}
