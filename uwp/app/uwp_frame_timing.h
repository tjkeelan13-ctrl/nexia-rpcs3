#pragma once

#include "uwp_gameplay.h"
#include <algorithm>
#include <cstdint>
#include <string>

namespace uwp_timing
{
	// Count game frames arriving at the shell. UI redraws and repeated Presents
	// are excluded. A pause ends the current interval without losing the window.
	struct window
	{
		std::uint64_t time{}, longest{}, fence_us{}, copy_us{};
		std::uint32_t count{}, slow{}, severe{}, spu_jobs{}, pipelines{};
		std::uint64_t missing_us{}, source_us{}, idle_us{}, wait_us{};
		std::uint64_t sync_max{}, single_max{};
		std::uint64_t writer_hold_max{}, label_before_max{}, label_after_max{};
		std::uint32_t sync_misses{}, label_observed{};
		std::uint64_t empty{}, partial{}, mixed{}, rescued_sound{}, quiet_us{}, media{};
		double complete_percent() const
		{
			const auto blocks = mixed + empty;
			return blocks ? 100.0 * (mixed - std::min(partial, mixed)) / blocks : 0.0;
		}
		std::uint64_t ring_rejected{}, ring_holds{}, callback_lock_misses{}, engine_glitches{}, engine_queries{};
		std::uint64_t device_rejected{}, pcm_empty{}, pcm_errors{};
		std::uint32_t audio_stutters{}, audio_regular{};
		std::uint64_t max_fence{};
		std::uint32_t fence_late{}, direct{}, batches{};

		void add(std::uint64_t us, std::uint64_t fence = 0, std::uint64_t copy = 0)
		{
			time += us;
			max_fence = std::max(max_fence, fence);
			fence_late += us > 50'000 && fence >= (us + 1) / 2;
			// Keep the fence and copy measurements from the same frame.
			if (us > longest)
			{
				longest = us;
				fence_us = fence;
				copy_us = copy;
			}
			++count;
			if (us > 50'000) ++slow;
			if (us > 100'000) ++severe;
		}

		double fps() const { return time ? count * 1'000'000.0 / time : 0.0; }
	};

	struct meter
	{
		std::uint64_t previous{}, last_missing{}, last_queue_us{};
		std::uint32_t last_queue_samples{};
		std::uint32_t last_empty{}, last_partial{}, last_mixed{}, last_rescued{}, last_quiet{}, last_media{};
		std::uint32_t last_ring_rejected{}, last_ring_holds{}, last_lock_misses{}, last_glitches{}, last_queries{};
		std::uint32_t last_device_rejected{}, last_pcm_empty{}, last_pcm_errors{};
		uwp_gameplay::submission prior{};
		window first, current, recent, trial;
		uwp_continuity::port_gaps streams;
		bool testing{};

		void start_test()
		{
			trial = {};
			streams = {};
			testing = true;
			gap();
		}
		std::uint32_t last_spu{}, last_pipelines{};

		void gap() { previous = 0; }

		void frame(std::uint64_t now, std::uint32_t queued = 0, std::uint32_t made = 0,
			std::uint64_t fence = 0, std::uint64_t copy = 0,
			uwp_gameplay::submission source = {}, std::uint64_t missing = 0,
			const uwp_gameplay::counters* audio = nullptr)
		{
			const auto old = prior;
			prior = source;
			const auto missed = uwp_gameplay::delta(missing, last_missing);
			last_missing = missing;
			const auto last = previous;
			const auto added = queued < last_spu ? 0u : queued - last_spu;
			const auto created = made < last_pipelines ? 0u : made - last_pipelines;
			last_spu = queued;
			last_pipelines = made;
			previous = now;
			if (testing && trial.time < 30'000'000)
			{
				if (!last || now <= last) streams.resume(uwp_continuity::local_ports);
				else streams.collect(uwp_continuity::local_ports);
			}
			if (audio)
			{
				const auto returned = audio->sound[uwp_continuity::returned_sound];
				const auto quiet = audio->sound[uwp_continuity::device_quiet_us];
				const auto empty = uwp_gameplay::delta(audio->empty, last_empty);
				const auto partial = uwp_gameplay::delta(audio->partial, last_partial);
				if (testing && last && now > last && trial.time < 30'000'000)
				{
					trial.empty += empty;
					trial.partial += partial;
					trial.mixed += uwp_gameplay::delta(audio->mixed, last_mixed);
					if (empty || partial)
					{
						if (now - last > 50'000) ++trial.audio_stutters;
						else ++trial.audio_regular;
					}
					trial.ring_rejected += uwp_gameplay::delta(audio->ring_rejected, last_ring_rejected);
					trial.ring_holds += uwp_gameplay::delta(audio->ring_holds, last_ring_holds);
					trial.callback_lock_misses += uwp_gameplay::delta(audio->callback_lock_misses, last_lock_misses);
					trial.engine_glitches += uwp_gameplay::delta(audio->engine_glitches, last_glitches);
					trial.engine_queries += uwp_gameplay::delta(audio->engine_queries, last_queries);
					trial.device_rejected += uwp_gameplay::delta(audio->rejected, last_device_rejected);
					trial.pcm_empty += uwp_gameplay::delta(audio->pcm_empty, last_pcm_empty);
					trial.pcm_errors += uwp_gameplay::delta(audio->pcm_errors, last_pcm_errors);
					trial.rescued_sound += uwp_gameplay::delta(returned, last_rescued);
					trial.writer_hold_max = std::max<std::uint64_t>(trial.writer_hold_max, audio->sound[uwp_continuity::peak_us]);
					trial.quiet_us += uwp_gameplay::delta(quiet, last_quiet);
					trial.media += uwp_gameplay::delta(audio->media_ticks, last_media);
				}
				last_empty = audio->empty;
				last_partial = audio->partial;
				last_mixed = audio->mixed;
				last_rescued = returned;
				last_quiet = quiet;
				last_media = audio->media_ticks;
				last_queue_us = audio->queue_us;
				last_queue_samples = audio->queue_samples;
				last_ring_rejected = audio->ring_rejected;
				last_ring_holds = audio->ring_holds;
				last_lock_misses = audio->callback_lock_misses;
				last_glitches = audio->engine_glitches;
				last_queries = audio->engine_queries;
				last_device_rejected = audio->rejected;
				last_pcm_empty = audio->pcm_empty;
				last_pcm_errors = audio->pcm_errors;
			}
			if (!last || now <= last) return;
			if (testing && trial.time < 30'000'000)
			{
				trial.add(now - last, fence, copy);
				trial.direct += source.graphics.direct;
				trial.batches += source.graphics.batches;
				trial.missing_us += missed;
				const auto sync = uwp_gameplay::delta(source.detail.semaphore, old.detail.semaphore);
				trial.sync_max = std::max(trial.sync_max, sync);
				trial.single_max = std::max(trial.single_max, source.detail.waits.longest);
				trial.sync_misses += sync > uwp_pacing::sync_target;
				const auto& waits = source.detail.waits;
				trial.label_observed += waits.observed;
				trial.label_before_max = std::max(trial.label_before_max, waits.before_max);
				trial.label_after_max = std::max(trial.label_after_max, waits.after_max);
			}
			current.spu_jobs += added;
			current.pipelines += created;
			if (first.time < 30'000'000) first.add(now - last);
			current.missing_us += missed;
			if (now - last > current.longest)
			{
				current.source_us = old.time ? uwp_gameplay::delta(source.time, old.time) : 0;
				current.idle_us = source.idle >= old.idle ? source.idle - old.idle : source.idle;
				current.wait_us = uwp_gameplay::delta(source.wait, old.wait);
			}
			current.add(now - last, fence, copy);
			if (current.time >= 5'000'000)
			{
				recent = current;
				current = {};
			}
		}
	};

	std::string pause_summary();
	void start_test();
	std::string test_summary();
}
