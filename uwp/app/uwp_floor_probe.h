#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>

// A deliberately narrow signal for the multicolored floor patches reported
// in MK9. Effects and normal scenery can also qualify. No pixels, addresses
// or coordinates are kept. Only inspect the paired pre-filter display copy.
namespace uwp_floor
{
	struct sample { unsigned tested{}, tiles{}; };

	struct probe
	{
		std::uint64_t last{};
		unsigned epoch{};

		sample inspect(unsigned generation, std::uint64_t ms, unsigned width, unsigned height,
			std::span<const std::uint8_t> bgra)
		{
			if (!((width == 1280 && height == 720) || (width == 1920 && height == 1080)) ||
				bgra.size() != width * height * 4) return {};
			if (epoch == generation && last && ms >= last && ms - last < 500) return {};
			epoch = generation;
			last = ms;
			sample result{1, 0};
			// Fixed work at both output sizes. Test the area from 50% to
			// 83% of image height, above the energy meters.
			const unsigned step = height / 120;
			for (unsigned row = 0; row < 5; ++row)
			{
				// Each band in the reported floor pattern can span several
				// tiles. Look for multiple hues along a row. Only tiles
				// with enough bright samples may contribute any hues.
				unsigned hues = 0, tiles = 0;
				for (unsigned col = 0; col < 26; ++col)
				{
					unsigned bins = 0, bright = 0;
					for (unsigned y = 0; y < 8; ++y)
					for (unsigned x = 0; x < 8; ++x)
					{
						const unsigned py = height / 2 + (row * 8 + y) * step;
						const unsigned px = (width - step * 208) / 2 + (col * 8 + x) * step;
						const auto* p = bgra.data() + 4 * (py * width + px);
						const unsigned lo = (std::min)({p[0], p[1], p[2]});
						const unsigned hi = (std::max)({p[0], p[1], p[2]});
						if (hi < 160 || hi - lo < 80) continue;
						const auto mid = (hi + lo) / 2;
						const unsigned hue = (p[0] > mid) | ((p[1] > mid) << 1) | ((p[2] > mid) << 2);
						bins |= 1u << hue;
						++bright;
					}
					if (bright >= 6)
					{
						hues |= bins;
						++tiles;
					}
				}
				if (std::popcount(hues) >= 3 && tiles >= 3) result.tiles += tiles;
			}
			return result;
		}
	};
}
