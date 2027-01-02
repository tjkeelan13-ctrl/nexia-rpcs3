#pragma once

#include "uwp_loading_probe.h"
#include "uwp_impact.h"
#include "uwp_shell_recovery.h"
#include "uwp_recovery.h"
#include "uwp_pipeline_activity.h"
#include "uwp_compile_work.h"
#include "uwp_pad_activity.h"
#include "uwp_cube_cache.h"
#include "uwp_quit_progress.h"
#include "uwp_queue_trace.h"
#include "uwp_spu_startup_report.h"
#include "uwp_stall_calls.h"
#include "uwp_transition_semaphore.h"
#include "uwp_error_classes.h"
#include "uwp_protected_park.h"
#include "uwp_pacing.h"
#include "uwp_read_peak.h"
#include "uwp_iso_read.h"
#include "uwp_render_cost.h"
#include "uwp_manual_save.h"
#include "uwp_scanout.h"
#include "uwp_scene_prediction.h"
#include "uwp_shader_exit.h"
#include "uwp_trophy.h"
#include <algorithm>
#include <array>

namespace uwp_window_detail
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using quartet = std::array<word, 4>;

	// Per-window peaks have a single reader. Checkpoints only peek.
	// Trophy registration is a launch measurement, retained until begin().
	struct timing
	{
		std::array<word, 2> park{}, launch_or_exit{}, render{};
		std::array<word, 3> io{};
	};

	inline void discard_pending()
	{
		uwp_work::publication.read(true);
		uwp_iso::stats.snapshot(true);
		uwp_iso::stats.detail36(true);
		uwp_work::mk36_snapshot(true);
		uwp_read_peak::flushes.snapshot(true);
		uwp_read_peak::flushes.drained.exchange(0, std::memory_order_relaxed);
		uwp_read_peak::mix_io.snapshot(true);
		uwp_read_peak::mutations.snapshot(true);
		uwp_loading_probe::network.snapshot(true);
		uwp_loading_probe::network.connection(true);
		uwp_protected_park::audio_detail.recovery33(true);
		uwp_protected_park::overlay33.sample.store(0, std::memory_order_relaxed);
		uwp_protected_park::overlay33.snapshot(true);
		uwp_pacing::transition33.snapshot(true);
		uwp_transition_semaphore::trace.snapshot(true);
		uwp_stall_calls::quiet35.snapshot(true, uwp_pacing::transition33.workers, uwp_pacing::transition33.transfers);
		uwp_pacing::flow34.snapshot(true);
		uwp_recovery::pressure34.snapshot(true);
		uwp_recovery::lbp1_poll.snapshot(true);
		uwp_work::dispatch32.snapshot(true);
		uwp_pad_activity::routes.snapshot(true);
		uwp_protected_park::audio_detail.recovery32(true);
		uwp_work::mk9_claims.snapshot(true);
		uwp_work::lbp3_claims.snapshot(true);
		uwp_work::burst_snapshot(true);
		uwp_pad_activity::links(true);
		uwp_pad_activity::snapshot(true);
		uwp_pad_activity::selection(true);
		uwp_pad_activity::rejoin(true);
		uwp_pad_activity::search(true);
		uwp_protected_park::stats.read(true);
		uwp_protected_park::audio_detail.read(true);
		uwp_protected_park::audio_detail.recovery14(true);
		uwp_protected_park::audio_detail.recovery15(true);
		uwp_protected_park::audio_detail.recovery16(true);
		uwp_protected_park::audio_detail.recovery17(true);
		uwp_manual_save::activity(true);
		uwp_manual_save::slots18(true);
		uwp_error_classes::errors.detail18(true);
		uwp_protected_park::audio_detail.recovery18(true);
		uwp_protected_park::audio_detail.recovery19(true);
		uwp_protected_park::audio_detail.recovery20(true);
		uwp_protected_park::audio_detail.recovery27(true);
		uwp_cube_cache::streaming.read(true);
		uwp_queue_trace::receiver_peak.read(true);
		uwp_read_peak::stats.read(true);
		uwp_stall_calls::gaps.read(true);
		uwp_error_classes::errors.read(true);
		uwp_error_classes::errors.evidence(true);
		uwp_queue_trace::notified.store(0, std::memory_order_relaxed);
		uwp_queue_trace::expired.store(0, std::memory_order_relaxed);
	}

	struct totals
	{
		word extended_game{}; // Captured at frame time, even when serialized after the next boot.
		std::array<word, 3> cadence{};
		void delivery(wide us, word losses, bool active99)
		{
			// The third group overlaps the other two. It is an estimate
			// of RSX thread activity, not physical GPU utilization.
			const auto count = [losses](word& pair)
			{
				pair = uwp_shader::launch_cost::pair((pair & 65535u) + 1, wide{pair >> 16} + losses);
			};
			count(cadence[us > 34'000]);
			if (active99) count(cadence[2]);
		}

		// Independent of the port 3–7 overlay. Preserve every underlying
		// value, including the two nonadjacent counters at 354 and 364.
		static constexpr std::array<unsigned, 10> low32{350,352,358,360,362,397,399,410,418,354};
		static constexpr std::array<unsigned, 10> high32{351,353,359,361,363,398,400,411,419,364};
		template<class Row>
		static void pack32(Row& row, word game, const std::array<word, 9>& fields,
			const std::array<word, 3>& extra = {})
		{
			if constexpr (std::tuple_size_v<Row> >= 524)
			{
				if (!game || game > 6) return;
				constexpr std::array<unsigned, 3> lows{407, 432, 383}, highs{412, 438, 374};
				bool extend33 = any(extra);
				for (unsigned i = 0; i < lows.size(); ++i)
					if ((row[lows[i]] | row[highs[i]]) > 65535u) extend33 = false;
				if (!extend33 && !any(fields) && !uwp_impact::tracked(game)) return;
				for (unsigned i = 0; i < low32.size(); ++i)
					if ((row[low32[i]] | row[high32[i]]) > 65535u) return;
				for (unsigned i = 0; i < low32.size(); ++i)
				{
					row[low32[i]] |= row[high32[i]] << 16;
					row[high32[i]] = i ? fields[i - 1] : 0x4e320000u | game;
				}
				if (extend33)
				{
					row[351] |= 0x100u;
					for (unsigned i = 0; i < lows.size(); ++i)
					{
						row[lows[i]] |= row[highs[i]] << 16;
						row[highs[i]] = extra[i];
					}
				}
			}
		}
		// A tagged optional extension in a window with no activity on
		// physical ports 3-7. Never remove a real port or manual bin.
		static constexpr word tag = 0x415600;
		static constexpr word timing_tag = 0x415800;
		static constexpr word extended = 1u << 24;
		static constexpr word audio_edges = 1u << 25;
		static constexpr word sleep_detail = 1u << 26;
		static constexpr word vertex_layout = 1u << 27;
		static constexpr word activity_detail = 1u << 31;
		static constexpr word stream_detail = 1u << 13;

		static constexpr word extra_detail = 1u << 15;
		enum : word { cache_path = 1u << 17, tile_path = 2u << 17, draw_path = 3u << 17 };
		static constexpr word extra_flags = extra_detail | draw_path;

		static constexpr word detail18 = 1u << 19;
		static constexpr word type18 = 3u << 20;
		static constexpr word flags18 = detail18 | type18;
		static constexpr std::array<unsigned, 16> pairs18{
			112, 116, 118, 120, 122, 126, 170, 172, 174, 176, 178, 180, 182, 184, 186, 188};
		using readings = std::array<word, pairs18.size()>;

		// Keep the legacy fixed report size. In particular, a large
		// original count must never wrap or clobber another audio lane.
		template<class Row>
		static void pack18(Row& row, word type, const readings& sample)
		{
			if (!type || type > 3 || !any(sample)) return;
			const auto layout = row[220] & (0xfffe00u & ~(stream_detail | extra_flags));
			if (layout != tag && layout != timing_tag) return;
			for (auto i : pairs18)
				if ((row[i] | row[i + 1]) > 65535u) return;
			for (unsigned j = 0; j < pairs18.size(); ++j)
			{
				const auto i = pairs18[j];
				row[i] |= row[i + 1] << 16;
				row[i + 1] = sample[j];
			}
			row[220] |= detail18 | (type << 20);
		}

		static constexpr word detail19 = 1u << 23;
		static constexpr std::array<unsigned, 14> pairs19{
			108, 110, 128, 130, 132, 136, 140, 142, 144, 146, 148, 150, 152, 154};
		using measures19 = std::array<word, pairs19.size()>;

		// Only extend a recognized .18 layout. Its selector also identifies
		// whether the new four renderer words describe tile copies or cache use.
		template<class Row>
		static void pack19(Row& row, const measures19& sample, bool required = false)
		{
			if (!(row[220] & detail18) || !(row[220] & type18) || (!required && !any(sample))) return;
			const auto layout = row[220] & (0xfffe00u & ~(stream_detail | extra_flags | flags18));
			if (layout != tag && layout != timing_tag) return;
			for (auto i : pairs19)
				if ((row[i] | row[i + 1]) > 65535u) return;
			for (unsigned j = 0; j < pairs19.size(); ++j)
			{
				const auto i = pairs19[j];
				row[i] |= row[i + 1] << 16;
				row[i + 1] = sample[j];
			}
			row[220] |= detail19;
		}

		// Both older signatures have bit 16 set. Clear it only inside
		// a complete .19 extension. No validation or session IDs move.
		static constexpr word legacy_bit = 1u << 16;
		static constexpr std::array<unsigned, 10> pairs20{
			265, 267, 269, 271, 273, 275, 279, 281, 310, 312};
		using measures20 = std::array<word, pairs20.size()>;

		static bool has20(word value)
		{
			return (value & (detail18 | detail19 | legacy_bit)) == (detail18 | detail19);
		}

		template<class Row>
		static void pack20(Row& row, const measures20& sample)
		{
			if constexpr (std::tuple_size_v<Row> >= 314)
			{
				if (!(row[220] & detail18) || !(row[220] & detail19) || !(row[220] & type18) || !any(sample)) return;
				const auto layout = row[220] & (0xfffe00u & ~(stream_detail | extra_flags | flags18 | detail19));
				if (layout != tag && layout != timing_tag) return;
				for (auto i : pairs20)
					if ((row[i] | row[i + 1]) > 65535u) return;
				for (unsigned j = 0; j < pairs20.size(); ++j)
				{
					const auto i = pairs20[j];
					row[i] |= row[i + 1] << 16;
					row[i + 1] = sample[j];
				}
				row[220] &= ~legacy_bit;
			}
		}

		// Both automatic signatures set bit 14. Clear it last, only on
		// a recognized renderer layout with two lossless counter pairs.
		static constexpr word legacy22 = 1u << 14;
		template<class Row>
		static void pack22(Row& row, const std::array<word, 2>& sample)
		{
			const auto flags = row[220];
			if (!(flags & detail18) || (flags & type18) < (2u << 20) || !any(sample)) return;
			const auto layout = flags & (0xfffe00u & ~(stream_detail | extra_flags | flags18 | detail19));
			const auto base = has20(flags) ? layout | legacy_bit : layout;
			if (base != tag && base != timing_tag) return;
			if ((row[104] | row[105] | row[114] | row[115]) > 65535u) return;
			row[104] |= row[105] << 16;
			row[114] |= row[115] << 16;
			row[105] = sample[0];
			row[115] = sample[1];
			row[220] &= ~legacy22;
		}

		// Automatic reports only. A marker is set only if the original
		// eight continuity counts can be reconstructed exactly.
		template<class Row>
		static void pack_extra(Row& row, word saves, word sound, word path, std::array<word, 2> graphics)
		{
			if (!(saves | sound | graphics[0] | graphics[1])) return;
			const auto layout = row[220] & (0xfffe00u & ~stream_detail);
			if (layout != timing_tag && layout != tag) return;
			for (unsigned i = 156; i < 164; ++i)
				if (row[i] > 65535u) return;
			for (unsigned i = 156; i < 164; i += 2) row[i] |= row[i + 1] << 16;
			row[157] = saves;
			row[159] = sound;
			row[161] = graphics[0];
			row[163] = graphics[1];
			row[220] |= extra_detail | path;
		}

		// Keep the original measurements intact if either half of any
		// counter pair overflows. Snapshots and completed windows use the
		// same marker, independently of the optional .15 counters.
		template<class Row>
		static void pack_stream(Row& row, word sound, word leads, std::array<word, 2> paths)
		{
			if (!sound && !leads && !paths[0] && !paths[1]) return;
			const auto layout = row[220] & 0xfffe00u;
			if (layout != timing_tag && layout != tag) return;
			constexpr unsigned fields[] = {244, 246, 250, 252};
			for (auto i : fields)
				if ((row[i] | row[i + 1]) > 65535u) return;
			for (auto i : fields) row[i] |= row[i + 1] << 16;
			row[245] = sound;
			row[247] = leads;
			row[251] = paths[0];
			row[253] = paths[1];
			row[220] |= stream_detail;
		}

		// All fields and the tag fit even in the 365-column fallback.
		// Retain the previous layout if any original would lose precision.
		template<class Row>
		static void pack_activity(Row& row, word recovery, std::array<word, 2> graphics)
		{
			if (!recovery && !graphics[0] && !graphics[1]) return;
			const auto layout = row[220] & 0xfffe00u;
			if ((layout != timing_tag && layout != tag) || (row[220] & activity_detail)) return;
			constexpr unsigned pairs[][2] = {{233,234}, {235,239}, {240,241}};
			for (const auto& [a,b] : pairs)
				if ((row[a] | row[b]) > 65535u) return;
			for (const auto& [a,b] : pairs)
				row[a] |= row[b] << 16;
			row[234] = recovery;
			row[239] = graphics[0];
			row[241] = graphics[1];
			row[220] |= activity_detail;
		}

		// Never replace live audio counters. Retain the existing marker in
		// the low 24 bits for readers of the earlier timing layout.
		template<class Row>
		static void extend(Row& row, const std::array<word, 9>& fields)
		{
			if constexpr (std::tuple_size_v<Row> >= 374)
			{
				const auto layout = row[220] & 0xfffe00u;
				if ((layout != timing_tag && layout != tag) || !any(fields)) return;
				if (std::any_of(row.begin() + 365, row.begin() + 374, [](word n){ return n != 0; })) return;
				std::copy(fields.begin(), fields.end(), row.begin() + 365);
				row[220] |= extended;
			}
		}
		enum profile : word
		{
			cubes = 1, exiting = 2, stalled = 4, boot_in_query = 8, channels = 16,
			poll_detail = 32, graphics_detail = 64, prior_stall = 128, boot_cost = 256
		};
		uwp_loading_probe::detail guest{};
		uwp_render_cost::counters render{};
		quartet sky{}, source{}, mixer{}, query_cost{}, polling{};
		quartet polling_extra{}, sky_detail{}, cube_paths{};
		std::array<word, 2> cube_checks{}, cube_cache{}, query_tail{}, layouts{}, draw_reuse{}, stream{};
		std::array<word, 6> queries{};
		std::array<word, 2> draw17{}, draw18{}, draw19{}, draw20{};
		word spaced{}, spaced_late{}, spaced_fence{};
		word source_extent{}, filtered{}, selected{};
		word smaller_views{}, full_views{};
		std::array<word, 3> pictures{};
		word comparisons{}, reversals{}, skipped_reversals{};
		word picture_summary() const
		{
			if (!any(pictures)) return 0;
			return 0xba000000u | (std::min)(255u, pictures[0]) |
				((std::min)(255u, pictures[1]) << 8) | ((std::min)(255u, pictures[2]) << 16);
		}
		bool varied{}, original{};
		word first_min{}, first_max{}, first_retired{};
		word cap_min{}, cap_max{}, retired{};
		word level_deferred{}, level_late{}, level_jobs{}, level_adopted{};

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
		void count_extra(const Counters& prev, const Counters& now)
		{
			if (now.picture && now.picture <= pictures.size()) ++pictures[now.picture - 1];
			if (now.flash)
			{
				++comparisons;
				reversals += now.flash == uwp_loading_probe::flash_probe::reversal;
				skipped_reversals += now.flash == uwp_loading_probe::flash_probe::with_skip;
			}
			if (uwp_impact::tracked(extended_game))
			{
				const auto& view = now.rsx.graphics;
				const auto extent = view.source_extent;
				// Exclude light UI/video frames and ties. Count each frame
				// once so that a single heavy pass cannot skew a whole minute.
				if (wide{view.smaller_draws} + view.full_draws >= 64)
				{
					smaller_views += view.smaller_draws > view.full_draws;
					full_views += view.full_draws > view.smaller_draws;
				}
				if (extent)
				{
					varied |= source_extent && source_extent != extent;
					source_extent = extent;
				}
				filtered += now.filtered_frames - prev.filtered_frames;
				selected += now.clarity;
				original = now.original;
			}
			for (unsigned i = 0; i < polling_extra.size(); ++i)
				polling_extra[i] += now.polling_extra[i] - prev.polling_extra[i];
			for (unsigned i = 0; i < cube_cache.size(); ++i)
				cube_cache[i] += now.cube_cache[i] - prev.cube_cache[i];
		}

		static bool any(const auto& fields)
		{
			return std::any_of(fields.begin(), fields.end(), [](word n){ return n != 0; });
		}

		// Preserve every measured count. Pack only automatic windows where
		// all nine pairs fit, leaving the original layout on overflow.
		template<class Row>
		static void pack_timing(Row& row, const timing& sample)
		{
			if (!any(sample.park) && !any(sample.launch_or_exit) && !any(sample.render) && !any(sample.io)) return;
			constexpr unsigned pairs[][2] = {
				{202,203}, {204,205}, {221,222}, {223,224}, {225,226},
				{227,228}, {229,236}, {231,232}, {237,238}
			};
			for (const auto& [a,b] : pairs)
				if ((row[a] | row[b]) > 65535u) return;
			for (const auto& [a,b] : pairs)
				row[a] |= row[b] << 16;
			row[220] = timing_tag | (row[220] & 0x1ffu);
			row[203] = sample.park[0];
			row[205] = sample.park[1];
			row[222] = sample.launch_or_exit[0];
			row[224] = sample.launch_or_exit[1];
			row[226] = sample.render[0];
			row[228] = sample.render[1];
			row[232] = sample.io[0];
			row[236] = sample.io[1];
			row[238] = sample.io[2];
		}

		template<class Counters>
		void add(const Counters& c, wide elapsed = 0, wide fence = 0)
		{
			const auto& g = c.rsx.graphics;
			if (g.spaced_geometry)
			{
				++spaced;
				spaced_late += elapsed > 50'000;
				spaced_fence += static_cast<word>((std::min)(fence, wide{UINT32_MAX - spaced_fence}));
			}
			render.record(g.host_upload_bytes, g.texture_bind_us, g.first_report_late, g.query_lead, g.entry_lead);
			sum(guest, c.guest_detail);
			sum(sky, c.rsx.graphics.sky);
			sum(source, c.source_detail);
			sum(mixer, c.mixer_detail);
			sum(queries, c.rsx.graphics.queries);
			sum(cube_checks, c.rsx.graphics.cube_checks);
			if (g.layout_checks) sum(layouts, std::array<word, 2>{g.layout_checks, g.layout_reuses});
			if (g.layout_relocations || g.clean_bind_reuses)
				sum(draw_reuse, std::array<word, 2>{g.layout_relocations, g.clean_bind_reuses});
			if (g.stream_leads || g.stream_dense)
				sum(stream, std::array<word, 2>{g.stream_leads, g.stream_dense});
			if (g.pipeline_cap)
			{
				const auto cap = (std::min)(65535u, g.pipeline_cap);
				cap_min = cap_min ? (std::min)(cap_min, cap) : cap;
				cap_max = (std::max)(cap_max, cap);
				retired = (std::max)(retired, g.pipeline_retired);
				level_deferred = (std::max)(level_deferred, g.postponed);
				level_late = (std::max)(level_late, g.late_links);
				level_jobs = (std::max)(level_jobs, g.prediction_jobs);
				level_adopted = (std::max)(level_adopted, g.prediction_adoptions);
			}
			if (g.first_cap)
			{
				const auto cap = (std::min)(65535u, g.first_cap);
				first_min = first_min ? (std::min)(first_min, cap) : cap;
				first_max = (std::max)(first_max, cap);
				first_retired = (std::max)(first_retired, g.first_retired);
			}
			if (g.triangles20 || g.glyphs20)
				sum(draw20, std::array<word, 2>{g.triangles20, g.glyphs20});
			if (g.streams19 || g.uploads19)
				sum(draw19, std::array<word, 2>{g.streams19, g.uploads19});
			if (g.packed18 || g.fast18)
				sum(draw18, std::array<word, 2>{g.packed18, g.fast18});
			if (g.dense17 || g.reuse17)
				sum(draw17, std::array<word, 2>{g.dense17, g.reuse17});
			sum(sky_detail, c.rsx.graphics.sky_detail);
			if (any(g.cube_paths)) sum(cube_paths, g.cube_paths);
			const auto& cost = c.rsx.graphics.query_cost;
			for (unsigned i = 0; i < 2; ++i)
				query_cost[i] = static_cast<word>((std::min)(wide{UINT32_MAX}, wide{query_cost[i]} + cost[i]));
			if (cost[2] > query_cost[2])
			{
				query_cost[2] = cost[2];
				query_cost[3] = cost[3];
				query_tail = c.rsx.graphics.query_tail;
			}
		}

		template<class Row>
		void write(Row& row, const uwp_teardown::sample& t, uwp_quit_progress::progress q, bool consume = false) const
		{
			// Snapshots must not consume pending measurements or split an
			// interval. A finished manual or full-port window discards them.
			bool replay = false;
			const auto gap = uwp_stall_calls::gaps.read(consume, &replay);
			const auto park = uwp_protected_park::stats.read(consume);
			word delay{};
			std::array<word, 2> io18{};
			const auto io = uwp_read_peak::stats.read(consume, &delay, &io18);
			const auto audio20 = uwp_protected_park::audio_detail.recovery20(consume);
			const auto disc = uwp_iso::stats.snapshot(consume);
			const auto cache_flush = uwp_read_peak::flushes.snapshot(consume);
			const auto mix_io = uwp_read_peak::mix_io.snapshot(consume);
			const auto mutation = uwp_read_peak::mutations.snapshot(consume);
			const auto transfers = uwp_loading_probe::network.snapshot(consume);
			const auto actors = uwp_pad_activity::routes.snapshot(consume);
			const auto audio32 = uwp_protected_park::audio_detail.recovery32(consume);
			const auto dispatch = uwp_work::dispatch32.snapshot(consume);
			const auto materials = uwp_cube_cache::streaming.read(consume);
			const auto pipeline = uwp_work::publication.read(consume);
			const auto claims = uwp_work::mk9_claims.snapshot(consume);
			const auto lbp3 = uwp_work::lbp3_claims.snapshot(consume);
			const auto bursts = uwp_work::burst_snapshot(consume);
			const auto links = uwp_pad_activity::links(consume);
			const auto pads = uwp_pad_activity::snapshot(consume);
			const auto picker = uwp_pad_activity::selection(consume);
			const auto rejoin = uwp_pad_activity::rejoin(consume);
			const auto search = uwp_pad_activity::search(consume);
			const auto audio19 = uwp_protected_park::audio_detail.recovery19(consume);
			const auto audio27 = uwp_protected_park::audio_detail.recovery27(consume);
			const auto audio18 = uwp_protected_park::audio_detail.recovery18(consume);
			const auto slots = uwp_manual_save::slots18(consume);
			auto reasons = uwp_error_classes::errors.detail18(consume);
			// The short format has four bits for title codes, including the
			// two MK9 releases. The legacy dedicated column remains 0..4.
			if constexpr (std::tuple_size_v<Row> > 523)
			{
				const word game = extended_game ? extended_game : row[523];
				if (game <= 6) reasons[0] |= game << 4;
			}
			const auto sound = uwp_protected_park::audio_detail.read(consume);
			const word edges = uwp_protected_park::audio_detail.recovery14(consume);
			const word recovery = uwp_protected_park::audio_detail.recovery15(consume);
			const word probes = uwp_protected_park::audio_detail.recovery16(consume);
			const auto title = (reasons[0] >> 4) & 15;
			auto& drained = uwp_read_peak::flushes.drained;
			const auto wins = consume ? drained.exchange(0, std::memory_order_relaxed) : drained.load(std::memory_order_relaxed);
			const word story = (dispatch[0] & 0xffffffu) | ((std::min)(255u, wins) << 24);
			const bool fight = uwp_impact::tracked(title);
			const auto path32 = title == 3 ? uwp_rsx::scanout.tiles.detail32() :
				fight ? dispatch : std::array<word, 2>{title <= 2 ? actors : 0u, title == 2 ? story : 0u};
			const auto overlay = uwp_protected_park::overlay33.snapshot(consume);
			const auto audio33 = uwp_protected_park::audio_detail.recovery33(consume);
			const auto transition = uwp_pacing::transition33.snapshot(consume);
			const auto connection = uwp_loading_probe::network.connection(consume);
			const auto waits35 = uwp_stall_calls::quiet35.snapshot(consume, uwp_pacing::transition33.workers,
				uwp_pacing::transition33.transfers);
			const auto game32 = fight ? uwp_shader::lbp2_preload.read() : title <= 3 ? transfers :
				title == 4 ? quartet{overlay[0], overlay[1], overlay[2], audio33[0]} : quartet{};
			const auto flow = uwp_pacing::flow34.snapshot(consume);
			const auto probes34 = uwp_recovery::pressure34.snapshot(consume);
			const auto poll41 = uwp_recovery::lbp1_poll.snapshot(consume);
			// LBP2's deferred counts remain at 566/567. Only replace
			// their optional mirror. The tag preserves all base fields.
			std::array<word, 3> extra34{title <= 3 ? connection : 0u,
				title == 2 ? audio33[1] : title == 3 ? transition : 0u,
				title == 2 ? probes34 : title == 3 ? flow : 0u};
			if (title == 1) extra34 = {connection, poll41[0], poll41[1]};
			if (title == 4) extra34 = cadence;
			if (fight)
			{
				auto& stats = uwp_shell_recovery::backend;
				extra34 = {stats.discovery.load(), stats.first_result.load(), stats.last_result.load()};
			}
			// Give an actual slow connection precedence over the optional
			// transition summary. Tag only a successful extended packing.
			const bool detail35 = title == 3 && !connection && waits35;
			if (detail35) extra34[0] = waits35;
			pack32(row, title, {audio32[0], audio32[1], audio32[2], path32[0], path32[1],
				game32[0], game32[1], game32[2], game32[3]},
				extra34);
			if constexpr (std::tuple_size_v<Row> >= 524)
				if (detail35 && row[351] == 0x4e320103u) row[351] |= 0x200u;
			const word sound17 = uwp_protected_park::audio_detail.recovery17(consume);
			const word pacing = !sound17 && title == 3 ? picture_summary() : sound17;
			const word saves = uwp_manual_save::activity(consume);
			const auto receiver = uwp_queue_trace::receiver_peak.read(consume);
			const auto errors = uwp_error_classes::errors.read(consume);
			const auto network = uwp_error_classes::errors.evidence(consume);
			const auto count = [consume](auto& n)
			{
				return (std::min)(65535u, consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed));
			};
			const auto wakes = count(uwp_queue_trace::notified) | (count(uwp_queue_trace::expired) << 16);
			if (std::any_of(row.begin() + 190, row.begin() + 220, [](word n){ return n != 0; })) return;
			row[220] = tag;
			for (unsigned i = 0; i < guest.size(); ++i)
				row[190 + i / 4] |= (std::min)(guest[i], 255u) << (8 * (i % 4));
			if (any(sky) || any(cube_checks) || any(sky_detail))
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
			std::array<word, 2> install{};
			const auto trophy = uwp_trophy::stats.read(uwp_trophy::now_ms(), &install);
			const auto exit = t.phase ? uwp_shader_exit::stats.read() : std::array<word, 2>{};
			pack_timing(row, {park, t.phase ? exit : trophy, render.read(), io});
			const auto paths = [&](unsigned first)
			{
				return (std::min)(cube_paths[first], 65535u) | ((std::min)(cube_paths[first + 1], 65535u) << 16);
			};
			std::array<word, 9> fields{install[0], install[1], (row[220] & 0xfffe00u) == timing_tag ? delay : 0u,
				receiver, sound[0], sound[1], exit[1] ? uwp_shader_exit::stats.phases() : 0u, paths(0), paths(2)};
			word extra = 0;
			if (!t.phase && edges)
			{
				extra |= audio_edges;
				fields[6] = edges;
			}
			// Preserve live cube-path samples. Use a mutually exclusive
			// pair for the selected stall or this window's layout work.
			if (!fields[7] && !fields[8])
			{
				if (!t.phase && gap.waits.counts)
				{
					extra |= sleep_detail;
					fields[7] = gap.waits.recent_calls;
					fields[8] = gap.waits.counts;
				}
				else if (layouts[0])
				{
					extra |= vertex_layout;
					fields[7] = layouts[0];
					fields[8] = layouts[1];
				}
			}
			extend(row, fields);
			if (row[220] & extended) row[220] |= extra;
			row[220] |= network;
			if constexpr (std::tuple_size_v<Row> >= 307)
			{
				const bool tiles = !(row[288] & 3u) && (row[306] & uwp_rsx::tile_trace::active);
				pack_activity(row, recovery, tiles ? uwp_rsx::scanout.tiles.detail15() : draw_reuse);
				const word leads = (std::min)(stream[0], 65535u) | ((std::min)(stream[1], 65535u) << 16);
				pack_stream(row, probes, leads, tiles ? uwp_rsx::scanout.tiles.detail16() : std::array<word, 2>{});
				if (cap_max)
					pack_extra(row, saves, pacing, cache_path, {cap_min | (cap_max << 16), retired});
				else if (tiles)
					pack_extra(row, saves, pacing, tile_path, uwp_rsx::scanout.tiles.detail17());
				else
					pack_extra(row, saves, pacing, draw_path, draw17);

				// Unlike the older layout, this tag has its own renderer
				// selector even if the regular tile columns were occupied.
				const auto& trace = uwp_rsx::scanout.tiles;
				const bool mk9 = uwp_impact::tracked(extended_game);
				const word type = mk9 ? 3 : cap_max ? 1 : trace.lbp3() ? 2 : 3;
				const auto path = type == 1 ? uwp_shader::lbp2_preload.read() :
					type == 2 ? trace.detail18() : pipeline;
				pack18(row, type, {audio18[0], audio18[1], io18[0], io18[1], slots, reasons[0],
					draw18[0], draw18[1], path[0], path[1], path[2], path[3],
					reasons[1], reasons[2], reasons[3], reasons[4]});
				const auto& launch = uwp_shader::launch19;
				const auto startup = launch.read();
				// Only LBP1 has first-cap data. Reuse those two words for
				// MK9 and inFamous without overwriting timing or tile fields.
				std::array<word, 2> first{first_min | (first_max << 16), first_retired};
				// LBP2 rarely has space for the full prediction summary.
				// Keep cumulative counts in the tagged cache layout as well.
				if (type == 1 && title == 2 && !any(first))
					first = {uwp_shader::launch_cost::pair(level_deferred, level_late),
						uwp_shader::launch_cost::pair(level_jobs, level_adopted)};
				const auto fields19 = mk9 ? claims : (type == 3 && ((reasons[0] >> 4) & 15) == 4) ? pads : first;
				const auto path19 = type == 2 ? trace.detail19() :
					quartet{fields19[0], fields19[1], launch.read_ms.load(), launch.link_ms.load()};
				// Column 111 normally holds inFamous-only mixer information.
				// Retain it if populated, even if titles transition mid-window.
				word info = audio19[1];
				if (!info && title >= 1 && title <= 3) info = picker;
				if (!info && title >= 1 && title <= 3) info = rejoin;
				if (!info && mk9 && title == extended_game && (smaller_views || full_views))
					info = 0xd0000000u | (std::min)(smaller_views, 16383u) | ((std::min)(full_views, 16383u) << 14);
				word extras = audio19[0];
				if (!extras && title == 4) extras = audio27;
				if (!extras && title >= 1 && title <= 3) extras = links;
				if (!extras && mk9 && title == extended_game) extras = bursts;
				pack19(row, {extras, info, draw19[0], draw19[1],
					path19[0], path19[1], path19[2], path19[3],
					startup[0], startup[1], startup[2], startup[3], startup[4], startup[5]},
					((title == 1 || title == 2) && (search || actors || mutation[0])) ||
					(title == 2 && (cache_flush || mix_io || dispatch[1])) ||
					(title == 3 && (lbp3[0] || comparisons)) ||
					(mk9 && title == extended_game && (disc[0] || disc[1])));
				auto path20 = type == 2 ? trace.detail20() :
					quartet{materials[0], materials[1], materials[2], materials[3]};
				if (title == 2 && type != 2 && !path20[0]) path20[0] = cache_flush;
				if (title == 2 && type != 2 && !path20[1]) path20[1] = mix_io;
				if ((title == 1 || title == 2) && type != 2 && !path20[2] && !path20[3])
				{
					path20[2] = mutation[0];
					path20[3] = mutation[1];
				}
				// Keep tile counters and mixer measurements intact. The
				// high nibble marks the 10 ms peak wait quantization.
				word jobs = audio20[0];
				if (!jobs && (title == 1 || title == 2)) jobs = search;
				if (!jobs && mk9 && title == extended_game) jobs = disc[0];
				if (!jobs && title == 3 && lbp3[0])
					jobs = 0xb0000000u | (std::min)(255u, lbp3[0] & 65535u) |
						((std::min)(255u, lbp3[0] >> 16) << 8) |
						(static_cast<word>((std::min)(wide{4095}, (wide{lbp3[1]} + 9999) / 10000)) << 16);
				word flashes = audio20[1];
				if (!flashes && mk9 && title == extended_game) flashes = disc[1];
				if (!flashes && title == 3 && comparisons)
					flashes = 0xa0000000u | (std::min)(4095u, comparisons) |
						((std::min)(255u, reversals) << 12) | ((std::min)(255u, skipped_reversals) << 20);
				pack20(row, {jobs, flashes, draw20[0], draw20[1],
					path20[0], path20[1], path20[2], path20[3],
					!materials[4] && (title == 1 || title == 2) ? actors : materials[4],
					!materials[5] && title == 2 ? dispatch[1] : materials[5]});
				if (type == 2) pack22(row, trace.detail22());
				if (mk9)
				{
					const word picture = (std::min)(filtered, 65535u) | ((std::min)(selected, 16383u) << 16) |
						(word{varied} << 30) | (word{original} << 31);
					pack22(row, {source_extent, picture});
				}
				else if (type == 3 && spaced && spaced <= 65535u)
					pack22(row, {spaced | (spaced_late << 16), spaced_fence});
			}
			const bool idle_queries = !any(queries);
			const bool sky_window = (row[220] & cubes) != 0;
			const bool sky_extra = idle_queries && sky_window && (any(sky_detail) || any(cube_cache));
			if (sky_extra)
			{
				row[220] |= graphics_detail;
				std::copy(cube_cache.begin(), cube_cache.end(), row.begin() + 206);
				std::copy(sky_detail.begin(), sky_detail.end(), row.begin() + 208);
			}
			else
			{
				std::copy(queries.begin(), queries.end(), row.begin() + 206);
				// Only compress when all four original counts fit exactly.
				if (!idle_queries && !sky_window && any(query_tail) &&
					(queries[0] | queries[1] | queries[2] | queries[5]) <= 65535u)
				{
					row[220] |= graphics_detail;
					row[206] |= queries[1] << 16;
					row[208] |= queries[5] << 16;
					row[207] = query_tail[0];
					row[211] = query_tail[1];
				}
			}
			if (!t.phase)
			{
				row[215] = wakes;
				std::copy(polling.begin(), polling.end(), row.begin() + 216);
				if (any(polling_extra) && *std::max_element(polling.begin(), polling.end()) <= 65535u &&
					*std::max_element(polling_extra.begin(), polling_extra.end()) <= 65535u)
				{
					row[220] |= poll_detail;
					for (unsigned i = 0; i < 4; ++i) row[216 + i] |= polling_extra[i] << 16;
				}
				unsigned start = 212;
				if (gap.age_ms)
				{
					row[220] |= stalled;
					if (replay) row[220] |= prior_stall;
					row[212] = gap.seen;
					row[213] = gap.common;
					row[214] = gap.age_ms;
					if (!idle_queries || sky_extra) return;
					row[220] |= boot_in_query;
					start = 206;
				}
				const auto boot = uwp_spu::read_startup_report();
				const auto position = uwp_spu::boot_position.load(std::memory_order_relaxed);
				if (!gap.age_ms && !boot.mode && (position & 255))
				{
					row[212] = 0x53500000u | static_cast<word>(position & 255);
					row[213] = static_cast<word>((position >> 8) & 0x0fffffffu);
					row[214] = static_cast<word>(position >> 36);
					return;
				}
				if (const word records = uwp_shader::launch19.descriptors.load(std::memory_order_relaxed);
					records && !gap.age_ms && !boot.mode && !uwp_shader::launch19.link_ms.load(std::memory_order_relaxed))
				{
					row[212] = 0x53500006u;
					row[213] = records & 65535;
					row[214] = records >> 16;
					return;
				}
				row[start] = boot.miss_profile;
				row[start + 1] = boot.overflow;
				row[start + 2] = boot.backend_ms;
				if (idle_queries && !sky_extra && (boot.ir_cost || boot.object_cost))
				{
					row[220] |= boot_cost;
					row[209] = boot.ir_cost;
					row[210] = boot.object_cost;
				}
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
