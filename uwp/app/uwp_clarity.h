#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace uwp_output
{
	// The composition panel stretches native 720p frames after readback.
	// Restore mild edge contrast on the presentation thread. Never amplify
	// isolated extrema, change alpha or write to a guest surface.
	inline bool clarity_720(std::span<std::uint8_t> pixels)
	{
#if defined(__x86_64__) || defined(_M_X64)
		constexpr unsigned pitch = 1280 * 4;
		if (pixels.size() != pitch * 720) return false;
		std::array<std::uint8_t, pitch> rows[2];
		std::memcpy(rows[0].data(), pixels.data(), pitch);
		const auto load = [](const std::uint8_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); };
		const auto limit = _mm_set1_epi32(0x00080808);
		const auto zero = _mm_setzero_si128();
		for (unsigned y = 1; y < 719; ++y)
		{
			auto* dst = pixels.data() + y * pitch;
			auto* row = rows[y & 1].data();
			const auto* prev = rows[(y - 1) & 1].data();
			std::memcpy(row, dst, pitch);
			// Overlap the final vector. All inputs still refer to originals.
			for (unsigned x = 4;; x += 16)
			{
				if (x > pitch - 20) x = pitch - 20;
				const auto c = load(row + x);
				const auto l = load(row + x - 4), r = load(row + x + 4);
				const auto u = load(prev + x), d = load(dst + pitch + x);
				const auto lo = _mm_min_epu8(_mm_min_epu8(l, r), _mm_min_epu8(u, d));
				const auto hi = _mm_max_epu8(_mm_max_epu8(l, r), _mm_max_epu8(u, d));
				const auto avg = _mm_avg_epu8(_mm_avg_epu8(l, r), _mm_avg_epu8(u, d));
				const auto up = _mm_min_epu8(limit, _mm_min_epu8(_mm_subs_epu8(hi, c), _mm_avg_epu8(_mm_subs_epu8(c, avg), zero)));
				const auto down = _mm_min_epu8(limit, _mm_min_epu8(_mm_subs_epu8(c, lo), _mm_avg_epu8(_mm_subs_epu8(avg, c), zero)));
				_mm_storeu_si128(reinterpret_cast<__m128i*>(dst + x), _mm_sub_epi8(_mm_add_epi8(c, up), down));
				if (x == pitch - 20) break;
			}
		}
		return true;
#else
		(void)pixels;
		return false;
#endif
	}
}
