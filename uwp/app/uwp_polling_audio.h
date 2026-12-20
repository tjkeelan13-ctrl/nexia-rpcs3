#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_polling_audio
{
	using word = std::uint32_t;
	using us = std::uint64_t;
	using sample = std::array<word, 4>;
	enum metric : unsigned { adaptive_holds, audible_returns, low_onsets, refill_onsets };
	inline std::array<std::atomic<word>, 4> totals{};

	inline sample read()
	{
		sample result{};
		for (unsigned i = 0; i < result.size(); ++i)
			result[i] = totals[i].load(std::memory_order_relaxed);
		return result;
	}

	// A late write to a slot just cleared by the mixer can cost a whole
	// ring. Learn from a return on the held index or after exactly eight
	// empty slots. Only a single independent polling writer qualifies.
	struct stream
	{
		word port{}, lease{}, run{}, holes{}, thin{}, recent_refills{};

		bool protect(word active) const
		{
			return lease && port == active && run >= 4;
		}

		// A thin stream with a deep device queue does not need to catch
		// up at double speed the moment its first two blocks arrive.
		// Restore ordinary refill after four supplied successors. Keep
		// full refill for a shallow device, a full ring or a new stream.
		us period(word active, us proposed, us tick, us queued, bool wrap) const
		{
			if (!lease || port != active || !thin || wrap || queued < 100'000) return proposed;
			return (std::max)(proposed, tick - tick / 6);
		}

		void commit(word active, bool missing, bool audible, bool ahead, bool held,
			bool adaptive, bool early, us queued)
		{
			if (!active || (active & (active - 1)) || port != active)
			{
				*this = {};
				if (!active || (active & (active - 1))) return;
				port = active;
			}
			if (adaptive)
			{
				totals[adaptive_holds].fetch_add(1, std::memory_order_relaxed);
				if (audible) totals[audible_returns].fetch_add(1, std::memory_order_relaxed);
			}
			if (lease) --lease;
			if (missing)
			{
				if (run)
				{
					if (queued < 65'000) totals[low_onsets].fetch_add(1, std::memory_order_relaxed);
					if (recent_refills) totals[refill_onsets].fetch_add(1, std::memory_order_relaxed);
				}
				if (run || holes) holes = (std::min)(holes + 1, 9u);
				run = 0;
				if (held || holes > 8) lease = 0;
			}
			else if (audible)
			{
				if (held || holes == 8) lease = 188; // About one second of audio
				holes = 0;
				run = (std::min)(run + 1, 4u);
			}
			else
			{
				// Written silence breaks an episode even when a prior
				// phrase demonstrated a useful same-index return.
				lease = holes = run = 0;
			}
			if (!ahead || missing) thin = 4;
			else if (thin) --thin;
			recent_refills = ((recent_refills << 1) | word{early}) & 255u;
		}
	};
}
