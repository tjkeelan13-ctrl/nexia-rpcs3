#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace uwp_playback
{
	// FFmpeg may align each source plane independently. Copy just the visible pixels,
	// keeping the tightly packed Y, Cb, Cr layout required by cellVdecGetPicture.
	inline bool copy_yuv420(std::uint8_t* output, const std::uint8_t* const* planes, const int* pitch, int width, int height)
	{
		if (!output || width <= 0 || height <= 0 || (width & 1) || (height & 1)) return false;
		for (int p = 0; p < 3; ++p)
		{
			if (!planes[p] || pitch[p] < (p ? width / 2 : width)) return false;
		}
		for (int p = 0; p < 3; ++p)
		{
			const auto w = static_cast<std::size_t>(p ? width / 2 : width);
			const auto h = static_cast<std::size_t>(p ? height / 2 : height);
			const auto stride = static_cast<std::size_t>(pitch[p]);
			if (stride == w)
				std::memcpy(output, planes[p], w * h);
			else
				for (std::size_t row = 0; row < h; ++row)
					std::memcpy(output + row * w, planes[p] + row * stride, w);
			output += w * h;
		}
		return true;
	}

	inline constexpr std::uint64_t picture_duration(std::uint64_t period, int repeat_fields)
	{
		// repeat_pict is the number of extra fields to display (two fields per frame).
		return repeat_fields > 0 && repeat_fields <= 4 ? period + period * repeat_fields / 2 : period;
	}
}
