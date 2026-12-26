#pragma once

#include "uwp_lbp_rows.h"
#include <algorithm>

// A second, independent view of the guest picker. Use the lightness of
// the card against the game, the portrait and the print on the card.
// This path has no hue tests and does not need the thin separator to be
// drawn. Only the short-lived strokes below can enter a session route.
namespace uwp_lbp_card
{
	using namespace uwp_lbp_rows;
	enum class step : unsigned { none, band, span, heading, portrait, name };
	struct result
	{
		menu view{};
		step reached{};
	};
	inline result inspect(unsigned w, unsigned h, std::span<const std::uint8_t> bgra)
	{
		result out{};
		if (w < 640 || w > 4096 || h < 360 || h > 2304 || w * 3 < h * 4 || w > h * 2 || bgra.size() != w*h*4)
			return out;
		const auto sample = [&](int x, int y)
		{
			return bgra.data() + 4 * (((y * h + h / 2) / 720) * w + (x * w + w / 2) / 1280);
		};
		const auto light = [&](int x, int y) -> int
		{
			const auto p = sample(x, y);
			return (p[0] + p[1] + p[2]) / 3;
		};
		const auto print = [&](int x, int y) -> int
		{
			const auto p = sample(x, y);
			return (p[0] + p[1] + p[2] + 3 * (std::min)({p[0],p[1],p[2]})) / 6;
		};

		// Look for one broad, brighter card inset from both sides. Probe
		// away from the portrait, lettering and centre arrow. Reject full
		// frame transitions and competing bands.
		const auto contrast = [&](int y)
		{
			const int l = (light(130,y) + light(175,y)) / 2;
			const int r = (light(1105,y) + light(1150,y)) / 2;
			return (std::min)((light(329,y) + light(357,y)) / 2 - l,
				(light(818,y) + light(865,y) + light(912,y) + light(949,y)) / 4 - r);
		};
		std::array<int,111> samples{};
		int sum = 0, strength = 0, center = 0;
		for (int i = 0; i < 111; ++i)
		{
			samples[i] = contrast(142 + i*4);
			sum += samples[i];
			if (i >= 11) sum -= samples[i-11];
			if (i >= 10 && sum > strength)
			{
				strength = sum;
				center = 142 + (i-5)*4;
			}
		}
		if (strength < 11*29) return out;
		out.reached = step::band;
		const int minimum = (std::max)(21, strength / 20);
		int start = center, last = center;
		while (start > 128 && contrast(start - 1) >= minimum) --start;
		while (last < 606 && contrast(last + 1) >= minimum) ++last;
		if (last - start < 43 || last - start > 116) return out;
		const int row = (start + last) / 2;
		const auto edge = [&](int x, int direction)
		{
			const auto mean = [&](int k){ return (light(k,row - 6) + light(k,row) + light(k,row + 6)) / 3; };
			const int floor = mean(x) - strength / 22;
			for (int i = 0; i < 230; ++i, x += direction)
				if (mean(x) < floor && mean(x + direction * 4) < floor && mean(x + direction * 8) < floor) return x;
			return 0;
		};
		const int left = edge(350, -1), right = edge(930, 1);
		const int span = right - left;
		if (span < 590 || span > 965 || left + right < 1180 || left + right > 1380) return out;
		out.reached = step::span;

		// Locate a wide line of high-contrast lettering above the cards.
		// Compare the complete heading including the port digit. Keep
		// text relative to its own bounding box as the list scrolls.
		int peak = 0, floor = 0;
		for (int y = 53; y <= 197; y += 3)
		{
			floor += print(193,y) + print(1087,y);
			for (int x = 292; x <= 988; x += 6) peak = (std::max)(peak, print(x,y));
		}
		floor /= 98;
		if (peak < floor + 55) return out;
		const int threshold = floor + (peak - floor) * 2 / 3;
		int high = 0, low = 0;
		for (int y = 51; y < (std::min)(210, row - 34); ++y)
		{
			int a = 0, b = 0;
			for (int x = 290; x < 552; x += 4)
			{
				a += print(x,y) >= threshold;
				b += print(1280 - x,y) >= threshold;
			}
			if (a < 8 || b < 8 || a + b < 23 || a + b > 121) continue;
			if (high && y - low > 4)
			{
				if (low - high >= 9) break;
				high = 0;
			}
			if (!high) high = y;
			low = y;
		}
		if (!high || low - high < 8 || low - high > 31) return out;

		const auto extract = [&](signature& sig, int from, int to, int y0, int cut, bool title)
		{
			std::array<std::uint32_t, 832> columns{};
			int first = to, end = from, gaps = 0;
			std::uint32_t all = 0;
			for (int x = from; x < to; ++x)
			{
				std::uint32_t col = 0;
				for (int j = 0; j < 32; ++j)
				{
					if (print(x,y0 + j) >= cut) col |= 1u << j;
				}
				if (!col) continue;
				if (first != to && x > end + 1)
				{
					if (x - end > (title ? 40 : 20)) break;
					++gaps;
				}
				if (x < first) first = x;
				end = x;
				columns[x - from] = col;
				if (!title || x < 550 || x > 730) all |= col;
			}
			if (!all) return false;
			const unsigned top = std::countr_zero(all);
			const unsigned height = 32u - top - std::countl_zero(all);
			const unsigned width = static_cast<unsigned>(end + 1 - first);
			if (title ? (gaps < 4 || width < 360 || width > 720 || first + end < 1180 || first + end > 1380) :
				(width < 4 || width > 392 || first - from > 30)) return false;
			if (height < (title ? 10u : 7u)) return false;
			const unsigned stride = title ? 2 : 1;
			unsigned ink = 0;
			for (unsigned i = 0; i < width; i += stride)
			{
				// Mask only the lower centre where the up arrow meets the
				// heading. Align the mask to the text, never the TV edge.
				const auto raw = columns[end - from - i] >> top;
				const auto col = title && i + 55 > width / 2 && i < width / 2 + 55 ? raw & 0xfffu : raw;
				sig.strokes[i / stride] = col;
				ink += std::popcount(col);
			}
			const unsigned area = width * height / stride;
			if (ink < area / 13 || 100 * ink > 92 * area) return false;
			sig.ink = ink;
			sig.width = width;
			sig.height = height;
			sig.title = title;
			return true;
		};
		if (!extract(out.view.heading, 228, 1052, (high + low) / 2 - 16, threshold, true)) return out;
		out.reached = step::heading;

		// Measure the paper and the bright portrait separately. The name
		// may be only a few characters. Do not include the portrait in it.
		const int anchor = left + span / 4;
		int base = 0, white = 0;
		for (int j = -12; j <= 12; j += 4)
		{
			for (int i = 0; i < 8; ++i) base += print(820 + 14*i,row+j);
			for (int x = anchor - 52; x < anchor + 130; x += 2)
				white = (std::max)(white, print(x,row+j));
		}
		base /= 56;
		if (white < base + 17) return out;
		const int cut = base + (white - base) / 2;
		int portrait = 0;
		for (int x = anchor - 56; x <= anchor + 14; ++x)
		{
			int ink = 0;
			for (int j = -23; j <= 23; ++j) ink += print(x,row+j) >= cut;
			if (ink >= 31) portrait = x;
		}
		// A custom or still-loading portrait may have no white border.
		// Use its normal right edge only if the label has a clean margin.
		if (portrait < anchor - 28)
		{
			portrait = anchor - 10;
			for (int y = row - 14; y <= row + 14; ++y)
				if (print(portrait + 2, y) >= cut) return out;
		}
		out.reached = step::portrait;
		out.view.found = true;
		if (!extract(out.view.name, portrait + 4, portrait + 396, row - 16, cut, false)) return out;
		out.view.ready = true;
		out.reached = step::name;
		return out;
	}
}
