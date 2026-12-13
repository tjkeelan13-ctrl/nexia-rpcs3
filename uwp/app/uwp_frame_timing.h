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
		std::uint32_t sync_misses{};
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
		std::uint64_t previous{}, last_missing{};
		uwp_gameplay::submission prior{};
		window first, current, recent, trial;
		bool testing{};

		void start_test()
		{
			trial = {};
			testing = true;
			gap();
		}
		std::uint32_t last_spu{}, last_pipelines{};

		void gap() { previous = 0; }

		void frame(std::uint64_t now, std::uint32_t queued = 0, std::uint32_t made = 0,
			std::uint64_t fence = 0, std::uint64_t copy = 0,
			uwp_gameplay::submission source = {}, std::uint64_t missing = 0)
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
