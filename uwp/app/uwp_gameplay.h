#pragma once

#include "uwp_audio.h"
#include "uwp_audio_observations.h"
#include "uwp_diagnostics.h"
#include "uwp_graphics.h"
#include "uwp_fight_report.h"
#include "uwp_floor_probe.h"
#include "uwp_mk_draw.h"
#include "uwp_lbp_activity.h"
#include "uwp_graphics_report.h"
#include "uwp_guest_trace.h"
#include "uwp_pacing.h"
#include "uwp_queue_trace.h"
#include "uwp_window_detail.h"
#include <array>
#include <algorithm>
#include <cstdint>
#include <mutex>
#include <optional>

namespace uwp_gameplay
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	inline constexpr unsigned series = 156 + uwp_continuity::size;
	inline constexpr unsigned scheduling = series + 6 * 4;
	inline constexpr unsigned scene = scheduling + uwp_pacing::measure_count;
	using row = std::array<word, scene + 312>;
	static_assert(series == 220 && scheduling == 244 && scene == 256 && row{}.size() == 568);
	inline constexpr unsigned compatible_width = 365;
	static_assert(11 * compatible_width + 80 <= 4096); // Guaranteed fallback even with all uint32 at maximum width.

	struct scene_sample
	{
		wide now{};
		word ready_us{}, promotions{}, pair_conflicts{}, pair_duplicates{};
		word hits{}, misses{}, added{}, invalid{};
		word scans{}, wakes{}, parked{}, rechecks{}, changed{};
		word gfx_queue{}, spu_queue{}, spu_active{}, deferred{}, recovered{};
		word cache_full{}, cache_rejected{}, cache_duplicate{}, cache_bytes{};
	};

	// Snapshot the work *before* the shell copy on the submitting RSX
	// thread. It follows that image, including through the fallback path.
	struct submission
	{
		wide time{}, idle{}, wait{}, submit{};
		uwp_pacing::timings detail{};
		uwp_graphics::frame graphics{};
	};
	inline thread_local submission current_submit;

	struct counters
	{
		submission rsx{};
		wide requested{}, missing{};
		word short_calls{}, rejected{}, mixed{}, empty{}, partial{}, pipelines{}, spu{};
		word recovered{}, grace{}, quiet{};
		word bridged{}, fades{}, front_mix{}, delayed_periods{};
		word shallow{}, interrupted{}, catchup{};
		wide delay_us{};
		word unmarked{}, accelerated{};
		word inserted{}, empty_peak{}, quiet_peak{}, guarded{}, rescued{}, queue_full{};
		word extended{}, returned{}, advanced{}, hold_peak{}, partial_peak{}, partial_quiet{};
		word period_peak{}, oversleep_peak{}, advance_peak{}, send_peak{}, tag_peak{}, long_sleeps{}, long_sends{};
		word partial_covered{}, starvation_skips{}, direct_blocks{}, queue_samples{};
		wide queue_us{};
		word stamp_exits{}, short_monitors{}, late_timers{};
		word media_ticks{}, multi_ticks{}, media_limited{}, center_blocks{};
		word primary_sound{}, other_sound{}, other_written{}, other_muted{};
		word surround_ports{}, side_sound{}, bass_sound{}, bass_only{}, muted_sound{};
		word pcm_ready{}, pcm_taken{}, pcm_errors{}, pcm_empty{};
		word video_decoded{}, video_output{}, extra_checks{}, extra_hits{};
		uwp_continuity::readings sound{};
		uwp_pacing::measures dispatch{};
		// Available to both local trials and paired numeric summaries.
		word ring_rejected{}, ring_holds{}, callback_lock_misses{}, engine_glitches{}, engine_queries{};
		scene_sample loading{};
		word tag_hits{}, tag_corrections{}, tag_correction_peak{}, repeat_blocks{}, repeat_peak{};
		word front_active{}, center_active{}, stereo_difference{}, phrase_repeats{}, phrase_lag{};
		word first_loops{}, other_loops{}, port_lag{}, queue_peak{}, shortened{};
		std::array<word, 6> io{};
		uwp_queue_trace::sample events{};
		uwp_loading_probe::sample loading_waits{};
		std::array<word, 9> audio_health{};
		word nonquiet_us{};
		uwp_writer_timing::sample writer_detail{};
		uwp_device_timing::sample device_detail{};
		uwp_loading_probe::detail guest_detail{};
		uwp_window_detail::quartet source_detail{}, mixer_detail{}, polling{}, polling_extra{};
		std::array<word, 2> cube_cache{};
		word filtered_frames{};
		bool clarity{}, original{};
		uwp_loading_probe::picture_probe::change picture{};
		uwp_loading_probe::flash_probe::event flash{};
		word whole_losses{};
		uwp_floor::sample colors{};
	};

	inline counters read(submission rsx, word pipelines, word spu)
	{
		auto& a = uwp_audio::totals;
		return {rsx, a.requested_us.load(), a.missing_us.load(), a.short_callbacks.load(),
			a.rejected.load(), a.mixed_blocks.load(), a.empty_blocks.load(), a.partial_blocks.load(), pipelines, spu,
			a.recovered_blocks.load(), a.grace_blocks.load(), a.quiet_blocks.load(),
			a.bridged.load(), a.fades.load(), a.front_mix.load(), a.delayed_periods.load(),
			a.shallow.load(), a.interrupted.load(), a.catchup.load(), a.delay_us.load(),
			a.unmarked.load(), a.accelerated.load(), a.inserted.load(),
			a.empty_peak.exchange(0), a.quiet_peak.exchange(0),
			a.guarded.load(), a.rescued.load(), a.queue_full.load(),
			a.extended.load(), a.returned.load(), a.advanced.load(), a.hold_peak.exchange(0),
			a.partial_peak.exchange(0), a.partial_quiet.load(),
			a.period_peak.exchange(0), a.oversleep_peak.exchange(0), a.advance_peak.exchange(0),
			a.send_peak.exchange(0), a.tag_peak.exchange(0), a.long_sleeps.load(), a.long_sends.load(),
			a.partial_covered.load(), a.starvation_skips.load(), a.direct_blocks.load(),
			a.queue_samples.load(), a.queue_us.load(), uwp_pacing::stamp_exits.load(),
			uwp_pacing::short_monitors.load(), uwp_pacing::late_timers.load(),
			a.media_ticks.load(), a.multi_ticks.load(), a.media_limited.load(), a.center_blocks.load(),
			a.primary_sound.load(), a.other_sound.load(), a.other_written.load(), a.other_muted.load(),
			a.surround_ports.load(std::memory_order_relaxed), a.side_sound.load(std::memory_order_relaxed), a.bass_sound.load(std::memory_order_relaxed),
			a.bass_only.load(std::memory_order_relaxed), a.muted_sound.load(std::memory_order_relaxed),
			a.pcm_ready.load(), a.pcm_taken.load(), a.pcm_errors.load(), a.pcm_empty.load(),
			uwp_diagnostics::video_decoded.load(), uwp_diagnostics::video_output.load(),
			uwp_pacing::extra_checks.load(), uwp_pacing::extra_hits.load(), uwp_continuity::totals.read(), uwp_pacing::read_measures(),
			a.ring_rejected.load(), a.ring_holds.load(), a.callback_lock_misses.load(), a.engine_glitches.load(), a.engine_queries.load(), {},
			a.tag_hits.load(), a.tag_corrections.load(), a.tag_correction_peak.exchange(0), a.repeat_blocks.load(), a.repeat_peak.exchange(0),
			a.front_active.load(), a.center_active.load(), a.stereo_difference.load(), a.phrase_repeats.load(), a.phrase_lag.exchange(0),
			a.first_loops.load(), a.other_loops.load(), a.port_lag.exchange(0), a.queue_peak.exchange(0), uwp_continuity::totals.shortened.load(), uwp_pacing::take_io_sample(),
			uwp_queue_trace::take(), uwp_loading_probe::take(),
			{a.gap_loops.load(), a.late_wakes.load(), a.very_late_wakes.load(), a.wake_loss.load(), a.protected_waits.load(),
				a.pressure_ticks.load(), a.paced_ticks.load(), a.writing_checks.load(), a.no_successor.load()},
			uwp_continuity::totals.nonquiet_us.load(std::memory_order_relaxed)};
	}

	inline constexpr word narrow(wide n) { return static_cast<word>(std::min<wide>(n, UINT32_MAX)); }
	inline constexpr wide delta(wide a, wide b) { return a >= b ? a - b : 0; }

	// Both samples travel with their images. A fallback without a timestamp
	// cannot serve as a baseline for the cumulative renderer counters.
	inline uwp_guest_trace::render_sample render_interval(const submission& a, const submission& b)
	{
		uwp_guest_trace::render_sample r{};
		if (a.time && b.time > a.time)
		{
			r.submit_gap = b.time - a.time;
			// The RSX load estimator periodically resets idle. Use its visible tail.
			r.idle = b.idle >= a.idle ? b.idle - a.idle : b.idle;
			r.gpu_wait = delta(b.wait, a.wait);
			r.gpu_submit = delta(b.submit, a.submit);
			r.fifo = delta(b.detail.fifo, a.detail.fifo);
			r.jump = delta(b.detail.jump, a.detail.jump);
		}
		r.file_read_max = b.detail.longest_read;
		r.draws = b.graphics.draws;
		r.batches = b.graphics.batches;
		r.skipped_draws = b.graphics.skipped_draws;
		r.pipeline_requests = b.graphics.pipeline_requests;
		r.spare_jobs = b.graphics.spare_jobs;
		r.pacing_enabled = b.detail.enabled;
		return r;
	}

	// LBP2/3. A logical scanout may be assembled from smaller passes.
	// Keep its last extent and the strongest exact majority seen in one
	// frame. Weigh each busy frame equally for the sub-720p percentage.
	struct view_window
	{
		word source{}, flags{}, representative{}, peak{}, smaller{}, full{};
		bool varied{};

		void add(const uwp_graphics::frame& frame)
		{
			const word w = frame.source_extent & 65535u, h = frame.source_extent >> 16;
			if (!(frame.view_flags & uwp_graphics::frame::view_measured) || !w || !h || w > 4095 || h > 4095) return;
			const word extent = w | (h << 12);
			if (source && source != extent) flags |= 128u;
			source = extent;
			flags |= frame.view_flags & 127u;
			const wide total = wide{frame.smaller_draws} + frame.full_draws;
			if (total < 64 || total >= UINT32_MAX) return;
			smaller += frame.smaller_draws > frame.full_draws;
			full += frame.full_draws > frame.smaller_draws;
			for (const auto& bin : frame.views)
			{
				if (bin.draws <= total / 2) continue;
				varied |= representative && representative != bin.extent;
				if (bin.draws > peak)
				{
					peak = bin.draws;
					representative = bin.extent;
				}
			}
		}

		bool pack(row& out) const
		{
			// Borrow only two empty gap-detail columns when there is no
			// interruption. Keep both the .37 and transition tags intact.
			if (!source || (out[523] != 2 && out[523] != 3) ||
				(out[351] & ~(out[523] == 3 ? 0x1b00u : 0x900u)) != (0x4e320000u | out[523]) ||
				out[387] || out[388] || out[389]) return false;
			unsigned bytes = 80 + 18;
			for (word n : out)
			{
				bytes += 2;
				while (n >= 10) { n /= 10; ++bytes; }
			}
			if (bytes > 4096) return false;
			const wide count = wide{smaller} + full;
			const word percent = count ? static_cast<word>((smaller * 100ull + count / 2) / count) : 127u;
			out[351] |= 0x2000u;
			out[388] = source | (flags << 24);
			out[389] = representative | (percent << 24) | (word{varied} << 31);
			return true;
		}
	};

	struct window
	{
		wide time{}, requested{}, missing{}, queue_sum{};
		word streak{};
		wide incomplete_us{};
		bool supplied_quiet{};
		uwp_audio_observations::timeline audio{};
		uwp_window_detail::totals diagnostics{};
		uwp_fight_report::timings fight{};
		view_window views{};
		std::array<word, 4> uniforms{};
		word followups{}, late_followups{}, tested{}, colorful{}, with_skips{}, most_tiles{};

		void automatic(row& out, bool consume = false) const
		{
			audio.automatic(out);
			const auto quit = uwp_teardown::read();
			diagnostics.write(out, quit, quit.phase ? uwp_quit_progress::read() : uwp_quit_progress::progress{}, consume);
			if (uwp_impact::tracked(diagnostics.extended_game))
			{
				const auto extra = fight.collect(uwp_work::mk36_snapshot(consume),
					uwp_mk_draw::snapshot(), uwp_iso::stats.detail36(consume));
				const std::array<word, 3> picture{uwp_fight_report::pair(followups, late_followups),
					uwp_fight_report::pair(tested, colorful), uwp_fight_report::pair(with_skips, most_tiles)};
				uwp_fight_report::attach(out, extra, uniforms, picture);
			}
			else if (!quit.phase && out[523] && out[523] <= 4)
			{
				uwp_fight_report::attach_uniforms(out, uniforms);
			}
			const auto waits = uwp_transition_semaphore::trace.snapshot(consume);
			if (!quit.phase && out[523] == 3) uwp_transition_semaphore::pack(out, waits);
			if (!quit.phase) views.pack(out);
			if (!quit.phase && uwp_lbp_activity::tracked(out[523]))
			{
				const auto activity = uwp_save_routes::snapshot(consume);
				if (!uwp_lbp_activity::pack(out, activity) && consume)
				{
					// A gap owns these columns. Retain the observation for
					// the next eligible report in this session.
					uwp_save_routes::publish(activity[0] | (wide{activity[1]} << 32));
				}
			}
		}
		uwp_queue_trace::sample events{};
		uwp_loading_probe::sample loading_waits{};
		std::array<word, 9> audio_health{};
		std::array<word, 6> render_peaks{};

		void measure_progress(const counters& prev, const counters& now)
		{
			for (unsigned i = 0; i < events.size(); ++i)
				events[i] = i % 3 == 2 ? std::max(events[i], now.events[i]) : narrow(wide{events[i]} + now.events[i]);
			for (unsigned i = 0; i < loading_waits.size(); ++i)
				loading_waits[i] += now.loading_waits[i];
			for (unsigned i = 0; i < audio_health.size(); ++i)
				audio_health[i] = narrow(wide{audio_health[i]} + delta(now.audio_health[i], prev.audio_health[i]));
			const auto& g = now.rsx.graphics;
			const std::array<wide, 6> phases{g.sampler_us, g.framebuffer_us, g.query_us, g.swap_wait_us, g.cleanup_us, g.blit_us};
			for (unsigned i = 0; i < phases.size(); ++i)
				render_peaks[i] = std::max(render_peaks[i], narrow(phases[i]));
		}

		// The inbox also accepts older clients. Use only *inactive* optional
		// graphics lanes in this version. Never overlay a live trace, even
		// if no observations arrived. Keep the validated row width and IDs.
		void report_progress(row& out) const
		{
			const auto profile = out[288];
			if (!(profile & 1u))
			{
				std::copy(events.begin(), events.end(), out.begin() + 289);
				std::copy(loading_waits.begin(), loading_waits.end(), out.begin() + 295);
				out[298] = audio_health[0];
				if (profile & 2u)
					std::copy_n(audio_health.begin() + 1, 6, out.begin() + 300);
				else
				{
					std::copy(render_peaks.begin(), render_peaks.end(), out.begin() + 300);
					std::copy(audio_health.begin() + 1, audio_health.end(), out.begin() + 307);
				}
			}
			else if (!(profile & 2u))
			{
				std::copy_n(events.begin(), 3, out.begin() + 307);
				std::copy(loading_waits.begin(), loading_waits.end(), out.begin() + 310);
				std::copy_n(audio_health.begin(), 3, out.begin() + 313);
			}
		}

		// Fixed-cost tail on the frame thread. Reduce only on checkpoints.
		struct sample
		{
			word us, fence, draws, bytes, skipped, mixed, missing, texture, setup, signal;
		};
		std::array<sample, 16> recent{};
		wide last_requested{};
		word last_mixed{};

		void capture(row& dst) const
		{
			using namespace uwp_diagnostics;
			dst[439] = save_delays.load(std::memory_order_relaxed);
			dst[440] = vk_failure.load(std::memory_order_relaxed);
			const auto stamp = render_beat.stamp.load(std::memory_order_acquire);
			const auto now = millis();
			dst[455] = stamp & 15;
			dst[456] = stamp && now >= (stamp >> 4) ? narrow(now - (stamp >> 4)) : 0;
			dst[457] = live_draws.load(std::memory_order_relaxed);
			dst[458] = live_upload.load(std::memory_order_relaxed);
			dst[459] = exit_status(saver_phase.load(std::memory_order_relaxed));
			dst[460] = (fence_waits.load() ? 1u : 0u) | (flush_waits.load() ? 2u : 0u) |
				(event_retries.load() ? 4u : 0u) | (rsx_pending.load() ? 8u : 0u);
			dst[461] = narrow(delta(uwp_audio::totals.requested_us.load(), last_requested));
			dst[462] = narrow(delta(uwp_audio::totals.mixed_blocks.load(), last_mixed));
			dst[463] = native_failure.load(std::memory_order_relaxed);
			dst[464] = lifecycle.load(std::memory_order_relaxed) & 3u;
			dst[498] = uwp_pacing::foreground_reads.load(std::memory_order_relaxed);
			dst[499] = uwp_pacing::active_writes.load(std::memory_order_relaxed);
		}

		// Timings are aggregate correlations, never a claim about which sound played.
		void sample_audio(wide us, const counters& prev, const counters& now)
		{
			const auto add = [&](unsigned field, word a, word b) { data[field] = narrow(wide{data[field]} + delta(a, b)); };
			add(365, now.tag_hits, prev.tag_hits);
			add(366, now.tag_corrections, prev.tag_corrections);
			data[367] = std::max(data[367], now.tag_correction_peak);
			add(368, now.repeat_blocks, prev.repeat_blocks);
			data[369] = std::max(data[369], now.repeat_peak);
			add(370, now.ring_rejected, prev.ring_rejected);
			add(371, now.ring_holds, prev.ring_holds);
			add(372, now.callback_lock_misses, prev.callback_lock_misses);
			add(373, now.engine_glitches, prev.engine_glitches);
			add(374, now.engine_queries, prev.engine_queries);
			add(397, now.front_active, prev.front_active);
			add(398, now.center_active, prev.center_active);
			add(399, now.stereo_difference, prev.stereo_difference);
			add(400, now.phrase_repeats, prev.phrase_repeats);
			data[401] = std::max(data[401], now.phrase_lag);
			add(432, now.shortened, prev.shortened);
			add(418, now.first_loops, prev.first_loops);
			add(419, now.other_loops, prev.other_loops);
			data[420] = std::max(data[420], now.port_lag);
			data[421] += us > 50'000 && (now.first_loops > prev.first_loops || now.other_loops > prev.other_loops);
			data[422] = std::max(data[422], now.queue_peak);
			// The mixer may run on while a guest frame is stalled.
			data[423] += us > 100'000 && delta(now.mixed, prev.mixed) * wide{5333} >= us * 3 / 4;
			const auto blocks = delta(now.mixed, prev.mixed);
			const auto quiet = delta(now.quiet, prev.quiet);
			if (supplied_quiet && blocks > quiet)
			{
				++data[381];
				data[382] += us > 50'000;
			}
			if (blocks || now.empty != prev.empty)
				supplied_quiet = blocks && blocks == quiet && now.empty == prev.empty && now.partial == prev.partial;
			data[386] += us > 50'000 && now.repeat_blocks > prev.repeat_blocks;
		}

		void sample_scene(wide us, const counters& prev, const counters& now)
		{
			const auto& g = now.rsx.graphics;
			const auto& a = prev.loading;
			const auto& b = now.loading;
			const auto add_count = [&](unsigned col, wide amount) { data[col] = narrow(data[col] + amount); };
			add_count(258, g.skipped_draws);
			// A missed draw is an operation, not a missing frame. Count the
			// time AFTER the first affected frame, through the next delivery.
			// Each window reports only its own portion of a series.
			if (prev.rsx.graphics.skipped_draws)
			{
				incomplete_us += us;
				data[261] = std::max(data[261], narrow(incomplete_us));
			}
			else incomplete_us = 0;
			if (g.skipped_draws)
			{
				if (!data[259]) data[286] = narrow(time / 1000);
				data[287] = narrow(time / 1000);
				++data[259];
				data[260] = std::max(data[260], ++streak);
				data[262] += us > 50'000;
				data[277] += !g.draws;
				data[284] += now.interrupted > prev.interrupted;
				data[285] += now.rsx.detail.longest_read >= 20'000;
			}
			else streak = 0;
			add_count(263, g.pipeline_requests);
			data[264] = std::max(data[264], b.ready_us);
			add_count(265, delta(b.promotions, a.promotions));
			add_count(266, delta(b.pair_conflicts, a.pair_conflicts));
			add_count(267, delta(b.pair_duplicates, a.pair_duplicates));
			// Session totals include preloads before the first delivery.
			data[268] = b.hits;
			data[269] = b.misses;
			data[270] = b.added;
			data[271] = b.invalid;
			add_count(272, delta(b.scans, a.scans));
			add_count(273, delta(b.wakes, a.wakes));
			add_count(274, delta(b.parked, a.parked));
			add_count(275, delta(b.rechecks, a.rechecks));
			add_count(276, delta(b.changed, a.changed));
			data[278] += us > 34'000;
			data[279] = std::max(data[279], b.gfx_queue);
			data[280] = std::max(data[280], b.spu_queue);
			data[281] = std::max(data[281], b.spu_active);
			add_count(282, delta(b.deferred, a.deferred));
			add_count(283, delta(b.recovered, a.recovered));
		}
		// Preserve the frame associated with the slowest display fence.
		// This can be a different image from the longest delivery gap.
		// Queue-tail timing includes preceding work, so keep the previous
		// image's workload as well. No guest addresses or content.
		void sample_gpu(wide us, wide fence, const counters& prev, const counters& now)
		{
			const auto& g = now.rsx.graphics;
			const auto& prior = prev.rsx.graphics;
			// A slow producer and a slow final fence can be different frames.
			// Pair the producer interval with its own work. Never sum driver
			// counters from other threads into the RSX stage totals.
			const auto& a = prev.rsx;
			const auto& b = now.rsx;
			const auto interval = a.time && b.time > a.time ? b.time - a.time : 0;
			// Host RSX active-time estimate only. Exclude observed idle
			// counter resets, stalls longer than half a second and duplicates.
			if (interval && interval <= 500'000 && b.idle >= a.idle && b.idle - a.idle <= interval)
			{
				const auto idle = b.idle - a.idle;
				++data[433];
				data[434] += idle * 5 <= interval;
				data[435] += idle * 20 <= interval;
			}
			if (data[523] == 4)
			{
				const bool active99 = interval && interval <= 500'000 && b.idle >= a.idle &&
					b.idle - a.idle <= interval / 100;
				diagnostics.delivery(us, narrow(delta(now.whole_losses, prev.whole_losses)), active99);
			}
			data[436] += fence >= 26'667;
			data[437] += us > 34'000 && g.skipped_draws;
			if (g.free_mib && (!data[438] || g.free_mib < data[438])) data[438] = g.free_mib;
			recent[data[1] % recent.size()] = {narrow(us), narrow(fence), g.geometry_draws, g.host_upload_bytes,
				g.skipped_draws, narrow(delta(now.mixed, prev.mixed)), narrow(delta(now.missing, prev.missing)),
				narrow(g.texture_us), narrow(g.setup_us), narrow(delta(b.detail.semaphore, a.detail.semaphore))};
			last_requested = now.requested;
			last_mixed = now.mixed;
			data[453] = narrow(us);
			data[454] = narrow(fence);
			if (interval > data[402])
			{
				data[402] = narrow(interval);
				data[403] = narrow(g.setup_us);
				data[404] = narrow(g.vertex_us);
				data[405] = narrow(g.texture_us);
				data[406] = narrow(g.draw_us);
				data[407] = g.geometry_draws;
				data[408] = narrow(g.geometry_units);
				data[409] = g.host_upload_bytes;
				data[410] = g.submits;
				data[411] = g.vertex_requests;
				data[412] = g.vertex_misses;
				data[413] = narrow(delta(b.wait, a.wait));
				data[414] = narrow(delta(b.submit, a.submit));
				data[415] = narrow(time / 1000);
			}
			data[465] += g.dense_splits == 3;
			data[466] += g.burst_splits;
			data[467] += g.early_labels;
			data[468] = narrow(wide{data[468]} + g.bind_samples);
			data[469] = narrow(wide{data[469]} + g.bind_total);
			data[470] = std::max(data[470], narrow(g.bind_peak));
			data[471] = std::max(data[471], narrow(g.program_peak));
			data[472] += g.geometry_draws >= 8192 && us > 34'000;
			for (unsigned i = 0; i < now.io.size(); ++i)
			{
				auto& field = data[489 + i];
				field = (i == 2 || i == 4) ? std::max(field, now.io[i]) : narrow(wide{field} + now.io[i]);
			}
			const auto add_count = [&](unsigned col, wide amount) { data[col] = narrow(wide{data[col]} + narrow(amount)); };
			// In the 523-column format count guest fan ranges expanded on
			// the CPU separately from the uploads carrying their indices.
			add_count(500, g.fan_ranges);
			add_count(501, g.dense_deferrals);
			add_count(502, g.mixed_dense);
			add_count(503, g.indexed_single);
			add_count(504, g.expanded_fans);
			add_count(505, g.quad_draws);
			add_count(506, g.reused_index);
			add_count(507, g.pipeline_skips);
			add_count(508, g.pipeline_binds);
			data[509] = std::max(data[509], g.ranges_peak);
			// A frame can deliver a flip with no guest geometry. Measure
			// overlap with pipeline completions without assuming causality.
			if (!g.geometry_draws)
			{
				++data[510];
				if (us > 50'000)
				{
					add_count(511, us - 50'000);
					data[512] += now.pipelines > prev.pipelines;
				}
			}
			// Guest primitive IDs 1..10, before host topology conversion.
			for (unsigned i = 0; i < g.primitives.size(); ++i)
				add_count(513 + i, g.primitives[i]);
			add_count(524, g.joined_strips);
			add_count(525, g.strip_cuts);
			add_count(526, g.cut_strips);
			add_count(527, g.host_restart_draws);
			// Each delivered frame has a single workload category. A large
			// upload takes precedence even if no geometry was issued. Stage
			// timings can overlap delivery and should be compared separately.
			const bool upload = g.host_upload_bytes >= (3u << 20);
			const unsigned base = upload ? 528 : g.geometry_draws >= 4096 ? 536 : g.geometry_draws ? 544 : 552;
			add_count(base, 1);
			add_count(base + 1, us);
			add_count(base + 2, g.setup_us);
			add_count(base + 3, g.vertex_us);
			add_count(base + 4, g.texture_us);
			add_count(base + 5, g.draw_us);
			add_count(base + 6, fence);
			add_count(base + 7, g.skipped_draws != 0);
			if (!g.geometry_draws && now.pipelines > prev.pipelines)
			{
				add_count(563, 1);
				if (us > 50'000) add_count(564, us - 50'000);
			}
			add_count(565, g.descriptor_changes);
			data[566] = std::max(data[566], g.postponed);
			data[567] = std::max(data[567], g.late_links);
			data[416] += g.stream_splits;
			data[417] += g.early_dense;
			if (us > 50'000)
			{
				data[424] += g.setup_us >= 20'000;
				data[425] += g.vertex_us >= 20'000;
				data[426] += g.texture_us >= 20'000;
				data[427] += g.draw_us >= 20'000;
				data[428] += delta(b.wait, a.wait) >= 20'000;
				data[429] += delta(b.submit, a.submit) >= 20'000;
				data[430] += upload;
				data[431] += g.geometry_draws >= 4096;
				// Queue depth is sampled at delivery. It says nothing about
				// how long work was pending earlier in this interval.
				if (now.loading.gfx_queue)
				{
					add_count(560, 1);
					add_count(561, us - 50'000);
				}
				add_count(562, upload && g.skipped_draws);
			}
			if (narrow(fence) > data[63])
			{
				data[379] = (g.target_splits ? 1u : 0u) | (g.mixed_splits ? 2u : 0u) | (g.large_splits ? 4u : 0u) |
					(g.clause_upload_splits ? 8u : 0u) | (g.overlapped ? 16u : 0u);
				data[320] = narrow(time / 1000);
				data[321] = narrow(us);
				data[322] = prev.rsx.time ? narrow(delta(now.rsx.time, prev.rsx.time)) : 0;
				data[323] = g.draws;
				data[324] = g.geometry_draws;
				data[325] = narrow(g.geometry_units);
				data[326] = narrow(g.geometry_peak);
				data[327] = g.geometry_passes;
				data[328] = g.geometry_run;
				data[329] = g.batches;
				data[330] = g.dense_splits;
				data[331] = g.host_upload_bytes;
				data[332] = g.display_source;
				data[333] = g.dma_event_us;
				data[334] = g.dma_submit_us;
				data[335] = g.skipped_draws;
				data[336] = narrow(g.handoff_us);
				data[337] = narrow(prior.geometry_units);
				data[338] = prior.host_upload_bytes;
				data[339] = prior.geometry_draws;
			}
			// Peak DMA durations are independent of the display-fence frame.
			if (g.dma_event_us > data[340] || (g.dma_event_us == data[340] && g.dma_event_attempts > data[341]))
			{
				data[340] = g.dma_event_us;
				data[341] = g.dma_event_attempts;
			}
			if (g.dma_submit_us > data[342] || (g.dma_submit_us == data[342] && g.dma_submit_attempts > data[343]))
			{
				data[342] = g.dma_submit_us;
				data[343] = g.dma_submit_attempts;
			}
			data[375] = narrow(wide{data[375]} + g.target_splits);
			data[376] = narrow(wide{data[376]} + g.mixed_splits);
			data[377] = narrow(wide{data[377]} + g.large_splits);
			data[378] = narrow(wide{data[378]} + g.clause_upload_splits);
			data[344] = narrow(wide{data[344]} + g.dense_splits);
			data[345] = narrow(wide{data[345]} + g.transfer_only_splits);
			data[346] += g.display_source == 3;
			data[347] = std::max(data[347], g.host_upload_bytes);
			data[348] = std::max(data[348], narrow(g.geometry_units));
			data[349] = std::max(data[349], narrow(g.geometry_peak));
			// These are per-session totals. Ignore empty UI samples during
			// renderer teardown. Keep the last nonzero high-water marks.
			data[350] = std::max(data[350], g.unseen_retired);
			data[351] = std::max(data[351], g.predicted_ready);
			data[352] = std::max(data[352], now.loading.cache_full);
			data[353] = std::max(data[353], now.loading.cache_rejected);
			data[354] = std::max(data[354], now.loading.cache_duplicate);
			data[355] = std::max(data[355], now.loading.cache_bytes);
			data[356] = std::max(data[356], g.preload_reclaims);
			data[357] = std::max(data[357], g.reclaims);
			data[358] = std::max(data[358], g.new_states);
			data[359] = std::max(data[359], g.new_stages);
		}

		row data{};
		std::array<word, 1001> bins{}; // Ceiling ms, with a final overflow bucket.

		void add(wide us, wide fence, wide copy, const counters& prev, const counters& now)
		{
			// The monitor may serialize this window after the next boot.
			const auto game = uwp_diagnostics::game_code.load(std::memory_order_relaxed);
			data[523] = game <= 4 ? game : 0;
			if (game == 2 || game == 3) views.add(now.rsx.graphics);
			diagnostics.extended_game = uwp_impact::tracked(game) ? game : 0;
			time += us;
			audio.add(time, us, prev, now);
			diagnostics.add(now, us, fence);
			diagnostics.count_polling(prev.polling, now.polling);
			diagnostics.count_extra(prev, now);
			measure_progress(prev, now);
			sample_scene(us, prev, now);
			sample_audio(us, prev, now);
			// Counts include parallel readers. Never add their time to the frame.
			if (us > 34'000 && now.rsx.detail.small_us > data[384])
			{
				data[383] = now.rsx.detail.small_reads;
				data[384] = now.rsx.detail.small_us;
			}
			data[385] += us > 50'000 && now.rsx.detail.small_us >= 5'000;
			sample_gpu(us, fence, prev, now);
			++data[1];
			++bins[std::min<wide>((us + 999) / 1000, 1000)];
			const auto& old = prev.rsx.detail;
			const auto& detail = now.rsx.detail;
			const auto fifo = delta(detail.fifo, old.fifo);
			const auto jump = delta(detail.jump, old.jump);
			const auto semaphore = delta(detail.semaphore, old.semaphore);
			const auto& waits = detail.waits;
			uwp_window_detail::totals::sum(uniforms, now.rsx.graphics.uniforms);
			if (diagnostics.extended_game)
			{
				fight.add(us, fence, fifo + jump, semaphore, prev, now);
				followups += now.rsx.graphics.feedback_tail;
				late_followups += now.rsx.graphics.feedback_tail && us > 18'000;
				tested += now.colors.tested;
				colorful += now.colors.tiles >= 3;
				with_skips += now.colors.tiles >= 3 && now.rsx.graphics.skipped_draws;
				most_tiles = (std::max)(most_tiles, now.colors.tiles);
			}
			// A game spending 35–50 ms per frame misses 30 Hz even when
			// none of the original >50 ms hitch counters fire.
			if (us > 34'000 && us <= 50'000)
			{
				data[380] = narrow(wide{data[380]} + us - 34'000);
				data[317] += semaphore >= (us + 1) / 2;
				data[318] += waits.slept >= (us + 1) / 2;
				data[319] += fence >= (us + 1) / 2;
			}
			if (us > 50'000)
			{
				++data[2];
				data[3] += us > 100'000;
				data[27] += now.short_calls > prev.short_calls;
				data[28] += now.pipelines > prev.pipelines;
				data[37] += fifo + jump >= (us + 1) / 2;
				data[38] += semaphore >= (us + 1) / 2;
				data[39] += detail.longest_read >= 20'000;
				data[40] += now.empty > prev.empty;
				data[41] = narrow(data[41] + us - 50'000);
				// Partition the excess once per delivered frame. These signals
				// can overlap. A coincident read or upload does not prove cause.
				const auto half = (us + 1) / 2;
				const auto& g = now.rsx.graphics;
				const bool starved = fifo + jump >= half;
				const bool sync = semaphore >= half;
				const bool display = fence >= half;
				unsigned bucket = 487;
				if (unsigned(starved) + unsigned(sync) + unsigned(display) > 1) bucket = 488;
				else if (starved) bucket = detail.longest_read >= 20'000 ? 481 : 482;
				else if (display) bucket = g.host_upload_bytes >= (3u << 20) ? 483 : g.geometry_draws >= 4096 ? 484 : 485;
				else if (sync) bucket = 486;
				data[bucket] = narrow(wide{data[bucket]} + us - 50'000);
				data[49] += waits.longest >= (us + 1) / 2;
				data[50] += waits.flip >= (us + 1) / 2;
				data[51] += waits.service >= (us + 1) / 2;
				data[52] += waits.slept >= (us + 1) / 2;
				data[61] += fence >= (us + 1) / 2;
			}
			if (us > data[6])
			{
				data[6] = narrow(us);
				const auto& g = now.rsx.graphics;
				data[473] = g.geometry_draws;
				data[474] = g.host_upload_bytes;
				data[475] = narrow(g.setup_us);
				data[476] = narrow(g.texture_us);
				data[477] = narrow(g.draw_us);
				data[478] = g.dma_event_us;
				data[479] = g.dma_submit_us;
				data[480] = g.submits;
				const auto& a = prev.rsx;
				const auto& b = now.rsx;
				data[9] = a.time ? narrow(delta(b.time, a.time)) : 0;
				// The RSX load estimator occasionally zeros idle. Report
				// only the measured tail in a reset interval.
				data[10] = narrow(b.idle >= a.idle ? b.idle - a.idle : b.idle);
				data[11] = narrow(delta(b.wait, a.wait));
				data[12] = narrow(delta(b.submit, a.submit));
				data[13] = narrow(fence);
				data[14] = narrow(copy);
				data[30] = detail.enabled;
				data[31] = narrow(fifo);
				data[32] = narrow(jump);
				data[33] = narrow(semaphore);
				data[34] = detail.longest_read;
				// The .35 FIFO experiment is off. Keep its two fields reserved.
				data[42] = narrow(waits.count);
				data[43] = narrow(waits.longest);
				data[44] = narrow(waits.flip);
				data[45] = narrow(waits.service);
				data[46] = narrow(waits.slept);
				data[47] = narrow(waits.sleeps);
				data[48] = narrow(waits.longest_sleep);
			}
			data[53] = narrow(data[53] + waits.signals);
			data[54] = narrow(data[54] + waits.released);
			data[55] |= waits.hardware;
			data[56] = std::max(data[56], narrow(semaphore));
			data[57] = std::max(data[57], narrow(waits.longest));
			data[58] += semaphore > uwp_pacing::sync_target;
			data[59] = narrow(wide{data[59]} + waits.dma);
			const auto& gpu = now.rsx.graphics;
			data[60] = gpu.scale;
			data[62] += fence > 50'000;
			data[63] = std::max(data[63], narrow(fence));
			data[64] = narrow(wide{data[64]} + fence);
			data[65] = std::max(data[65], gpu.used_mib);
			data[66] = std::max(data[66], gpu.budget_mib);
			data[67] += gpu.trimmed;
			data[68] = narrow(wide{data[68]} + gpu.trim_us);
			// 69 and 70 are sampled by the existing app memory monitor.
			data[71] += gpu.direct;
			data[72] += gpu.batches;
			data[73] = narrow(wide{data[73]} + gpu.draws);
			data[74] += narrow(delta(now.recovered, prev.recovered));
			data[75] += narrow(delta(now.grace, prev.grace));
			data[76] += narrow(delta(now.quiet, prev.quiet));
			data[77] += gpu.batches != 0;
			data[78] += narrow(waits.observed);
			data[79] = std::max(data[79], narrow(waits.before_max));
			data[80] = std::max(data[80], narrow(waits.after_max));
			data[81] += narrow(waits.before_late);
			data[82] += narrow(waits.after_late);
			data[83] += waits.attempted;
			data[84] += waits.changed;
			data[85] += gpu.overlapped;
			data[86] += gpu.padded;
			data[87] |= gpu.fallback;
			data[88] += narrow(delta(now.bridged, prev.bridged));
			data[89] += narrow(delta(now.fades, prev.fades));
			data[90] += narrow(delta(now.front_mix, prev.front_mix));
			data[91] += narrow(delta(now.delayed_periods, prev.delayed_periods));
			data[92] += gpu.queued;
			data[93] = std::max(data[93], narrow(gpu.handoff_us));
			data[94] = narrow(wide{data[94]} + gpu.handoff_us);
			data[95] += gpu.rgba;
			data[96] += narrow(delta(now.shallow, prev.shallow));
			data[97] += narrow(delta(now.interrupted, prev.interrupted));
			data[98] = narrow(wide{data[98]} + delta(now.delay_us, prev.delay_us));
			data[99] += narrow(delta(now.catchup, prev.catchup));
			data[100] += waits.wakes;
			data[101] += waits.known;
			data[102] += waits.confirmed;
			// The callback can finish between two submissions. This measures
			// coincidence in a delivery interval, not which thread stalled first.
			data[103] += us > 50'000 && now.interrupted > prev.interrupted;
			data[104] += waits.ppu;
			data[105] += narrow(delta(now.unmarked, prev.unmarked));
			data[106] += narrow(delta(now.accelerated, prev.accelerated));
			data[107] += gpu.direct && gpu.idle_overlay;
			data[108] += narrow(delta(now.inserted, prev.inserted));
			data[109] = std::max(data[109], now.empty_peak);
			data[110] = std::max(data[110], now.quiet_peak);
			data[111] += narrow(delta(now.guarded, prev.guarded));
			data[112] += narrow(delta(now.rescued, prev.rescued));
			data[113] += narrow(delta(now.queue_full, prev.queue_full));
			data[114] += waits.spurs;
			data[115] += waits.assisted;
			data[116] += narrow(delta(now.extended, prev.extended));
			data[117] += narrow(delta(now.returned, prev.returned));
			data[118] += narrow(delta(now.advanced, prev.advanced));
			data[119] = std::max(data[119], now.hold_peak);
			data[120] = std::max(data[120], now.partial_peak);
			data[121] += narrow(delta(now.partial_quiet, prev.partial_quiet));
			data[122] += waits.rechecks;
			data[123] += waits.second_changes;
			data[124] = std::max(data[124], now.period_peak);
			data[125] = std::max(data[125], now.oversleep_peak);
			data[126] = std::max(data[126], now.advance_peak);
			data[127] = std::max(data[127], now.send_peak);
			data[128] = std::max(data[128], now.tag_peak);
			data[129] += narrow(delta(now.long_sleeps, prev.long_sleeps));
			data[130] += narrow(delta(now.long_sends, prev.long_sends));
			data[131] += waits.early;
			data[132] += narrow(delta(now.partial_covered, prev.partial_covered));
			data[133] += narrow(delta(now.starvation_skips, prev.starvation_skips));
			data[134] += narrow(delta(now.direct_blocks, prev.direct_blocks));
			queue_sum += delta(now.queue_us, prev.queue_us);
			data[136] += narrow(delta(now.queue_samples, prev.queue_samples));
			data[137] += narrow(delta(now.stamp_exits, prev.stamp_exits));
			data[138] += narrow(delta(now.short_monitors, prev.short_monitors));
			data[139] += narrow(delta(now.late_timers, prev.late_timers));
			data[140] += narrow(delta(now.media_ticks, prev.media_ticks));
			data[141] += narrow(delta(now.multi_ticks, prev.multi_ticks));
			data[142] += narrow(delta(now.media_limited, prev.media_limited));
			data[143] += narrow(delta(now.center_blocks, prev.center_blocks));
			data[144] += narrow(delta(now.primary_sound, prev.primary_sound));
			data[145] += narrow(delta(now.other_sound, prev.other_sound));
			data[146] += narrow(delta(now.other_written, prev.other_written));
			data[147] += narrow(delta(now.other_muted, prev.other_muted));
			data[360] += narrow(delta(now.surround_ports, prev.surround_ports));
			data[361] += narrow(delta(now.side_sound, prev.side_sound));
			data[362] += narrow(delta(now.bass_sound, prev.bass_sound));
			data[363] += narrow(delta(now.bass_only, prev.bass_only));
			data[364] += narrow(delta(now.muted_sound, prev.muted_sound));
			data[148] += narrow(delta(now.pcm_ready, prev.pcm_ready));
			data[149] += narrow(delta(now.pcm_taken, prev.pcm_taken));
			data[150] += narrow(delta(now.pcm_errors, prev.pcm_errors));
			data[151] += narrow(delta(now.pcm_empty, prev.pcm_empty));
			data[152] += narrow(delta(now.video_decoded, prev.video_decoded));
			data[153] += narrow(delta(now.video_output, prev.video_output));
			data[154] += narrow(delta(now.extra_checks, prev.extra_checks));
			data[155] += narrow(delta(now.extra_hits, prev.extra_hits));
			data[15] += narrow(delta(now.pipelines, prev.pipelines));
			data[16] += narrow(delta(now.spu, prev.spu));
			requested += delta(now.requested, prev.requested);
			missing += delta(now.missing, prev.missing);
			data[19] += narrow(delta(now.short_calls, prev.short_calls));
			data[20] += narrow(delta(now.rejected, prev.rejected));
			data[21] += narrow(delta(now.mixed, prev.mixed));
			data[22] += narrow(delta(now.empty, prev.empty));
			data[23] += narrow(delta(now.partial, prev.partial));
			for (unsigned i = 0; i < now.sound.size(); ++i)
			{
				auto& value = data[156 + i];
				value = uwp_continuity::is_peak(i) ? std::max(value, now.sound[i]) :
					narrow(value + delta(now.sound[i], prev.sound[i]));
			}
			for (unsigned i = 0; i < now.dispatch.size(); ++i)
				data[scheduling + i] = narrow(data[scheduling + i] + delta(now.dispatch[i], prev.dispatch[i]));
			// Six ordered slices in the manual test. A frame straddling
			// a boundary belongs to the slice where it started.
			if (time - us < 30'000'000)
			{
				const auto base = series + (time - us) / 5'000'000 * 4;
				data[base] += narrow(delta(now.empty, prev.empty));
				data[base + 1] += narrow(delta(now.partial, prev.partial));
				for (unsigned i : {uwp_continuity::returned_sound, uwp_continuity::device_quiet_us})
					data[base + (i == uwp_continuity::returned_sound ? 2 : 3)] += narrow(delta(now.sound[i], prev.sound[i]));
			}
		}

		word percentile(word percent) const
		{
			wide count = 0;
			for (word i = 0; i < bins.size(); ++i)
			{
				count += bins[i];
				if (count * 100 >= wide{data[1]} * percent) return i;
			}
			return 1000;
		}

		row summarize(word reason) const
		{
			row result = data;
			if (!result[387]) capture(result);
			// A later error can still add evidence to an older gap.
			if (const auto fault = uwp_diagnostics::native_failure.load()) result[463] = fault;
			if (const auto vk = uwp_diagnostics::vk_failure.load()) result[440] = vk;
			result[441] = std::min<word>(data[1], 16);
			for (word i = 0; i < result[441]; ++i)
			{
				const auto& s = recent[i];
				const auto add = [&](word j, word n) { result[j] = narrow(wide{result[j]} + n); };
				const auto peak = [&](word j, word n) { result[j] = std::max(result[j], n); };
				add(442, s.us);
				peak(443, s.us);
				peak(444, s.fence);
				peak(445, s.draws);
				add(446, s.bytes);
				add(447, s.skipped);
				add(448, s.mixed);
				add(449, s.missing);
				peak(450, s.texture);
				peak(451, s.setup);
				peak(452, s.signal);
			}
			result[0] = narrow(time / 1000);
			result[4] = percentile(95);
			result[5] = percentile(99);
			result[17] = narrow(requested / 1000);
			result[18] = narrow(missing);
			result[24] = uwp_audio::totals.target_ms.load();
			result[25] = uwp_audio::totals.stretching.load();
			result[29] = reason;
			uwp_rsx::report_graphics(result, uwp_rsx::inputs, uwp_rsx::scanout);
			report_progress(result);
			result[135] = data[136] ? narrow(queue_sum / data[136]) : 0;
			return result;
		}
	};

	// A bounded mailbox. Only the background monitor serializes the report.
	// Never hold this lock while accessing the filesystem, network or queue.
	class collector
	{
		std::mutex lock;
		window current{};
		counters previous{};
		std::optional<row> ready;
		uwp_audio_observations::timeline ready_audio{};
		row last_complete{};
		word ready_context{}, session{};
		wide boot_ms{};
		bool first = true, started = false, testing = false;

		void finish(word reason)
		{
			// A clean stop right after a pause may cover just a handful of frames.
			if (current.time < (reason == 4 ? 1'000u : 5'000'000u) || current.data[1] < (reason == 4 ? 1u : 2u)) return;
			ready = current.summarize(reason);
			ready_audio = current.audio;
			if (!testing) current.automatic(*ready, true);
			else uwp_window_detail::discard_pending();
			uwp_rsx::check_input_progress(*ready, last_complete);
			last_complete = *ready;
			// A new boot can clear the flags before the uploader takes this window.
			ready_context = uwp_diagnostics::flags.load() & uwp_diagnostics::certificate_mask;
			current = {};
			first = false;
			testing = false;
		}
	public:
		void begin(word id = 0, wide now_ms = 0)
		{
			std::lock_guard guard(lock);
			uwp_queue_trace::take();
			uwp_window_detail::discard_pending();
			uwp_trophy::stats.reset();
			uwp_shader_exit::stats.reset();
			uwp_stall_calls::gaps.reset();
			uwp_writer_timing::take();
			uwp_device_timing::take();
			session = id;
			boot_ms = now_ms;
			last_complete = {};
			first = true;
			testing = false;
			started = false;
			current = {};
		}

		// Keep an explicit trial separate from the startup benchmark. Split
		// the automatic timeline here so no frame is reported twice.
		void start_test()
		{
			std::lock_guard guard(lock);
			if (!ready) finish(3);
			current = {};
			started = false;
			testing = true;
			first = false;
		}

		void frame(wide elapsed, wide fence, wide copy, const counters& values, word height)
		{
			std::lock_guard guard(lock);
			if (elapsed && started)
			{
				current.data[26] = height;
				current.data[256] = session;
				current.data[257] = boot_ms ? narrow(delta(values.loading.now, boot_ms)) : 0;
				current.add(elapsed, fence, copy, previous, values);
				if (current.time >= (first || testing ? 30'000'000u : 60'000'000u))
					finish(testing ? 5 : first ? 1 : 2);
			}
			previous = values;
			started = true;
		}

		void sample_memory(word used_mib)
		{
			std::lock_guard guard(lock);
			if (!started || !used_mib) return;
			current.data[69] = std::max(current.data[69], used_mib);
			++current.data[70];
		}

		void boundary(bool end)
		{
			std::lock_guard guard(lock);
			if (end || current.time >= 30'000'000) finish(end ? 4 : 3);
			current.supplied_quiet = false;
			current.audio.idle_us = current.audio.quiet_us = current.audio.prior_us = 0;
			started = false;
		}

		// Attach polling holes to this window only. Avoid overwriting a
		// decisive long interruption with a smaller delay during recovery.
		void monitor_gap(const std::array<word, 13>& gap)
		{
			if (!gap[0]) return;
			std::lock_guard guard(lock);
			if (started && gap[0] > current.data[387])
			{
				std::copy_n(gap.begin(), 10, current.data.begin() + 387);
				std::copy_n(gap.begin() + 10, 3, current.data.begin() + 495);
				current.capture(current.data);
			}
		}

		// Non-consuming crash checkpoint using the existing session-end
		// schema. A periodic snapshot must not reset a manual benchmark.
		std::optional<row> checkpoint(word* context = nullptr, bool allow_short = false)
		{
			std::lock_guard guard(lock);
			if (current.time < (allow_short ? 1'000u : 5'000'000u) || current.data[1] < (allow_short ? 1u : 2u)) return {};
			if (context) *context = uwp_diagnostics::flags.load() & uwp_diagnostics::certificate_mask;
			auto snapshot = current.summarize(4);
			if (!testing) current.automatic(snapshot);
			uwp_rsx::check_input_progress(snapshot, last_complete);
			return snapshot;
		}

		std::optional<row> take(word* context = nullptr, uwp_audio_observations::timeline* audio = nullptr)
		{
			std::lock_guard guard(lock);
			auto out = ready;
			if (context) *context = out ? ready_context : 0;
			if (audio && out) *audio = ready_audio;
			ready.reset();
			return out;
		}

		void clear()
		{
			std::lock_guard guard(lock);
			ready.reset();
			current = {};
			first = true;
			testing = false;
			started = false;
		}
	};

	inline collector reports;
}
