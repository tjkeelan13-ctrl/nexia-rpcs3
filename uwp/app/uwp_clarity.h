#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace uwp_output
{
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
	// Process eight BGRA pixels per vector on capable hosts. Preserve the
	// SSE2 operation order, including each rounded average. This routine
	// is dispatched once per new MK9 image, outside the frame lock.
	__attribute__((target("avx2"))) inline void clarity_wide(std::uint8_t* pixels)
	{
		constexpr unsigned pitch = 1280 * 4;
		alignas(32) std::array<std::uint8_t, pitch> rows[2];
		std::memcpy(rows[0].data(), pixels, pitch);
		const auto limit = _mm256_set1_epi32(0x00080808);
		const auto noise = _mm256_set1_epi8(1);
		for (unsigned y = 1; y < 719; ++y)
		{
			auto* dst = pixels + y * pitch;
			auto* row = rows[y & 1].data();
			const auto* prev = rows[(y - 1) & 1].data();
			std::memcpy(row, dst, pitch);
			for (unsigned x = 4;; x += 32)
			{
				if (x > pitch - 36) x = pitch - 36;
				const auto c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
				const auto l = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x - 4));
				const auto r = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x + 4));
				const auto u = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + x));
				const auto d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + pitch + x));
				const auto lo = _mm256_min_epu8(_mm256_min_epu8(l, r), _mm256_min_epu8(u, d));
				const auto hi = _mm256_max_epu8(_mm256_max_epu8(l, r), _mm256_max_epu8(u, d));
				const auto avg = _mm256_avg_epu8(_mm256_avg_epu8(l, r), _mm256_avg_epu8(u, d));
				const auto up = _mm256_min_epu8(limit, _mm256_min_epu8(_mm256_subs_epu8(hi, c), _mm256_subs_epu8(_mm256_subs_epu8(c, avg), noise)));
				const auto down = _mm256_min_epu8(limit, _mm256_min_epu8(_mm256_subs_epu8(c, lo), _mm256_subs_epu8(_mm256_subs_epu8(avg, c), noise)));
				_mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x), _mm256_sub_epi8(_mm256_add_epi8(c, up), down));
				if (x == pitch - 36) break;
			}
		}
	}
#endif

	// The composition panel stretches native 720p frames after readback.
	// Ignore single-level noise (including rounded averages), then restore
	// contrast on soft slopes. Stay inside the neighborhood and the original
	// eight-level cap. Never change alpha or write to a guest surface.
	inline bool clarity_720(std::span<std::uint8_t> pixels, [[maybe_unused]] bool wide = false)
	{
#if defined(__x86_64__) || defined(_M_X64)
		constexpr unsigned pitch = 1280 * 4;
		if (pixels.size() != pitch * 720) return false;
#if defined(__GNUC__) || defined(__clang__)
		if (wide)
		{
			clarity_wide(pixels.data());
			return true;
		}
#endif
		std::array<std::uint8_t, pitch> rows[2];
		std::memcpy(rows[0].data(), pixels.data(), pitch);
		const auto load = [](const std::uint8_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); };
		const auto limit = _mm_set1_epi32(0x00080808);
		const auto noise = _mm_set1_epi8(1);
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
				const auto up = _mm_min_epu8(limit, _mm_min_epu8(_mm_subs_epu8(hi, c), _mm_subs_epu8(_mm_subs_epu8(c, avg), noise)));
				const auto down = _mm_min_epu8(limit, _mm_min_epu8(_mm_subs_epu8(c, lo), _mm_subs_epu8(_mm_subs_epu8(avg, c), noise)));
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
