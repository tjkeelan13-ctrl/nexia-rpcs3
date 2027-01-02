#pragma once

#include <string_view>

namespace uwp_depth_clip
{
	// Keep these fragments shared with the source-key migration. Only
	// the positive-W fallback changes. The old expression compressed
	// raw Z even though the branch and the bounds use Z/W.
	inline constexpr std::string_view old_expression = "(pos.z - near_plane)";
	inline constexpr std::string_view new_expression = "((pos.w > 0. ? d : pos.z) - near_plane)";

	// RSXVertexPrologue's FP64 apply_zclip_xform undoes the window
	// transform using the SORTED clip bounds. Restore that same interval
	// in the hardware viewport, including a flat far plane. Sorting here
	// avoids reversing depth a second time for a reversed scale/offset.
	// A restricted device still accepts any two finite bounds in [0,1].
	template <typename Viewport>
	bool restore(Viewport& viewport, float first, float second, bool fp64, bool manual, bool interpreter)
	{
		float lo = 0.f, hi = 1.f;
		if (fp64 && !manual && !interpreter &&
			first >= 0.f && first <= 1.f && second >= 0.f && second <= 1.f)
		{
			lo = first < second ? first : second;
			hi = first < second ? second : first;
		}

		if (viewport.minDepth == lo && viewport.maxDepth == hi) return false;
		viewport.minDepth = lo;
		viewport.maxDepth = hi;
		return true;
	}
}
