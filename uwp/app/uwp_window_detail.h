#pragma once

#include "uwp_loading_probe.h"
#include "uwp_quit_progress.h"
#include "uwp_queue_trace.h"
#include "uwp_spu_startup_report.h"
#include "uwp_stall_calls.h"
#include "uwp_error_classes.h"
#include <algorithm>
#include <array>

namespace uwp_window_detail
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using quartet = std::array<word, 4>;

	inline void discard_pending()
	{
		uwp_stall_calls::gaps.read(true);
		uwp_error_classes::errors.read(true);
		uwp_queue_trace::notified.store(0, std::memory_order_relaxed);
		uwp_queue_trace::expired.store(0, std::memory_order_relaxed);
	}

	struct totals
	{
		// A tagged optional extension in a window with no activity on
		// physical ports 3-7. Never remove a real port or manual bin.
		static constexpr word tag = 0x415600;
		enum profile : word { cubes = 1, exiting = 2, stalled = 4, boot_in_query = 8, channels = 16 };
		uwp_loading_probe::detail guest{};
		quartet sky{}, source{}, mixer{}, query_cost{}, polling{};
		std::array<word, 2> cube_checks{};
		std::array<word, 6> queries{};

		template<class Dest, class Src>
		static void sum(Dest& dest, const Src& src)
		{
			static_assert(std::tuple_size_v<Dest> == std::tuple_size_v<Src>);
			for (unsigned i = 0; i < dest.size(); ++i)
				dest[i] = static_cast<word>((std::min)(wide{UINT32_MAX}, wide{dest[i]} + src[i]));
		}

		void count_polling(const quartet& previous, const quartet& current)
		{
			for (unsigned i = 0; i < current.size(); ++i)
				polling[i] += current[i] - previous[i];
		}

		template<class Counters>
		void add(const Counters& c)
		{
			sum(guest, c.guest_detail);
			sum(sky, c.rsx.graphics.sky);
			sum(source, c.source_detail);
			sum(mixer, c.mixer_detail);
			sum(queries, c.rsx.graphics.queries);
			sum(cube_checks, c.rsx.graphics.cube_checks);
			const auto& cost = c.rsx.graphics.query_cost;
			for (unsigned i = 0; i < 2; ++i)
				query_cost[i] = static_cast<word>((std::min)(wide{UINT32_MAX}, wide{query_cost[i]} + cost[i]));
			if (cost[2] > query_cost[2])
			{
				query_cost[2] = cost[2];
				query_cost[3] = cost[3];
			}
		}

		template<class Row>
		void write(Row& row, const uwp_teardown::sample& t, uwp_quit_progress::progress q, bool consume = false) const
		{
			// Snapshots must not consume pending measurements or split an
			// interval. A finished manual or full-port window discards them.
			const auto gap = uwp_stall_calls::gaps.read(consume);
			const auto errors = uwp_error_classes::errors.read(consume);
			const auto count = [consume](auto& n)
			{
				return (std::min)(65535u, consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed));
			};
			const auto wakes = count(uwp_queue_trace::notified) | (count(uwp_queue_trace::expired) << 16);
			if (std::any_of(row.begin() + 190, row.begin() + 220, [](word n){ return n != 0; })) return;
			row[220] = tag;
			for (unsigned i = 0; i < guest.size(); ++i)
				row[190 + i / 4] |= (std::min)(guest[i], 255u) << (8 * (i % 4));
			if (std::any_of(sky.begin(), sky.end(), [](word value){ return value != 0; }) || cube_checks[0] || cube_checks[1])
			{
				row[220] |= cubes;
				std::copy(sky.begin(), sky.end(), row.begin() + 194);
				for (unsigned i = 0; i < 2; ++i)
					row[195 + i] = (std::min)(sky[1 + i], 0xffffffu) | ((std::min)(cube_checks[i], 255u) << 24);
			}
			else std::copy(query_cost.begin(), query_cost.end(), row.begin() + 194);
			if (errors[0] && *std::max_element(source.begin(), source.end()) <= 65535u)
			{
				row[220] |= channels;
				row[198] = source[0] | (source[1] << 16);
				row[199] = source[2] | (source[3] << 16);
				row[200] = errors[0];
				row[201] = errors[1];
			}
			else std::copy(source.begin(), source.end(), row.begin() + 198);
			std::copy(mixer.begin(), mixer.end(), row.begin() + 202);
			std::copy(queries.begin(), queries.end(), row.begin() + 206);
			if (!t.phase)
			{
				row[215] = wakes;
				std::copy(polling.begin(), polling.end(), row.begin() + 216);
				unsigned start = 212;
				if (gap.age_ms)
				{
					row[220] |= stalled;
					row[212] = gap.seen;
					row[213] = gap.common;
					row[214] = gap.age_ms;
					if (std::any_of(queries.begin(), queries.end(), [](word n){ return n != 0; })) return;
					row[220] |= boot_in_query;
					start = 206;
				}
				const auto boot = uwp_spu::read_startup_report();
				row[start] = boot.miss_profile;
				row[start + 1] = boot.overflow;
				row[start + 2] = boot.backend_ms;
				return;
			}
			row[220] |= exiting;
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
