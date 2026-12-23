#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <span>

namespace uwp_lbp_rows
{
	// Session-only glyph shapes. Keep the dimensions as well as the strokes
	// so a short or clipped label cannot compare equal to a longer one.
	struct signature
	{
		std::array<std::uint32_t, 392> strokes{};
		unsigned width{}, height{}, ink{};
		bool title{};
	};

	struct menu
	{
		signature heading{}, name{};
		bool found{}, ready{};
	};

	inline bool matches(const signature& a, const signature& b)
	{
		if (!a.ink || !b.ink || !a.width || !b.width || a.title != b.title ||
			a.width > (a.title ? 720u : 392u) || b.width > (b.title ? 720u : 392u) ||
			a.width > b.width + 1 || b.width > a.width + 1 ||
			a.height > b.height + 1 || b.height > a.height + 1)
			return false;

		// Compare small groups of adjacent columns. A different controller
		// number or one changed letter must not get lost in a long label.
		const unsigned width = a.width > b.width ? a.width : b.width;
		const unsigned columns = a.title ? (width + 1) / 2 : width;
		unsigned difference = 0;
		for (unsigned end = columns; end;)
		{
			unsigned changed = 0;
			const unsigned start = end > 8 ? end - 8 : 0;
			while (end > start)
			{
				--end;
				changed += std::popcount(static_cast<unsigned>(a.strokes[end] ^ b.strokes[end]));
			}
			if (changed > (a.title ? 12u : 7u)) return false;
			difference += changed;
		}
		return difference * 18 <= a.ink && difference * 18 <= b.ink;
	}

	// Read a tightly packed BGRA scanout in the game's 720p coordinates.
	// Geometry and colour only identify a possible picker. Neither field
	// identifies a user or port until compared with a manual selection.
	inline menu detect(unsigned w, unsigned h, std::span<const std::uint8_t> bgra)
	{
		if (w < 640 || w > 4096 || h < 360 || h > 2304 || w * 9 != h * 16 || bgra.size() != w * h * 4)
			return {};

		const auto pixel = [&](unsigned x, unsigned y)
		{
			return bgra.data() + 4 * (((y * h + h / 2) / 720) * w + (x * w + w / 2) / 1280);
		};
		const auto purple = [&](unsigned x, unsigned y)
		{
			const auto p = pixel(x, y);
			return p[2] > p[1] + 14 && p[0] > p[1] + 36 && p[0] + 16 > p[2] && p[0] + p[2] > 210;
		};
		const auto green = [&](unsigned x, unsigned y)
		{
			const auto p = pixel(x, y);
			return p[1] > 132 && p[1] > p[2] + 18 && p[1] > p[0] + 30;
		};

		// Thin purple rule on both sides of the centre scroll arrow. Most
		// gameplay frames exit after a single narrow vertical probe.
		unsigned first = 0, last = 0;
		for (unsigned y = 106; y <= 178; ++y)
		{
			if (!purple(250, y) || !purple(1030, y)) continue;
			unsigned hits = 0;
			for (unsigned x = 218; x <= 1062; x += 32)
				hits += purple(x, y);
			if (hits < 21 || purple(140, y) || purple(1140, y)) continue;
			if (!first) first = y;
			last = y;
		}
		if (!first || last - first > 13) return {};
		const unsigned rule = (first + last) / 2;

		// A single broad lime band, with room for text and a player icon.
		first = last = 0;
		unsigned lines = 0;
		for (unsigned y = rule + 4; y < 550; y += 3)
		{
			if (!green(315, y) || !green(965, y)) continue;
			unsigned hits = 0;
			for (unsigned x = 295; x <= 985; x += 28)
				hits += green(x, y);
			if (hits < 16 || green(204, y) || green(1076, y)) continue;
			++lines;
			if (!first) first = y;
			last = y;
		}
		if (!first || last - first < 30 || last - first > 90 || 4 * lines < last - first) return {};
		const unsigned row = (first + last) / 2;

		menu out{};
		const auto read_text = [&](signature& s, unsigned x0, unsigned x1, unsigned y0, unsigned y1, bool title)
		{
			// Collapse only the white glyphs into vertical stroke samples.
			// Exclude the icon on the left and highlights along the edges.
			std::array<std::uint64_t, 736> mask{};
			unsigned left = x1, right = 0, top = y1, bottom = 0;
			for (unsigned y = y0; y < y1; ++y)
			{
				for (unsigned x = x0; x < x1; ++x)
				{
					// The optional scroll arrow can touch the middle of the heading.
					if (title && y + 18 > rule && x >= 605 && x < 675) continue;
					const auto p = pixel(x, y);
					if (p[0] < 185 || p[1] < 185 || p[2] < 185) continue;
					mask[x - x0] |= std::uint64_t{1} << (y - y0);
					if (x < left) left = x;
					if (x > right) right = x;
					if (y < top) top = y;
					bottom = y;
				}
			}
			if (!right) return false;
			// On some layouts a sliver of the white avatar border
			// reaches into the label. Ignore only an over-height
			// leading run separated from the text by a real gap.
			if (!title && bottom - top + 1 > 32 && left <= 460)
			{
				unsigned edge = left;
				bool border = false;
				while (edge <= 464 && mask[edge - x0])
				{
					border |= std::popcount(mask[edge - x0]) > 32;
					++edge;
				}
				if (!border || mask[edge - x0]) return false;
				while (edge <= right && !mask[edge - x0]) ++edge;
				if (edge > right) return false;
				left = edge;
				std::uint64_t combined = 0;
				for (unsigned i = left; i <= right; ++i) combined |= mask[i - x0];
				if (!combined) return false;
				top = y0 + std::countr_zero(combined);
				bottom = y0 + 63 - std::countl_zero(combined);
			}
			const unsigned width = right - left + 1, height = bottom - top + 1;
			if (height > 32 || height < (title ? 15u : 9u)) return false;
			if (title)
			{
				if (width < 430 || width > 720 || left + right < 1240 || left + right > 1320) return false;
			}
			else if (left > 472 || width < 10 || width > 392) return false;

			unsigned ink = 0, gaps = 0, blank = 0;
			// Keep each name pixel. Only the wider heading uses a two-pixel
			// stride. Sample from the right so the port digit stays aligned.
			const unsigned stride = title ? 2 : 1;
			for (unsigned x = 0; x < width; ++x)
			{
				const auto bits = static_cast<std::uint32_t>(mask[right - x0 - x] >> (top - y0));
				if (!bits)
				{
					if (!blank) ++gaps;
					if (++blank > 26) return false;
					continue;
				}
				blank = 0;
				if (x % stride == 0)
				{
					s.strokes[x / stride] = bits;
					ink += std::popcount(bits);
				}
			}
			const unsigned area = width * height / stride;
			if (ink * 8 < area || ink * 8 > area * 7 || (title && gaps < 5)) return false;
			s.width = width;
			s.height = height;
			s.ink = ink;
			s.title = title;
			return true;
		};

		if (!read_text(out.heading, 272, 1008, rule - 49, rule - 10, true)) return {};
		out.found = true;
		out.ready = read_text(out.name, 448, 924, row - 20, row + 21, false);
		return out;
	}
}
