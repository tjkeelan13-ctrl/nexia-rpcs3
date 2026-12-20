#pragma once

#include <array>
#include <cstdint>

namespace uwp_viewport_timing
{
	using sample = std::array<std::uint32_t, 4>;

	// One observation per successful RSX draw clause. A cube lookup need
	// not be the sky, and distant geometry need not use a cube at all.
	inline void count(sample& counters, bool manual, bool fp64, bool extended, float lo, float hi)
	{
		if (lo == 0.f && hi == 1.f) return;
		counters[0] += !manual && !fp64 && (hi > 1.f || lo > 1.f);
		counters[1] += !manual && fp64 && !extended && lo >= 0.f && lo <= 1.f && hi >= 0.f && hi <= 1.f;
		counters[2] += lo > hi;
		counters[3] += lo == hi && hi == 1.f;
	}
}
