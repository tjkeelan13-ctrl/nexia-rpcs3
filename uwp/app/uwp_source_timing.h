#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>

namespace uwp_source_timing
{
	using word = std::uint32_t;
	enum metric : unsigned { raw_zero, below_threshold, attenuated, invalid };
	using sample = std::array<word, 4>;
	inline std::array<std::atomic<word>, 4> totals{};

	inline sample take()
	{
		sample result{};
		for (unsigned i = 0; i < result.size(); ++i)
			if (totals[i].load(std::memory_order_relaxed))
				result[i] = totals[i].exchange(0, std::memory_order_relaxed);
		return result;
	}

	// Inspect the same values the mixer read. Re-reading a slot after
	// mixing could mistake a late guest write for a loss at the gain stage.
	// No sample, magnitude or per-port identifier leaves this block.
	struct probe
	{
		word peak{};

		void observe(float value)
		{
			// Absolute IEEE-754 encodings sort by magnitude, with both
			// signed zeros equal and all infinities and NaNs above finite.
			const word magnitude = std::bit_cast<word>(value) & 0x7fff'ffffu;
			if (magnitude > peak) peak = magnitude;
		}

		void record_quiet() const
		{
			const metric kind = peak >= 0x7f80'0000u ? invalid :
				peak > std::bit_cast<word>(0.0001f) ? attenuated :
				peak ? below_threshold : raw_zero;
			totals[kind].fetch_add(1, std::memory_order_relaxed);
		}
	};
}
