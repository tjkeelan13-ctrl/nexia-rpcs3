#pragma once

#include "uwp_watchdog.h"
#include "uwp_guest_progress.h"
#include "uwp_pipeline_activity.h"
#include "uwp_rsx_progress.h"
#include "uwp_spu_startup_report.h"
#include "uwp_stall_capture.h"
#include "uwp_trace_upload.h"

namespace uwp_diagnostics
{
	// Keep a separate baseline for the monitor itself. The ordinary GAP
	// detector deliberately discards polling holes. Sample production,
	// playback, and work across those holes without inferring their cause.
	struct poll_activity
	{
		instant at{}, requested{}, missing{};
		number mixed{}, retries{}, sent{}, completed{}, frames{}, transitions{};
		number geometry{}, reads{}, chunks{};

		static poll_activity read(const observation& o)
		{
			const auto ev = uwp_rsx_progress::read(o.stamps.now);
			auto& a = uwp_audio::totals;
			constexpr auto order = std::memory_order_relaxed;
			return {o.stamps.now, a.requested_us.load(order), a.missing_us.load(order),
				a.mixed_blocks.load(order), ev.retries, ev.sent,
				uwp_work::graphics.snapshot(o.stamps.now).completed, o.frame, o.transitions,
				completed_geometry.load(order), uwp_pacing::completed_reads.load(order), uwp_pacing::completed_chunks.load(order)};
		}

		// [387..396] Duration, frame age, requested and missing audio us,
		// mixed blocks, retry/send and compiler deltas, shell phase, stale
		// heartbeat mask. Unknown timestamps are not evidence of a stop.
		// [495..497] Completions on RSX, guest reader and saver threads.
		using evidence = std::array<number, 13>;
		evidence difference(const poll_activity& before, const thread_stamps& st) const
		{
			if (!before.at || at <= before.at || transitions != before.transitions ||
				at - before.at < 2000 || frames < before.frames) return {};
			using uwp_gameplay::narrow;
			using uwp_gameplay::delta;
			const auto stale = [&](instant stamp) { return stamp && stamp <= before.at + 1000; };
			const auto flags = (frames == before.frames && stale(st.frame) ? 1u : 0u) |
				(stale(st.main) ? 2u : 0u) | (stale(st.overlay) ? 4u : 0u) |
				(stale(st.present) ? 8u : 0u) | (stale(st.shell >> 3) ? 16u : 0u);
			return {narrow(at - before.at), st.frame ? narrow(delta(at, st.frame)) : 0u,
				narrow(delta(requested, before.requested)), narrow(delta(missing, before.missing)),
				narrow(delta(mixed, before.mixed)), narrow(delta(retries, before.retries)),
				narrow(delta(sent, before.sent)), narrow(delta(completed, before.completed)),
				number(st.shell & 7), flags, geometry - before.geometry, reads - before.reads, chunks - before.chunks};
		}
	};

	// Owned by session_mutex. The half-second monitor never traverses game
	// threads or waits for compiler workers. The session number is the first
	// eight hex digits of a fresh random ID, never a device or title ID.
	struct automatic_reports
	{
		using format = uwp_trace_upload::format;
		using signal = uwp_stall_capture::event;
		number session{}, frame_base{}, episode{}, early{};
		instant boot{}, last_early{}, last_poll{};
		bool published{}, recorded{};
		uwp_stall_capture::detector detector{};
		uwp_rsx_progress::snapshot baseline{};

		struct window
		{
			instant start{};
			number frames{}, transitions{}, gfx{}, spu{}, retries{}, sent{}, video{};
			number waits{}, peak_gfx{}, peak_spu{}, peak_events{};
		} w{};

		void begin(std::string_view id, instant start, number initial_frames)
		{
			*this = {};
			boot = start;
			frame_base = initial_frames;
			if (uwp_trace_upload::valid_id(id))
				std::from_chars(id.data(), id.data() + 8, session, 16);
			baseline = uwp_rsx_progress::read(start);
		}

		std::string startup(const uwp_spu::startup_report& r) const
		{
			if (published || !r.mode) return {};
			return uwp_trace_upload::numeric_csv<format::boot_v1>(std::to_array<number>({
				session, r.mode, r.elapsed_ms, r.saved, r.built, r.peak, r.hits, r.misses, r.added, r.skipped, r.invalid,
				r.read_ms, r.order_ms, r.interpreter_ms, r.pack_ms, r.compile_ms, r.dispatch_ms, r.save_ms,
				r.workers, r.written, r.pack_wait_ms}));
		}

		std::string tick(const observation& o, number count, bool held, number faults)
		{
			const auto now = o.stamps.now;
			const auto hit = detector.tick(now, count, held, o.transitions);
			const bool reset = held || !count || w.frames != count || w.transitions != o.transitions ||
				now < last_poll || now - last_poll >= 2000;
			last_poll = now;
			const auto gfx = uwp_work::graphics.snapshot(now);
			const auto ev = uwp_rsx_progress::read(now);
			const number active_spu = uwp_spu::live_active.load(std::memory_order_relaxed);
			const auto restart = [&]
			{
				w = {now, count, o.transitions, gfx.completed, o.optimized, ev.retries, ev.sent, o.output};
			};
			if (reset && hit.kind == signal::none)
			{
				restart();
				recorded = false;
				return {};
			}
			// Ignore time before the first frame, across pauses or when the
			// monitor itself lost two seconds. Mirror the detector's boundary.
			w.waits |= o.waits | (number(o.fence) << 5) | (number(o.flush) << 6);
			w.peak_gfx = (std::max)(w.peak_gfx, gfx.active);
			w.peak_spu = (std::max)(w.peak_spu, active_spu);
			w.peak_events = (std::max)(w.peak_events, ev.active);
			if (hit.kind == signal::none) return {};
			if (hit.kind == signal::gap_3s)
			{
				++episode;
				recorded = early < 3 || now - last_early >= 60'000;
				if (recorded) { ++early; last_early = now; }
			}
			// Longer gaps always qualify, even after many brief loading screens.
			if (hit.kind == signal::gap_10s || hit.kind == signal::gap_30s) recorded = true;
			if (!recorded)
			{
				if (reset) restart();
				return {};
			}

			const auto age = [&](instant t) -> number
			{
				if (t < boot || !t) return UINT32_MAX;
				return now <= t ? 0u : static_cast<number>((std::min)(now - t, instant(UINT32_MAX - 1u)));
			};
			const auto g = uwp_guest_progress::read();
			const auto row = uwp_trace_upload::numeric_csv<format::gap_v1>(std::to_array<number>({
				session, number(hit.kind), hit.gap_ms, episode, age(boot), count, faults & report_mask,
				age(o.stamps.main), age(o.stamps.overlay), age(o.stamps.present), number(o.stamps.shell & 7u),
				age(o.stamps.shell >> 3), o.work.used_mib, o.work.limit_mib, o.waits, number(o.fence), number(o.flush),
				exit_status(o.saver), o.built, o.loaded, o.gated, o.busy, o.packets, o.decoded, o.output, o.errors,
				o.prepared, o.queued, o.optimized, uwp_spu::live_pending.load(), active_spu,
				uwp_spu::live_deferred.load(), uwp_spu::live_stall_deferred.load(),
				gfx.active, gfx.peak, gfx.oldest_ms, gfx.longest_ms, gfx.completed, gfx.deferred, gfx.queued, gfx.peak_queued,
				ev.active, ev.retries - baseline.retries, ev.sent - baseline.sent, ev.age_ms, ev.kinds, ev.stages,
				g.samples, g.ppu_ready, g.ppu_wait, g.ppu_sync, g.ppu_event, g.ppu_net, g.ppu_timer, g.ppu_file,
				g.ppu_media, g.ppu_gpu, g.ppu_other, g.spu_ready, g.spu_wait, g.rsx, g.motion,
				age(w.start), gfx.completed >= w.gfx ? gfx.completed - w.gfx : 0u,
				o.optimized >= w.spu ? o.optimized - w.spu : 0u, ev.retries - w.retries, ev.sent - w.sent,
				o.output >= w.video ? o.output - w.video : 0u, w.waits, w.peak_gfx, w.peak_spu, w.peak_events,
				o.work.pdone, o.work.ptotal, o.work.fdone, o.work.ftotal}));
			restart();
			if (hit.kind == signal::recovered) recorded = false;
			return row;
		}
	};
}
