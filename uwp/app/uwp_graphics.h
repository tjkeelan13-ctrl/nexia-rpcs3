#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstddef>

namespace uwp_graphics
{
	using word = std::uint32_t;
	using us = std::uint64_t;

	// A shader-read image without a surface alias has no expiry work in
	// texture_cache::test_if_descriptor_expired. Remember just the slots
	// that passed that check, never an image, guest address or sampler.
	struct sampler_checks
	{
		std::uint64_t recording{}, surface_tag{};
		word fragment{}, vertex{};

		// In a mixed draw, the first dirty slot or framebuffer dependency
		// can upload, evict resources or replace the recording. Only omit
		// the already-checked prefix before that point, in FS then VS order.
		void trim_prefix(word& fs, word& vs) const
		{
			auto remaining = [](word used, word clean)
			{
				const word pending = used & ~clean;
				return used & (pending | (0u - pending));
			};
			fs = remaining(fs, fragment);
			if (!fs) vs = remaining(vs, vertex);
		}

		// When no sampler can expire, the resolver has no resource to
		// access. Only inspect the RSX thread's numeric state. A dirty
		// slot outside the shader must still invalidate its cached bit.
		bool unchanged(std::uint64_t command, std::uint64_t surfaces,
			word fs, word dirty_fs, word vs, word dirty_vs) const
		{
			return command && recording == command && surface_tag == surfaces &&
				!(fs & ~fragment) && !(vs & ~vertex) &&
				!(dirty_fs & fragment) && !(dirty_vs & vertex);
		}

		bool reusable(std::uint64_t command, std::uint64_t surfaces, bool invalidated,
			word fs, word dirty_fs, word vs, word dirty_vs)
		{
			if (invalidated || !command || recording != command || surface_tag != surfaces)
			{
				recording = command;
				surface_tag = surfaces;
				fragment = vertex = 0;
				return false;
			}

			// Include changes to slots outside the current shader. A later
			// shader may reference them again after the dirty bit is consumed.
			fragment &= ~dirty_fs;
			vertex &= ~dirty_vs;
			return !(fs & ~fragment) && !(vs & ~vertex);
		}

		template<typename Descriptor>
		static void checked(word& slots, word index, const Descriptor& image, bool color)
		{
			const auto& copy = image.external_subresource_desc;
			slots &= ~(1u << index);
			if (color && image.image_handle && image.samples == 1 &&
				image.upload_context == decltype(image.upload_context)::shader_read &&
				!image.uwp_color_source && !image.is_cyclic_reference &&
				copy.op == decltype(copy.op)::nop && !copy.do_not_cache && !copy.force_bg_load && !copy.external_handle)
				slots |= 1u << index;
		}
	};

	// Message and cursor managers remain registered when empty. Both their
	// update and draw methods return immediately while invisible. Other
	// overlays can need updates even when their visible flag is false.
	template<typename Views, typename Flag>
	inline bool needs_compositor(const Views& views, word message, word cursor, Flag invalidate)
	{
		for (const auto& view : views)
		{
			if ((view->type_index != message && view->type_index != cursor) ||
				view->visible || (view->status_flags & invalidate))
				return true;
		}
		return false;
	}

	// The raw copy is legal only for a pixel-for-pixel presentation. Calibration,
	// stereo, FSR, overlays and capture all retain the complete compositor.
	inline constexpr bool direct_copy(bool compatible, bool single_sample, bool effects,
		word width, word height, word output_width, word output_height,
		int left, int top, int right, int bottom)
	{
		return compatible && single_sample && !effects && width && height &&
			width == output_width && height == output_height && !left && !top &&
			right == static_cast<int>(width) && bottom == static_cast<int>(height);
	}

	// Only the effects bit may be set. No calibration, format conversion,
	// resizing, MSAA resolve, capture or FSR operation may be bypassed.
	inline constexpr bool copy_under_overlay(word reasons, bool overlay, bool capture, bool fsr, bool matching)
	{
		return reasons == 4 && overlay && !capture && !fsr && matching;
	}

	// RGBA8 UNORM differs from the shell's BGRA8 only in channel order.
	// Fuse the permutation into the existing host copy. Unaligned access
	// is legal, both arrays are disjoint and alpha is preserved.
	inline void copy_rgba_as_bgra(std::uint8_t* out, const std::uint8_t* in, std::size_t pixels)
	{
		for (std::size_t i = 0; i < pixels; ++i)
		{
			word x;
			std::memcpy(&x, in + i * 4, sizeof(x));
			const word y = (x & 0xff00ff00u) | ((x & 0xffu) << 16) | ((x >> 16) & 0xffu);
			std::memcpy(out + i * 4, &y, sizeof(y));
		}
	}

	// The copy worker publishes one hint. A slow frame opens a short window
	// for overlapping command recording with execution. Never wait on this hint.
	inline std::atomic<bool> slow_readback{};

	// A guest ZPASS count may span several separately submitted Vulkan
	// queries. A ready first zero does not make the other pieces ready.
	// Never enter get_query_result's wait loop on an opportunistic poll.
	// Publish the sum only once, after all required pieces are available.
	template<class Indices, class Pool>
	bool probe_queries(const Indices& ids, Pool& pool, bool precise, word& result, word& later)
	{
		word sum = result;
		bool first = true;
		for (const auto index : ids)
		{
			if (!pool.check_query_status(index))
			{
				if (!first) ++later;
				return false;
			}
			// The status call populated the pool slot on this RSX thread.
			sum += pool.get_query_result(index);
			if (!precise && sum) break;
			first = false;
		}
		result = sum;
		return true;
	}

	// A forced report still needs the exact result. Dozen publishes
	// availability on the queue fence just after the submission's own
	// fence. Allow for that ordering without spinning on the driver.
	template<class Probe, class Wait, class Pause, class Cancelled>
	bool resolve_queries(Probe probe, Wait wait, Pause pause, Cancelled cancelled, word& blocked)
	{
		if (probe()) return true;
		++blocked;
		if (!wait()) return false;
		unsigned steps = 0;
		while (!probe())
		{
			if (cancelled()) return false;
			pause(steps++);
		}
		return true;
	}

	// A view can use the Vulkan "remaining" sentinel. Resolve it against
	// the image before comparing the exposed range with the guest request.
	inline void check_cube(std::array<word, 2>& counts, bool cube, word width, word height,
		word layers, word base_layer, word layer_count, word levels, word base_level, word level_count, word requested)
	{
		auto exposed = [](word total, word base, word count)
		{
			return base < total ? (std::min)(total - base, count) : 0u;
		};
		counts[0] += !cube || !width || width != height || exposed(layers, base_layer, layer_count) != 6;
		counts[1] += exposed(levels, base_level, level_count) < requested;
	}

	// One snapshot on the command recording containing the last piece
	// of a query. A recycled recording must not be charged to an old read.
	struct query_dispatch
	{
		std::uint64_t recording{};
		us started{};
		word geometry{}, ordinal{};
		bool lead{}, expedited{};

		// The query closed at the end of the very first submission and
		// the CPU asked almost immediately. There was no later work to
		// trim, only a long prefix to start before the next query.
		static bool blocked_prefix(const std::array<word, 2>& tail)
		{
			const word first_closed = (1u << 31) | (1u << 24);
			return (tail[0] & ~4095u) == first_closed && (tail[0] & 4095u) >= 192 &&
				tail[1] <= 4'000;
		}

		std::array<word, 2> describe(std::uint64_t id, word at_close, us read) const
		{
			if (!id || id != recording || read < started) return {0, UINT32_MAX};
			const bool known = at_close != UINT32_MAX && at_close <= geometry;
			const word tail = known ? geometry - at_close : 0;
			return {(std::min)(geometry, 4095u) | ((std::min)(tail, 4095u) << 12) |
				((std::min)(ordinal, 31u) << 24) | (word{lead} << 29) |
				(word{expedited} << 30) | (word{known} << 31),
				static_cast<word>((std::min)(read - started, us{UINT32_MAX - 1u}))};
		}
	};

	struct frame
	{
		word scale = 100, used_mib{}, budget_mib{}, draws{}, batches{};
		us trim_us{};
		bool direct{}, trimmed{}, spaced_geometry{}, feedback_armed{}, feedback_sent{}, feedback_tail{};
		bool overlapped{}, padded{};
		word fallback{};
		word source_extent{};
		word skipped_draws{}, pipeline_requests{}, spare_jobs{}, free_mib{};
		bool queued{}, rgba{}, idle_overlay{};
		us handoff_us{};
		// Same flip as this recording. Timings cover host work, not GPU execution.
		us setup_us{}, vertex_us{}, texture_us{}, draw_us{};
		word submits{}, vertex_requests{}, vertex_misses{}, stream_splits{}, early_dense{};
		word geometry_draws{}, geometry_passes{}, geometry_run{}, dense_splits{};
		std::uint64_t geometry_units{}, geometry_peak{};
		word host_upload_bytes{}, transfer_only_splits{};
		word burst_splits{}, early_labels{}, bind_samples{};
		us bind_total{}, bind_peak{}, program_peak{};
		word dma_event_us{}, dma_submit_us{}, dma_event_attempts{}, dma_submit_attempts{}, display_source{};
		// These three causes plus overlapped (a label) account for batches.
		// Clause and transfer-only submissions are disjoint subsets of large.
		word target_splits{}, mixed_splits{}, large_splits{}, clause_upload_splits{};
		word preload_reclaims{}, reclaims{}, unseen_retired{}, new_states{}, new_stages{}, predicted_ready{};
		word pipeline_cap{}, pipeline_retired{};
		word first_cap{}, first_retired{};
		word fan_ranges{}, dense_deferrals{}, mixed_dense{};
		word indexed_single{}, expanded_fans{}, quad_draws{}, reused_index{}, pipeline_skips{}, pipeline_binds{}, ranges_peak{}, descriptor_changes{};
		word layout_checks{}, layout_reuses{};
		word layout_relocations{}, clean_bind_reuses{};
		word stream_leads{}, stream_dense{};
		word dense17{}, reuse17{};
		word packed18{}, fast18{};
		word streams19{}, uploads19{};
		word triangles20{}, glyphs20{};
		std::array<word, 10> primitives{};
		word joined_strips{}, strip_cuts{}, cut_strips{}, host_restart_draws{};
		word postponed{}, late_links{}, prediction_jobs{}, prediction_adoptions{};
		// Producer-only, disjoint within this group. The legacy profiler
		// has separate boundaries and may overlap these measurements.
		us sampler_us{}, framebuffer_us{}, query_us{}, swap_wait_us{}, cleanup_us{}, blit_us{};
		// Reads, later-piece deferrals, early launches, submit/publication
		// time, result acquisition time (both in us), forced waits.
		std::array<word, 6> queries{};
		// Command-fence and post-fence times (us), slowest single result
		// (us) and the recording progress observed at that read.
		std::array<word, 4> query_cost{};
		std::array<word, 2> query_tail{};
		word primary_lists{};
		bool first_report_late{}, blocked_prefix{}, query_lead{}, entry_lead{}, expediting{};
		us texture_bind_us{};
		std::array<word, 4> uniforms{}; // context requests, hits, texture requests, hits
		std::array<word, 4> sky{}; // cube requests, corrections, null and valid fragment bindings
		std::array<word, 2> cube_checks{}; // unexpected face layout, fewer mips than requested
		std::array<word, 4> sky_detail{};
		std::array<word, 4> cube_paths{}; // temporary views, dimension conflicts, interpreter references, skipped clauses

		// The final 1280x720 scanout can follow smaller render passes.
		// Count widescreen draws separately from square maps and tiny
		// thumbnails. This describes the workload, not texture quality.
		word smaller_draws{}, full_draws{};
		bool observe_view(word width, word height, word count)
		{
			if (width < 640 || height < 360 || width > 4096 || height > 4096 ||
				width * 2 < height * 3 || width > height * 2) return false;
			auto& draws_at_size = width < 1280 || height < 720 ? smaller_draws : full_draws;
			draws_at_size += (std::min)(count, UINT32_MAX - draws_at_size);
			return true;
		}

		// LBP color passes only. Other sizes still count toward the total,
		// so a third extent can hide a majority but never create a false one.
		struct view_bin { word extent{}, draws{}; };
		std::array<view_bin, 2> views{};
		enum : word { gamma = 1, limited = 2, stereo = 4, auto_aa = 8,
			guest_msaa = 16, host_msaa = 32, dropped_msaa = 64, view_measured = 128 };
		word view_flags{};
		void observe_color(word width, word height, word count, bool guest_multi, bool host_multi)
		{
			if (!count || !observe_view(width, height, count)) return;
			if (guest_multi) view_flags |= guest_msaa;
			if (host_multi) view_flags |= host_msaa;
			if (guest_multi && !host_multi) view_flags |= dropped_msaa;
			if (width > 4095 || height > 4095) return;
			const word extent = width | (height << 12);
			auto& bin = views[views[0].extent && views[0].extent != extent];
			if (bin.extent && bin.extent != extent) return;
			bin.extent = extent;
			bin.draws += (std::min)(count, UINT32_MAX - bin.draws);
		}

		void finish_query(us elapsed, us fence, us publication, word guest_draws, bool split,
			std::array<word, 2> tail = {})
		{
			const auto add = [](word& dest, us delta)
			{
				dest += static_cast<word>((std::min)(delta, us{UINT32_MAX - dest}));
			};
			add(queries[4], elapsed);
			add(query_cost[0], fence);
			add(query_cost[1], publication);
			// The first report can be tiny yet blocked behind hundreds
			// of earlier draws. Distinguish a command wait from late
			// result publication or a genuinely large query.
			if (queries[0] == 1 && fence >= 50'000 && draws >= 192 &&
				guest_draws && guest_draws <= 64 && !split)
			{
				first_report_late = true;
				blocked_prefix = query_dispatch::blocked_prefix(tail);
			}
			if (elapsed <= query_cost[2]) return;
			query_tail = tail;
			query_cost[2] = static_cast<word>((std::min)(elapsed, us{UINT32_MAX}));
			const auto mib = static_cast<word>((us{host_upload_bytes} + 0xfffff) >> 20);
			query_cost[3] = (std::min)(draws, 1023u) | ((std::min)(guest_draws, 255u) << 10) |
				((std::min)(mib, 63u) << 18) | ((std::min)(queries[0], 63u) << 24) |
				(queries[2] ? 1u << 30 : 0u) | (split ? 1u << 31 : 0u);
		}

		us timed_us() const
		{
			return sampler_us + framebuffer_us + query_us + swap_wait_us + cleanup_us + blit_us;
		}
	};

	// A framebuffer change, query or blit can drain older swaps. Remove
	// nested work from the caller instead of charging the same wait twice.
	template<typename Clock>
	class stage_timer
	{
		frame& stats;
		us& field;
		Clock clock;
		bool active;
		us start, prior;

	public:
		stage_timer(frame& f, us frame::* member, Clock now, bool measure = true)
			: stats(f), field(f.*member), clock(now), active(measure),
			  start(active ? clock() : 0), prior(active ? f.timed_us() : 0) {}
		stage_timer(const stage_timer&) = delete;
		stage_timer& operator=(const stage_timer&) = delete;
		~stage_timer()
		{
			if (!active) return;
			const auto end = clock();
			const auto nested = stats.timed_us() - prior;
			if (end > start && nested < end - start) field += end - start - nested;
		}
	};

	// Do not throw away a game's warm shaders while the intro is still
	// running. The reserve is untouched. Use different admission and
	// retention thresholds to avoid a mass purge on a transient peak.
	struct pipeline_budget
	{
		us next_probe{}, evicted{};
		word free_mib{}, capacity = 512;
		bool keep_lbp2{}, keep_lbp1{}, keep_lbp3{};
		word retained{}, costly_set{};

		// A .38 story session spent 1,075 of 1,092 draw requests relinking
		// preloads. One drop from 2,432 to 1,024 retired 1,492 programs.
		// Carry forward only a previously admitted, expensive startup set.
		// The original retention and prediction policies remain independent.
		word protect_launch(bool adjustable, word normal_limit, word admitted, word reserve_mib,
			word video_free_mib, word linked, word slow, bool levels = false)
		{
			const word reserve = (std::max)(reserve_mib, 1280u);
			const word extra = free_mib > reserve ? free_mib - reserve : 0;
			if (!adjustable || normal_limit <= 512 || video_free_mib < 896 || extra < 64 ||
				linked < 1024 || us{slow} * 4 < linked)
			{
				costly_set = 0;
				return admitted;
			}
			// Require at least one quarter of the launch calls to have
			// taken 50 ms or more. Never expand on a marginal recovery.
			// Roll off from 4,096 to 1,024 across 128 MiB above the
			// existing 64 MiB guard, in groups of 96 per 4 MiB.
			// On a deferred story route a soft dip retired 1,746 unseen
			// programs then stalled new draws for 25 seconds. Carry only
			// previously granted objects. Never increase this allowance on
			// recovery or admit predictions against it. Real pressure, a
			// tight video heap or <64 MiB above reserve still win above.
			const word floor = keep_lbp2 && levels && video_free_mib >= 1024 ? 2048u : 1024u;
			const word ceiling = (std::max)(floor, 1024u + (std::min)(32u, (extra - 64) / 4) * 96u);
			const word prior = (std::max)(costly_set, admitted > normal_limit ? admitted : 0u);
			costly_set = (std::min)({prior, linked, ceiling});
			return (std::max)(admitted, costly_set);
		}

		word retirement_batch(bool adjustable, word normal_limit, word target) const
		{
			if (target) return 48;
			if (!adjustable || normal_limit <= 512) return 0;
			if (keep_lbp2 && (retained == 2432 || retained == 2560)) return 4;
			return keep_lbp2 && retained > 2688 ? 12 : 24;
		}

		template <typename Probe>
		word normal(bool automatic, word limit, us now, word reserve_mib, Probe probe, bool pressure = false)
		{
			if (!automatic || limit != 512) return limit;
			if (!next_probe || now >= next_probe)
			{
				next_probe = now + 500'000;
				us cap = 0;
				const us used = probe(cap);
				free_mib = used && used < cap && cap >= (5ull << 30) ? static_cast<word>((cap - used) >> 20) : 0;
				const word reserve = reserve_mib < 1280 ? 1280 : reserve_mib;
				const word extra = free_mib > reserve ? free_mib - reserve : 0;
				if (extra >= (capacity >= 1152 ? 512u : 768u)) capacity = 1152;
				else if (extra >= (capacity >= 1024 ? 96u : 384u)) capacity = 1024;
				else if (extra >= (capacity >= 768 ? 64u : 192u)) capacity = 768;
				else capacity = limit;
			}
			// Memory waiters and video heap pressure override cached probes.
			if (pressure) capacity = limit;
			return capacity;
		}

		// LBP2 linked more than 2,100 pipelines during startup, then had
		// to recreate 215 of the discarded ones during play. Keep already
		// linked objects only. Idle predictions still use the normal limit.
		// Require 1,280 MiB above the app reserve to admit the larger set.
		// Subsequent samples already include its cost in the measured use.
		word retention(bool automatic, word normal_limit, word reserve_mib, word video_free_mib, word linked = 0, bool fight = false, bool levels = false)
		{
			const word reserve = (std::max)(reserve_mib, 1280u);
			const word extra = free_mib > reserve ? free_mib - reserve : 0;
			// A dialog flip can retire already-linked fighters and arena
			// effects before the first frame. Keep a bounded working set
			// on roomy devices. Never increase a user cap, override a
			// pressure trim or spend the optimizer's memory reserve.
			if (fight)
			{
				const bool admit = automatic && normal_limit > 512 && (retained ?
					extra >= 256 && video_free_mib >= 384 : extra >= 768 && video_free_mib >= 640);
				if (!admit) retained = 0;
				else if (linked > 1344 && video_free_mib >= 896 && extra >= (retained > 1536 ? 512u : 1024u))
					retained = linked > 1664 ? 2048 : 1792;
				else retained = 1536;
				return retained ? retained : normal_limit;
			}
			// A long LBP3 session recorded 1,030 live objects and 384
			// retirements. Give that working set room only after linking.
			// Leave the prediction ceiling and emergency trim unchanged.
			if (keep_lbp3)
			{
				const bool room = retained ? extra >= 256 && video_free_mib >= 256 :
					extra >= 768 && video_free_mib >= 512;
				retained = automatic && normal_limit > 512 && room ? 1472u : 0u;
				return retained ? retained : normal_limit;
			}
			// The first game lost every warm state it subsequently had
			// to rebuild. Admit enough for its ~1,500-state route, with
			// hysteresis on both heaps. Never raise speculative admission.
			if (keep_lbp1)
			{
				const bool room = retained ? extra >= 384 && video_free_mib >= 384 :
					extra >= 1024 && video_free_mib >= 512;
				// The long .31 session linked 1,860 and reclaimed 349.
				// Keep a little space for new material, but do not grow in
				// response to pressure, an unmeasured launch or a user cap.
				const bool large = linked > 1664 && linked <= 2112 && video_free_mib >= 896 &&
					extra >= (retained == 2112 ? 384u : 1024u);
				retained = automatic && normal_limit > 512 && room ? (large ? 2112u : 1664u) : 0u;
				return retained ? retained : normal_limit;
			}
			// LBP2 linked ~2,424 objects before play. A story transition
			// then lost 744 in one minute when free memory dipped below
			// 1,536 MiB. Use spare room for already linked programs, and
			// step down through 2,048 before 1,664 when both heaps allow.
			// .33: a brief 1,428 MiB free sample retired 1,656, then
			// 118 of 118 new links in a later window rebuilt preloads.
			// Only step down gently if this renderer already admitted a
			// full story set. Never enlarge it on marginal headroom.
			if (!automatic || !keep_lbp2 || normal_limit <= 512 || video_free_mib < 384)
				retained = 0;
			// Leave room for a bounded group of deferred variants and
			// 128 demand slots while the opening has substantial headroom.
			// A soft dip may keep the set but cannot enlarge it.
			else if (levels && linked >= 2048 && linked <= 2816 && video_free_mib >= 1024 && extra >= 1280)
				retained = ((linked + 192 + 127) / 128 + 1) * 128;
			else if (levels && linked >= 2048 && linked <= 2816 && retained >= linked + 320 &&
				video_free_mib >= 896 && extra >= 384)
				retained = (std::min)(retained, linked + 320);
			// .37 linked 3,526 programs but the upper cutoff at 2,688
			// reduced the cap to 2,560 before play. 968 unseen programs
			// were discarded, then 349 preloads had to be rebuilt.
			// Admit an existing set plus one 128-program demand margin
			// only with both heaps roomy. Never spend this on prediction.
			else if (linked > 2688 && video_free_mib >= 1024 && extra >= 1280)
				retained = (((std::min)(linked, 3968u) + 127u) / 128u + 1u) * 128u;
			else if (linked > 2688 && retained > 2688 && video_free_mib >= 896 && extra >= 192)
			{
				// The sampled free bytes already include these programs.
				// Release cold groups as the measured reserve shrinks and
				// require full admission headroom before growing again.
				if (extra < 256) retained = (std::min)(retained, 3072u);
				else if (extra < 320) retained = (std::min)(retained, 3328u);
			}
			else if (linked > 2304 && video_free_mib >= 896 &&
				extra >= (retained >= 2688 ? 256u : 1024u))
				retained = 2688;
			else if (linked > 2304 && video_free_mib >= 896 &&
				retained >= 2432 && extra >= 128 && extra < 512)
				retained = (std::min)(retained, extra >= 192 ? 2560u : 2432u);
			else if (video_free_mib >= 768 && extra >= (retained >= 2560 ? 512u : 1536u))
				retained = 2560;
			else if (video_free_mib >= 512 && extra >= (retained >= 2304 ? 256u : 1280u))
				retained = 2304;
			else if (video_free_mib >= 768 && retained >= 2048 && extra >= 192)
				retained = 2048;
			else if (extra >= (retained ? 192u : 768u))
				retained = 1664;
			else
				retained = 0;
			return retained ? retained : normal_limit;
		}
	};

	// Only reclaim cold pipelines if the first optimizer job cannot run.
	// A completion between frames also breaks the streak. Give deferred
	// disposal time to free memory before considering a second collection.
	struct optimizer_relief
	{
		us since{}, next{};
		word passes{}, progress{};

		word target(bool stalled, word limit, word completed, us now)
		{
			if (completed != progress)
			{
				progress = completed;
				since = 0;
			}
			if (!stalled || limit != 512 || now < next || passes >= 2)
			{
				since = 0;
				return 0;
			}
			if (!since || now < since) since = now;
			if (now - since < 1'500'000) return 0;
			since = 0;
			next = now + 5'000'000;
			return ++passes == 1 ? 256 : 192;
		}
	};

	// Presentation and command recording may overlap. Send a single-use
	// hint back to the producer. Never read its live command state here.
	// The submit timestamp also prevents an old hint surviving a pause.
	struct fight_feedback
	{
		std::atomic<us> ticket{};
		word streak{}; // protected by the frame mutex in uwp_present_frame

		void delivered(us interval, us fence, us submitted, const frame& g)
		{
			const bool useful = submitted && interval >= 18'000 && interval <= 34'000 &&
				fence >= 3'000 && fence <= interval && g.geometry_draws >= 192 &&
				g.geometry_draws <= 768 && !g.host_upload_bytes && !g.pipeline_requests &&
				!g.queries[0] && g.skipped_draws <= g.geometry_draws / 8;
			streak = useful ? (streak ? 2u : 1u) : 0;
			ticket.store(streak == 2 ? submitted : 0, std::memory_order_relaxed);
		}

		bool take(us now)
		{
			const us t = ticket.exchange(0, std::memory_order_relaxed);
			return t && now >= t && now - t <= 66'668;
		}
	};
	inline fight_feedback arena_feedback;

	struct scheduler
	{
		frame current{};
		optimizer_relief relief{};
		pipeline_budget pipelines{};
		word remaining{}, pending{};
		us previous_submit{}, previous_idle{};
		word busy_frames{}, dense_frames{}, stream_frames{}, previous_draws{};
		word costly_frames{}, dense_pressure{}, geometry_pressure{}, compact_pressure{}, arena_pressure{};
		bool query_pressure{}, previous_prefix{}, infamous{}, mk9{}, probe_views{};
		word arena_setup{}, arena_overlap{}, compact_setup{};
		bool arena_lead{}, fence_lead{};
		word lead_frames{};
		// Repeated video-sized uploads can arrive in bursts interspersed
		// with otherwise fast frames. Only arm on a late, busy stream. A
		// sign-in pause, a FIFO stall or a reset idle counter cannot arm it.
		static constexpr word stream_bytes = 3u << 20;

		// A fast final readback does not mean recording the scene was fast.
		// Use submission intervals only to open the existing target-change
		// path. Ignore long stalls, reset counters, idle waits and thin frames.
		void observe_submission(us now, us idle)
		{
			const us elapsed = now > previous_submit ? now - previous_submit : 0;
			// A busy 60 Hz fight often has only ~300 draws. The generic
			// 43 ms / 384 draw rule misses this case entirely. Require two
			// late, active frames and exclude level changes and guest waits.
			const bool late_fight = mk9 && previous_submit && elapsed >= 18'000 && elapsed <= 34'000 &&
				idle >= previous_idle && current.geometry_draws >= 192 && current.geometry_draws <= 512;
			const bool arena = late_fight && idle - previous_idle <= elapsed / 5 &&
				!current.skipped_draws && current.host_upload_bytes < stream_bytes;
			// The .33 fight averaged 332 draws at 43 FPS, but only 272
			// of 2,598 samples met the 80% activity gate. When setup alone
			// took half a 60 Hz frame, overlap the first batch even with
			// modest idle time or a few missing passes. Exclude fresh
			// requests and uploads. The second batch keeps the old gates.
			const bool overlap = late_fight && idle - previous_idle <= elapsed / 3 &&
				current.geometry_draws >= 256 && current.setup_us >= 8'333 &&
				current.skipped_draws <= 6 && !current.pipeline_requests && !current.host_upload_bytes;
			// A repeated 3+ ms presentation fence is independent of CPU
			// setup cost. In .35 a busy 60 s window spent 15.3 s on
			// readback fences. Use only fresh, comparable producer work.
			fence_lead = mk9 && arena_feedback.take(now) && previous_submit &&
				elapsed >= 16'667 && elapsed <= 34'000 && idle >= previous_idle &&
				idle - previous_idle <= elapsed / 2 && current.geometry_draws >= 192 &&
				current.geometry_draws <= 768 && !current.host_upload_bytes &&
				!current.pipeline_requests && !current.queries[0] &&
				current.skipped_draws <= current.geometry_draws / 8;
			arena_overlap = overlap ? (arena_overlap ? 2u : 1u) : 0;
			arena_pressure = arena ? (arena_pressure ? 2u : 1u) : 0;
			// The long arena pass is often still being recorded when the
			// first batch has finished. Only train on two heavy setup
			// intervals, not shaders loading or one delayed menu frame.
			arena_setup = arena && current.geometry_draws >= 336 && current.setup_us >= 10'000 ?
				(arena_setup ? 2u : 1u) : 0;
			// The .40 Komplete fights averaged 225-277 draws, below the
			// 336-draw threshold. Train separately on two clean, CPU-heavy
			// frames. A fresh display-fence hint is also required to submit.
			const bool compact_fight = late_fight && current.geometry_draws < 336 &&
				idle - previous_idle <= elapsed / 3 && current.setup_us >= 8'333 &&
				!current.skipped_draws && !current.pipeline_requests && !current.host_upload_bytes &&
				!current.queries[0];
			compact_setup = compact_fight ? (compact_setup ? 2u : 1u) : 0;
			const bool busy = previous_submit && elapsed >= 43'000 && elapsed <= 125'000 &&
				idle >= previous_idle && idle - previous_idle < elapsed / 3 && current.draws >= 384;
			// A producer narrowly missing 30 Hz can leave thousands of draws
			// on the CPU even with a short display fence. Only adjust geometry
			// spacing after two active, dense frames. Keep the ordinary target
			// and upload budgets independent of this earlier threshold.
			const bool producing = previous_submit && elapsed >= 34'000 && elapsed <= 125'000 &&
				idle >= previous_idle && idle - previous_idle < elapsed / 10 && current.draws >= 4096;
			const bool saturated = producing && current.geometry_draws >= 8192;
			// A moving camera can straddle the 8192-draw boundary. Require
			// two CPU-heavy passes, substantial work and no large stream
			// before using a proportional deadline in that smaller scene.
			const bool geometry = producing && current.geometry_draws >= 6144 &&
				current.geometry_units >= (1u << 20) && current.host_upload_bytes < stream_bytes &&
				current.setup_us + current.vertex_us >= 13'000;
			geometry_pressure = geometry ? (geometry_pressure ? 2u : 1u) : 0;
			dense_pressure = saturated ? (dense_pressure ? 2u : 1u) : 0;
			// inFamous can spend more than 13 ms on setup and vertices
			// even when the entire pass falls just below 8192 draws. Do
			// not infer a stable workload from one scene transition.
			const bool compact = infamous && geometry && current.geometry_draws >= 7168 &&
				current.geometry_draws < 8192 && current.host_upload_bytes < (512u << 10);
			compact_pressure = compact ? (compact_pressure ? 2u : 1u) : 0;
			const bool streaming = previous_submit && elapsed >= 43'000 && elapsed <= 500'000 &&
				idle >= previous_idle && idle - previous_idle < elapsed / 3 &&
				current.draws >= 384 && current.host_upload_bytes >= stream_bytes;
			if (streaming) stream_frames = 6;
			else if (!elapsed || elapsed > 500'000 || idle < previous_idle) stream_frames = 0;
			else if (stream_frames) --stream_frames;
			// Short scenes can upload several full-size images before
			// drawing. Require consecutive late, busy submissions with
			// measured texture cost. This can advance a completed geometry
			// submission, never a general target-change kick.
			const bool costly = previous_submit && elapsed >= 43'000 && idle >= previous_idle &&
				idle - previous_idle < elapsed / 3 && current.draws >= 32 &&
				current.texture_us >= 20'000 && current.host_upload_bytes >= mixed_upload;
			costly_frames = costly ? (costly_frames ? 2u : 1u) : 0;
			previous_submit = now;
			previous_idle = idle;
			busy_frames = busy ? (busy_frames ? 2u : 1u) : 0;
		}

		us first_draw{};
		static constexpr word large_upload = 16u << 20;
		static constexpr word mixed_upload = large_upload / 4;
		bool previous_stream{}, short_stream{};
		bool sustained_geometry{};
		word large_uploads{}, upload_splits{}, combined_splits{}, mixed_splits{};
		word upload_bytes{};
		bool single_large_upload{};
		enum class upload_type { plain, swap, deswizzle };
		enum class upload_point { blit_or_wait, after_clause, before_draw };
		word plain_splits{}, swap_splits{}, before_draw_splits{};
		bool plain{}, swapped{};
		std::uint64_t upload_recording{};

		// Count one copy of the actual color data. A padded source and
		// temporary conversion buffers must not inflate an upload hint.
		// Validate every level against the uploader's computed footprint.
		struct host_color
		{
			word bytes{}, levels{};
			bool valid{};

			void add(word layer, word level, word depth, word columns, word rows,
				word block_bytes, word pitch, word footprint)
			{
				if (!valid) return;
				const std::uint64_t row = std::uint64_t{columns} * block_bytes;
				if (layer || level != levels || depth != 1 || !row || !rows || row > pitch ||
					std::uint64_t{pitch} * rows != footprint)
				{
					valid = false;
					return;
				}
				++levels;
				const auto size = static_cast<word>(row * rows);
				bytes += (std::min)(~word{} - bytes, size);
			}
		};

		void submitted()
		{
			pending = 0;
			first_draw = 0;
			upload_bytes = 0;
			single_large_upload = false;
			plain = swapped = false;
			upload_recording = 0;
		}

		void next_frame(bool enabled, bool late)
		{
			// A single expensive scene change should not alter the spacing.
			// Count completed frames only. This never enables a submission.
			dense_frames = enabled && current.draws >= 4096 ? (dense_frames ? 2u : 1u) : 0;
			// Only use the prior frame as a hint. All byte and draw credit
			// for a submission must belong to the new command recording.
			sustained_geometry = dense_frames >= 2 && previous_draws >= 16'384 &&
				current.geometry_draws >= 16'384 && current.host_upload_bytes < (256u << 10);
			previous_draws = enabled ? current.geometry_draws : 0;
			previous_stream = enabled && current.draws >= 384 && current.host_upload_bytes >= mixed_upload;
			// A short frame can repeatedly upload a large texture even when
			// running smoothly. Only arm the next frame after costly texture
			// work on the producer, never from a long flip or FIFO wait alone.
			short_stream = enabled && current.draws >= 32 && current.draws < 384 &&
				current.texture_us >= 20'000 && current.host_upload_bytes >= mixed_upload;
			query_pressure = enabled && current.query_us >= 20'000 && current.queries[5] && current.draws >= 32;
			previous_prefix = query_pressure && current.blocked_prefix;
			if (!enabled || current.draws < 96 || !current.queries[0]) lead_frames = 0;
			else if (current.first_report_late) lead_frames = 2;
			else if (lead_frames) --lead_frames;
			current = {};
			submitted();
			arena_lead = false;
			if (!enabled) fence_lead = false;
			current.feedback_armed = fence_lead;
			if (!enabled) remaining = stream_frames = costly_frames = dense_pressure = geometry_pressure = compact_pressure = arena_pressure = arena_setup = arena_overlap = compact_setup = 0;
			else if (late) remaining = 8;
			else if ((busy_frames >= 2 || stream_frames) && remaining < 3) remaining = 3;
			else if (remaining) --remaining;
		}

		bool fence_ready() const
		{
			return mk9 && fence_lead && !remaining && !current.batches && !current.dense_splits &&
				!previous_stream && !stream_frames && !current.queries[0] && !lead_frames && !query_pressure &&
				!current.pipeline_requests && !current.host_upload_bytes && !upload_bytes &&
				current.skipped_draws <= previous_draws / 8;
		}

		bool arena_ready() const
		{
			if (!mk9 || current.batches || current.dense_splits) return false;
			if (arena_pressure >= 2 && !current.skipped_draws && current.host_upload_bytes < stream_bytes) return true;
			return arena_overlap >= 2 && current.skipped_draws <= 6 && !current.pipeline_requests &&
				!current.host_upload_bytes && !current.queries[0] && !query_pressure && !lead_frames;
		}

		// The first submission only borrows a second ordinary slot
		// when it started early in a heavy frame. Keep fresh uploads,
		// labels, queries and every existing safety check ahead of it.
		bool arena_tail() const
		{
			return mk9 && (arena_setup >= 2 || (compact_setup >= 2 && current.feedback_sent)) &&
				arena_lead && current.batches == 1 &&
				current.target_splits == 1 && !current.dense_splits && !current.skipped_draws &&
				!current.host_upload_bytes && !current.queries[0] && !query_pressure &&
				!lead_frames && !previous_stream && !stream_frames &&
				(!current.feedback_sent || (!current.pipeline_requests && !upload_bytes));
		}

		bool active() const { return (remaining && current.batches < 2) || arena_ready() || arena_tail() || fence_ready(); }

		// A delayed host visibility read can end a frame with a fast
		// presentation fence. Send the completed query before the next
		// pass can append more work to its submission. Use one existing
		// target-change slot and only work from this recording.
		bool query_candidate() const
		{
			const bool short_first = lead_frames && !current.queries[0] && pending >= 2;
			return ((query_pressure && pending >= 16) || short_first) && current.batches < 2 && !current.queries[2];
		}

		// A delayed query may sit at the very end of a long recording.
		// Start the commands ahead of it at an ordinary pass boundary.
		// Reserve the other slot for the report itself or a transfer.
		bool lead_candidate() const
		{
			return lead_frames && !current.batches && !current.queries[0] &&
				pending >= 96 && upload_bytes < mixed_upload;
		}

		bool at_query_lead()
		{
			if (!lead_candidate()) return false;
			current.query_lead = true;
			++current.target_splits;
			++current.batches;
			submitted();
			return true;
		}

		// No target change this time. Use the first slot only on a
		// repeat of the measured long recording, for exactly one frame.
		bool entry_candidate(word geometry) const
		{
			return previous_prefix && lead_candidate() && !current.primary_lists &&
				!current.dense_splits && pending >= 192 && geometry >= 192;
		}

		bool at_query_entry(word geometry)
		{
			if (!entry_candidate(geometry) || !at_query_lead()) return false;
			current.entry_lead = true;
			return true;
		}

		// A guest report closes a query then can immediately start the
		// next. A discard or context switch must never trigger a launch.
		template<class Query>
		bool report_candidate(const Query& query, bool in_draw) const
		{
			return query_candidate() && query.owned && query.active && query.num_draws && !in_draw;
		}

		bool at_query_boundary()
		{
			if (!query_candidate()) return false;
			++current.queries[2];
			current.expediting = true;
			++current.target_splits;
			++current.batches;
			submitted();
			return true;
		}

		// Only credit copies on this primary list, never an async chain
		// or a GPU-resident source. Scheduling happens outside the lock.
		static constexpr bool track_upload(bool enabled, bool primary, bool color, bool resident, word layers)
		{
			return enabled && primary && color && !resident && layers == 1;
		}

		void check_recording(std::uint64_t recording)
		{
			// A DMA cleanup can reset and restart the same command buffer
			// without visiting the renderer's regular submit callback.
			if (upload_recording && upload_recording != recording) submitted();
		}

		void uploaded(std::uint64_t recording, word bytes, upload_type type)
		{
			if (!recording || !bytes) return;
			check_recording(recording);
			upload_recording = recording;
			current.host_upload_bytes += (std::min)(~word{} - current.host_upload_bytes, bytes);
			plain |= type == upload_type::plain;
			swapped |= type == upload_type::swap;
			if (bytes >= large_upload)
			{
				if (type == upload_type::deswizzle) ++large_uploads;
				single_large_upload = true;
			}
			// Group eligible primary uploads. Saturate before adding so
			// even a long pass blocked by queries cannot wrap the counter.
			upload_bytes = bytes >= large_upload - upload_bytes ? large_upload : upload_bytes + bytes;
		}

		// Spend at most one existing upload slot on a completed stream
		// copy. Require fresh bytes on this recording, even after a DMA
		// reset. Do not split a small upload on a cold or light frame.
		bool stream_ready(bool closed = false) const
		{
			return ((stream_frames && previous_stream) || (closed && costly_frames >= 2)) && upload_bytes >= stream_bytes &&
				upload_bytes < large_upload && !current.batches;
		}

		// A first scene can have no useful prior-frame hint. A mixed
		// recording with substantial fresh work can start at a legal
		// boundary before reaching the 16 MiB transfer-only threshold.
		bool burst_ready() const
		{
			// A near-empty frame followed by a large scene upload may
			// have only a few hundred draws in total. Allow the first
			// closed pass with a mixed-sized batch to start that copy.
			const bool transition = previous_draws && previous_draws <= 32;
			return upload_bytes >= large_upload / 2 && upload_bytes < large_upload &&
				pending >= (transition ? 96u : 256u) && !current.batches && !stream_ready();
		}

		bool upload_ready(bool allow_transfer_only = false) const
		{
			return (upload_bytes == large_upload || stream_ready(allow_transfer_only) || burst_ready()) && current.batches < 2 &&
				(pending || (allow_transfer_only && !current.transfer_only_splits));
		}

		// A 3 MiB upload can arrive mid-scene, below the usual first
		// mixed threshold. Advance one existing geometry slot for that
		// recording. Never split on upload bytes alone. The shorter path
		// requires either two costly submissions or a fresh binding
		// stall during a repeated stream.
		bool streamed_geometry(std::uint64_t recording, word draws) const
		{
			if (current.stream_leads || current.dense_splits >= 2 || upload_recording != recording ||
				upload_bytes < (512u << 10)) return false;
			if (upload_bytes >= stream_bytes && pending >= 96 && draws >= 96 &&
				(costly_frames >= 2 || ((previous_stream || short_stream) && current.texture_bind_us >= 8'000)))
				return true;
			return pending >= 256 && draws >= 256 &&
				((dense_frames >= 2 && previous_draws >= 8192) || current.draws >= 4096);
		}

		// In a sustained inFamous pass the early pressure submission
		// and 3/4 deadline can leave most draws in one recording. Reuse
		// the same two slots, near 1/3 and 7/8. Never postpone a stream,
		// a late readback, or the normal absolute work limit.
		bool space_geometry(std::uint64_t units) const
		{
			return infamous && !remaining && geometry_pressure >= 2 &&
				((dense_pressure >= 2 && previous_draws >= 8192 && previous_draws < 10'240) ||
					(compact_pressure >= 2 && previous_draws >= 7168 && previous_draws < 8192)) && !current.batches &&
				current.host_upload_bytes < (512u << 10) && !current.stream_leads && units < (4u << 20);
		}

		// Only the upload action can send transfer-only work. The other
		// actions use the same guarded post-clause geometry path.
		enum class clause_action { none, upload, dense, lead, pressure, paced };
		template<typename Geometry, typename PassOpen>
		clause_action after_clause(const Geometry& batch, std::uint64_t recording, PassOpen pass_open) const
		{
			if (!pending || batch.feedback || !batch.same_recording(recording)) return clause_action::none;
			const bool upload = upload_ready(true);
			const bool space = space_geometry(batch.units) && !upload;
			// A smaller pass normally splits at 2048 and 3/4. Move its
			// first slot to 2/5 (at least 3072) so the middle recording
			// stays smaller even with the second slot closer to the flip.
			const word first = !space ? 0 : previous_draws < 8192 ?
				(std::max)(3072u, previous_draws * 2 / 5) : previous_draws / 3;
			// Preserve the second slot for a late stream. In a dense but
			// otherwise smooth pass the original first submission could
			// have picked up new assets as late as draw 8192.
			const bool pressure = !remaining && dense_pressure >= 2 && current.dense_splits < 2 &&
				current.geometry_draws >= (current.dense_splits ? 8192u : first);
			const bool dense = batch.ready(current, dense_frames, remaining || pressure, previous_draws);
			const bool lead = streamed_geometry(recording, batch.draws);
			// Retain the normal first two slots, including the stream
			// opportunity. When both prior frames were geometry bound, use
			// the second slot near 3/4 of the last frame instead of waiting
			// for a draw number the next frame may never reach. A new
			// upload, ordinary deadline or existing split has priority.
			bool paced = false;
			if (!upload && !dense && !lead && !remaining && geometry_pressure >= 2 &&
				dense_frames >= 2 && current.dense_splits < 2 && !current.batches &&
				current.host_upload_bytes < stream_bytes && batch.draws >= 2048 &&
				batch.units >= (384u << 10))
			{
				const word tail = space ? (std::min)(previous_draws - previous_draws / 8, 8192u) :
					(std::min)(previous_draws - previous_draws / 4, 7680u);
				paced = current.geometry_draws >= (current.dense_splits ? tail : first);
			}
			if (!upload && !dense && !lead && !paced) return clause_action::none;
			const bool open = pass_open();
			if (!open && upload) return clause_action::upload;
			if (open && dense && (!pressure || batch.ready(current, dense_frames, 0, previous_draws)))
				return clause_action::dense;
			if (lead) return clause_action::lead;
			if (open && paced) return clause_action::paced;
			return open && dense ? clause_action::pressure : clause_action::none;
		}

		// A scene transition can upload several MiB between passes while
		// drawing thousands of ranges without ever hitting the 16 MiB
		// transfer-only threshold. Spend one ordinary slot at a target
		// change. Repeated streaming can start earlier on the next frame.
		bool mixed_candidate() const
		{
			if (current.mixed_splits || current.batches >= 2 || !pending) return false;
			// For short passes spend only the first slot and require a
			// full fresh batch. Keep the second available for a label.
			if (current.draws < 384)
				return short_stream && !current.batches && pending >= 32 && upload_bytes >= mixed_upload;
			return upload_bytes >= (previous_stream ? mixed_upload / 2 : mixed_upload);
		}

		bool at_mixed_boundary(std::uint64_t recording, word recorded_draws)
		{
			if (!mixed_candidate() || !recording || recording != upload_recording ||
				recorded_draws < (current.draws < 384 ? 32u : 96u))
				return false;
			++mixed_splits;
			++current.mixed_splits;
			return submit_upload();
		}

		bool at_upload_boundary(bool allow_transfer_only = false)
		{
			if (!upload_ready(allow_transfer_only)) return false;
			if (burst_ready()) ++current.burst_splits;
			else if (stream_ready(allow_transfer_only)) ++current.stream_splits;
			++current.large_splits;
			return submit_upload();
		}

		// A blit or a texture load can end a pass without changing targets.
		// Never force it closed for an upload. Only a new framebuffer bind
		// before the first draw command may run inside guest BEGIN/END.
		bool at_closed_upload(std::uint64_t recording, upload_point point, bool in_draw, bool pass_open)
		{
			check_recording(recording);
			if (!recording || recording != upload_recording || pass_open ||
				(in_draw && point != upload_point::before_draw) ||
				(point == upload_point::before_draw && pending) ||
				(point == upload_point::after_clause && !pending)) return false;
			if (!at_upload_boundary(true)) return false;
			if (point == upload_point::after_clause) ++current.clause_upload_splits;
			return true;
		}

	private:
		bool submit_upload()
		{
			if (!pending)
			{
				++current.transfer_only_splits;
				++before_draw_splits;
			}
			plain_splits += plain;
			swap_splits += swapped;
			++upload_splits;
			if (upload_bytes == large_upload && !single_large_upload) ++combined_splits;
			++current.batches;
			submitted();
			return true;
		}

	public:
		template<typename Clock>
		void drew(Clock clock)
		{
			++current.draws;
			if (!pending++ && active()) first_draw = clock();
		}

		// One opportunity per frame to run a useful batch while the game
		// is waiting for a producer. Share the target-change submit budget.
		bool at_label_wait(us age)
		{
			// A short wait still needs a useful batch to amortize submission.
			// On a prolonged dependency, even a small completed batch may
			// contain work that the guest needs before writing its label.
			if (current.overlapped || current.batches >= 2 || !pending || age < 1'000) return false;
			if (pending < 32 && age < 15'000)
			{
				// Send meaningful recorded work while waiting. Keep the
				// guest signal mandatory and the one-shot limit intact.
				const bool enough = pending >= 8 || upload_bytes >= (256u << 10);
				if (!enough || age < 5'333) return false;
				++current.early_labels;
			}
			current.overlapped = true;
			++current.batches;
			submitted();
			return true;
		}

		// Only submit at an existing target change. The next draw will be
		// opening a new render pass anyway. A normal submit resets the budget
		// of pending draws, so already finely split command lists stay intact.
		bool at_target_change(us now)
		{
			if (!active() || now < first_draw) return false;
			// Start near one quarter of the previous fight frame. A
			// readback hint alone never grants a second slot.
			const bool feedback = first_draw && fence_ready() && current.geometry_draws >= 64 &&
				current.geometry_draws <= previous_draws * 3 / 4;
			// A 225-draw fight has only 86 draws between a 64-draw
			// lead and the two-thirds boundary. Scale the second group
			// only when both setup and the fence repeatedly ran long.
			const bool compact_tail = compact_setup >= 2 && arena_tail();
			const word floor = feedback ? (std::clamp)(previous_draws / 4, 64u, 96u) :
				compact_tail ? (std::clamp)(previous_draws / 3, 64u, 96u) : 96u;
			if (pending < floor || (!feedback && !remaining && !arena_ready() && !arena_tail())) return false;
			// Move just the first eligible batch to an existing framebuffer
			// boundary. Leave the second slot to labels and ordinary work.
			if (now - first_draw < (feedback ? 1'800u : arena_ready() ? 2'500u : compact_tail ? 3'000u : 4'000u)) return false;
			// The recorded fight averaged 418 draws. Start the second
			// substantial group near the last third, leaving a useful
			// CPU tail. A normal late-readback hint still takes priority.
			if (!remaining && current.batches &&
				(pending < (compact_tail ? floor : 128u) || current.geometry_draws < previous_draws * 2 / 3 ||
				 current.geometry_draws > previous_draws - previous_draws / 8))
				return false;
			// A burst can start after a light frame. Keep the last slot
			// for later work even after the first upload cleared its byte
			// count. Only defer generic hints, never labels or transfers.
			const bool reserve = previous_stream || current.mixed_splits || current.large_splits || upload_bytes >= mixed_upload;
			// At ~19k draws, two early framebuffer changes can spend both
			// hints before the first long pass. Keep the second for a later
			// pass while geometry submissions can cover the first half.
			// Release it on a long recording or a change in workload.
			if (sustained_geometry && current.target_splits == 1 && !reserve && !stream_frames &&
				current.host_upload_bytes < (256u << 10) && current.geometry_draws < (std::min)(previous_draws / 2, 10'240u) &&
				pending < 4096 && now - first_draw < 100'000)
			{
				++current.dense_deferrals;
				return false;
			}
			// In a sustained inFamous street scene the early geometry kick
			// was followed by two target kicks as well as later geometry
			// submissions. Let those submissions collect short batches.
			// Keep the 12 ms deadline and never delay uploads or a recent
			// slow readback (which starts with eight frames of credit).
			const bool street = infamous && remaining && remaining <= 3 && dense_pressure >= 2 && geometry_pressure >= 2 &&
				previous_draws >= 8192 && previous_draws < 12'288 && current.early_dense &&
				current.dense_splits && current.batches == current.target_splits &&
				current.geometry_draws < previous_draws * 2 / 3 &&
				!reserve && !upload_bytes && !stream_frames && !current.stream_leads &&
				current.host_upload_bytes < (512u << 10) && !current.skipped_draws &&
				!current.queries[0] && !query_pressure && !lead_frames;
			const word threshold = reserve || street ? 2048u : 1024u;
			// A dense split already started work on this frame. Use the
			// usual spacing for the next generic kick, unless a stream or
			// a fresh transfer would have to wait for it.
			const bool after_dense = !current.batches && current.dense_splits && dense_frames >= 2 &&
				previous_draws >= 8192 && !previous_stream && !stream_frames && !upload_bytes;
			const bool space_second = current.batches == 1 && (dense_frames >= 2 || reserve);
			if ((after_dense || space_second) && pending < threshold && now - first_draw < 12'000)
			{
				if (after_dense || street) ++current.dense_deferrals;
				return false;
			}
			// In .36 a readback hint suppressed the existing late-setup
			// path even when both fired. 320 of 461 hinted frames in a
			// busy interval still missed 18 ms. Keep the setup path only
			// for a fully drawn lead with its original 96-draw payload.
			if (current.feedback_sent && arena_tail()) current.feedback_tail = true;
			if (feedback) current.feedback_sent = true;
			arena_lead = (!feedback || (pending >= 96 && !current.skipped_draws && !current.pipeline_requests)) &&
				arena_ready() && arena_setup >= 2 && !current.host_upload_bytes &&
				current.geometry_draws >= 96 && current.geometry_draws <= previous_draws / 2;
			if (feedback && compact_setup >= 2 && !current.skipped_draws && current.geometry_draws <= previous_draws / 2)
				arena_lead = true;
			++current.target_splits;
			++current.batches;
			submitted();
			return true;
		}
	};
}
