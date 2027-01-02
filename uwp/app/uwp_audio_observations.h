#pragma once

#include "uwp_audio.h"
#include "uwp_writer_timing.h"
#include "uwp_device_timing.h"
#include <algorithm>
#include <array>
#include <cstdint>

namespace uwp_audio_observations
{
	using word = std::uint32_t;
	using wide = std::uint64_t;

	inline constexpr word narrow(wide n) { return static_cast<word>((std::min)(n, wide{UINT32_MAX})); }
	inline constexpr word change(wide a, wide b) { return a > b ? narrow(a - b) : 0; }

	// One snapshot per delivered image. Each bit means "in this interval",
	// never "caused by". These are not estimates of physical speaker delay.
	enum flag : word
	{
		audible_lost = 1, guest_empty = 2, guest_partial = 4, host_short = 8,
		repeated = 16, mix_full = 32, wake_late = 64, shallow = 128,
		frame_late = 256, graphics = 512, sync = 1024, read_slow = 2048,
		callback_late = 4096, ring_wrap = 8192, rsx_pending = 16384, held = 32768,
		engine = 65536, video = 131072, cache_write = 262144, mixed_ahead = 524288,
		returned = 1u << 20, mix_wait = 1u << 21, vblank_wait = 1u << 22, quiet_run = 1u << 23,
		output_idle = 1u << 24, output_quiet = 1u << 25, pcm_error = 1u << 26
	};

	struct incident
	{
		word at_ms{}, frame_us{}, previous_us{}, flags{}, empty{}, partial{}, injected{}, skipped{};
		word demand_us{}, shortage_us{}, mixed{}, wake_us{}, hold_us{}, queue_us{}, queue_samples{};
		word sync_us{}, read_us{}, queued_shaders{}, active_spu{}, texture_us{}, callback_us{}, start_us{};
		word peak_return_us{}, late_calls{}, gap_returns{}, recovered{}, blocked{}, quiet_us{};
		word media_ticks{}, submissions{}, pcm_taken{}, pictures{}, entry_count{}, next_index{}, wraps{};
		word frame{}, mix_wait_us{}, vblank_us{}, callback_interval_us{}, loop_count{};
		word primary{}, other{}, pcm_empty{}, pcm_errors{};
	};

	// The monitor can take these readings without consuming frame peaks.
	// A stalled game may not deliver another image to close its window.
	struct gap_sample
	{
		wide demand{}, missing{};
		word requests{}, quiet{}, mixed{}, empty{}, partial{}, primary{}, other{}, inserted{}, full{}, late{}, pcm{}, failed{};

		static gap_sample read()
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto& a = uwp_audio::totals;
			return {a.requested_us.load(order), a.missing_us.load(order), uwp_device_timing::requests.load(order),
				uwp_continuity::totals.n[uwp_continuity::device_quiet_us].load(order),
				a.mixed_blocks.load(order), a.empty_blocks.load(order), a.partial_blocks.load(order),
				a.primary_sound.load(order), a.other_sound.load(order), a.inserted.load(order), a.queue_full.load(order),
				a.late_wakes.load(order), a.pcm_taken.load(order), a.rejected.load(order)};
		}

		gap_sample since(const gap_sample& p) const
		{
			return {change(demand, p.demand), change(missing, p.missing), requests - p.requests,
				quiet - p.quiet, mixed - p.mixed, empty - p.empty, partial - p.partial,
				primary - p.primary, other - p.other, inserted - p.inserted, full - p.full,
				late - p.late, pcm - p.pcm, failed - p.failed};
		}
	};

	// Preserve the first and most severe intervals independently of a
	// six-entry tail. Copies are fixed-size and formatted off the frame path.
	struct timeline
	{
		static constexpr word capacity = 6;
		static constexpr word schema = 0x415501;
		uwp_writer_timing::sample writer{};
		uwp_device_timing::sample device{};
		std::array<incident, capacity> last{};
		incident first{}, worst{};
		word frames{}, count{}, slow{}, with_io{}, with_gfx{}, with_sync{}, prior_us{};
		word first_source_ms{}, first_submit_ms{}, first_output_ms{};
		wide idle_us{}, quiet_us{};
		wide severity{};

		template<class Counters>
		void add(wide stamp, wide duration, const Counters& p, const Counters& c)
		{
			const auto& w = c.writer_detail;
			const auto& d = c.device_detail;
			for (unsigned i = 0; i < w.size(); ++i)
				writer[i] = i == uwp_writer_timing::peak_us ? (std::max)(writer[i], w[i]) : narrow(wide{writer[i]} + w[i]);
			for (unsigned i = 0; i < d.size(); ++i)
				device[i] = i >= uwp_device_timing::interval_us && i <= uwp_device_timing::queued_us ?
					(std::max)(device[i], d[i]) : narrow(wide{device[i]} + d[i]);

			const word previous_us = prior_us;
			prior_us = narrow(duration);
			++frames;
			const auto demand = change(c.requested, p.requested);
			const word quiet = c.sound[uwp_continuity::device_quiet_us] - p.sound[uwp_continuity::device_quiet_us];
			const bool source = c.primary_sound > p.primary_sound || c.other_sound > p.other_sound;
			// Read the measured nonquiet duration directly. The device
			// publishes quiet time and request time separately, so their
			// difference can report sound on a completely silent stream.
			const word stamp_ms = narrow((stamp + 999) / 1000);
			if (source && !first_source_ms) first_source_ms = stamp_ms;
			if (demand && !first_submit_ms) first_submit_ms = stamp_ms;
			const word signal_us = c.nonquiet_us - p.nonquiet_us;
			const bool output = signal_us >= 1'000;
			if (output && !first_output_ms) first_output_ms = stamp_ms;
			const auto prior_idle = idle_us, prior_quiet = quiet_us;
			idle_us = !demand && !quiet && !signal_us && c.mixed > p.mixed ? idle_us + duration : 0;
			quiet_us = source && !signal_us && quiet ? quiet_us + quiet : 0;
			word flags = 0;
			if (prior_idle < 100'000 && idle_us >= 100'000) flags |= output_idle;
			// The ring deliberately primes silence. Give the first sound
			// in each window time to pass through that reserve.
			const wide quiet_limit = first_output_ms ? 100'000 : 500'000;
			if (prior_quiet < quiet_limit && quiet_us >= quiet_limit) flags |= output_quiet;
			if (c.pcm_errors > p.pcm_errors) flags |= pcm_error;
			if (w[0]) flags |= audible_lost;
			if (w[7] || w[8] || w[9]) flags |= returned;
			if (c.empty > p.empty) flags |= guest_empty;
			if (c.partial > p.partial) flags |= guest_partial;
			if (c.short_calls > p.short_calls || c.missing > p.missing) flags |= host_short;
			if (c.phrase_repeats > p.phrase_repeats || c.first_loops > p.first_loops ||
				c.other_loops > p.other_loops || c.audio_health[0] > p.audio_health[0]) flags |= repeated;
			if (c.queue_full > p.queue_full) flags |= mix_full;
			if (c.events[5] >= 20'000) flags |= mix_wait;
			if (d[5] || c.engine_glitches > p.engine_glitches || c.ring_rejected > p.ring_rejected ||
				c.rejected > p.rejected || c.callback_lock_misses > p.callback_lock_misses) flags |= engine;
			if (!flags) return;

			const auto& r = c.rsx;
			const word signal = change(r.detail.semaphore, p.rsx.detail.semaphore);
			if (c.audio_health[1] > p.audio_health[1]) flags |= wake_late;
			if (c.shallow > p.shallow) flags |= shallow;
			if (duration > 50'000) flags |= frame_late;
			if (r.graphics.skipped_draws || c.loading.gfx_queue || c.pipelines > p.pipelines) flags |= graphics;
			if (signal >= 20'000) flags |= sync;
			if (r.detail.longest_read >= 20'000 || c.io[0]) flags |= read_slow;
			if (d[1]) flags |= callback_late;
			if (c.events[2] >= 20'000) flags |= vblank_wait;
			if (c.sound[uwp_continuity::device_gaps] > p.sound[uwp_continuity::device_gaps]) flags |= quiet_run;
			if (w[4]) flags |= ring_wrap;
			if (w[3]) flags |= rsx_pending;
			if (w[6] || c.sound[uwp_continuity::peak_us]) flags |= held;
			if (c.video_output > p.video_output || c.video_decoded > p.video_decoded || c.pcm_taken > p.pcm_taken)
				flags |= video;
			if (c.io[1] || c.io[3]) flags |= cache_write;
			if (c.catchup > p.catchup) flags |= mixed_ahead;

			++count;
			slow += !!(flags & frame_late);
			with_io += !!(flags & read_slow);
			with_gfx += !!(flags & graphics);
			with_sync += !!(flags & sync);
			const auto n = change(c.queue_samples, p.queue_samples);
			const auto queue = n && c.queue_us >= p.queue_us ? narrow((c.queue_us - p.queue_us) / n) : 0u;
			auto& e = last[(count - 1) % capacity];
			e = {narrow(stamp / 1000), prior_us, previous_us, flags,
				change(c.empty, p.empty), change(c.partial, p.partial), change(c.inserted, p.inserted),
				r.graphics.skipped_draws, demand, change(c.missing, p.missing),
				change(c.mixed, p.mixed), c.oversleep_peak, c.sound[uwp_continuity::peak_us], queue, n,
				signal, narrow(r.detail.longest_read), c.loading.gfx_queue, c.loading.spu_active,
				narrow(r.graphics.texture_us), d[3], d[4], w[9], d[1], w[8],
				change(c.sound[uwp_continuity::returned_sound], p.sound[uwp_continuity::returned_sound]),
				change(c.queue_full, p.queue_full), quiet,
				change(c.media_ticks, p.media_ticks), d[0], change(c.pcm_taken, p.pcm_taken), change(c.video_output, p.video_output),
				w[0], w[7], w[4], frames, c.events[5], c.events[2], d[2], change(c.audio_health[0], p.audio_health[0]),
				change(c.primary_sound, p.primary_sound), change(c.other_sound, p.other_sound),
				change(c.pcm_empty, p.pcm_empty), change(c.pcm_errors, p.pcm_errors)};
			if (count == 1) first = e;
			// Prefer confirmed host loss, then loss after sound, then
			// repeat evidence over generic silence on a loading screen.
			const wide rank = flags & (host_short | engine) ? 4 : flags & (audible_lost | output_idle | output_quiet | pcm_error) ? 3 : flags & (repeated | mix_wait) ? 2 : 1;
			const wide score = (rank << 32) | (std::max)({e.shortage_us, e.hold_us, e.peak_return_us, e.mix_wait_us, narrow(wide{e.injected} * 5333)});
			if (score > severity) { severity = score; worst = e; }
		}

		template<class Row>
		void automatic(Row& out) const
		{
			// A manual trial still carries the six original five-second bins.
			// Never replace a real port, graphics field or checkpoint width.
			out[220] = schema;
			std::copy(writer.begin(), writer.end(), out.begin() + 221);
			std::copy(device.begin(), device.end(), out.begin() + 231);
			out[237] = count;
			out[238] = slow;
			out[239] = first_source_ms;
			out[240] = first_submit_ms;
			out[241] = first_output_ms;
			out[242] = worst.at_ms;
			out[243] = worst.flags;
		}

		template<class Emit>
		void visit(Emit emit) const
		{
			if (!count) return;
			const auto n = (std::min)(count, capacity);
			const auto before = count - n;
			if (before) emit(first);
			if (before && worst.frame != first.frame && worst.frame < last[before % capacity].frame) emit(worst);
			for (word i = 0; i < n; ++i) emit(last[(before + i) % capacity]);
		}
	};
}
