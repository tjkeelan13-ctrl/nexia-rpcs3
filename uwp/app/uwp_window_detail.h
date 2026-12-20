#pragma once

#include "uwp_loading_probe.h"
#include "uwp_quit_progress.h"
#include <algorithm>
#include <array>

namespace uwp_window_detail
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using quartet = std::array<word, 4>;

	struct totals
	{
		// A tagged optional extension in a window with no activity on
		// physical ports 3-7. Never remove a real port or manual bin.
		static constexpr word tag = 0x415502;
		uwp_loading_probe::detail guest{};
		quartet sky{}, source{}, mixer{};
		std::array<word, 6> queries{};

		template<class Dest, class Src>
		static void sum(Dest& dest, const Src& src)
		{
			static_assert(std::tuple_size_v<Dest> == std::tuple_size_v<Src>);
			for (unsigned i = 0; i < dest.size(); ++i)
				dest[i] = static_cast<word>((std::min)(wide{UINT32_MAX}, wide{dest[i]} + src[i]));
		}

		template<class Counters>
		void add(const Counters& c)
		{
			sum(guest, c.guest_detail);
			sum(sky, c.rsx.graphics.sky);
			sum(source, c.source_detail);
			sum(mixer, c.mixer_detail);
			sum(queries, c.rsx.graphics.queries);
		}

		template<class Row>
		void write(Row& row, const uwp_teardown::sample& t, uwp_quit_progress::progress q) const
		{
			if (std::any_of(row.begin() + 190, row.begin() + 220, [](word n){ return n != 0; })) return;
			row[220] = tag;
			for (unsigned i = 0; i < guest.size(); ++i)
				row[190 + i / 4] |= (std::min)(guest[i], 255u) << (8 * (i % 4));
			std::copy(sky.begin(), sky.end(), row.begin() + 194);
			std::copy(source.begin(), source.end(), row.begin() + 198);
			std::copy(mixer.begin(), mixer.end(), row.begin() + 202);
			std::copy(queries.begin(), queries.end(), row.begin() + 206);
			if (!t.phase) return;
			row[212] = t.phase | (t.family << 8) | (t.peak_phase << 16) | (t.peak_family << 24);
			row[213] = t.phase == uwp_teardown::done ? t.peak_type : t.type;
			row[214] = t.elapsed_ms;
			row[215] = t.peak_ms;
			row[216] = q.position;
			row[217] = q.since_ms;
			row[218] = q.peak_position;
			row[219] = q.peak_ms;
		}
	};
}
