#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

namespace uwp_timing
{
	// Count game frames arriving at the shell. UI redraws and repeated Presents
	// are excluded. A pause ends the current interval without losing the window.
	struct window
	{
		std::uint64_t time{}, longest{};
		std::uint32_t count{}, slow{}, spu_jobs{}, pipelines{};

		void add(std::uint64_t us)
		{
			time += us;
			longest = std::max(longest, us);
			++count;
			if (us > 50'000) ++slow;
		}

		double fps() const { return time ? count * 1'000'000.0 / time : 0.0; }
	};

	struct meter
	{
		std::uint64_t previous{};
		window first, current, recent;
		std::uint32_t last_spu{}, last_pipelines{};

		void gap() { previous = 0; }

		void frame(std::uint64_t now, std::uint32_t queued = 0, std::uint32_t made = 0)
		{
			const auto last = previous;
			const auto added = queued < last_spu ? 0u : queued - last_spu;
			const auto created = made < last_pipelines ? 0u : made - last_pipelines;
			last_spu = queued;
			last_pipelines = made;
			previous = now;
			if (!last || now <= last) return;
			current.spu_jobs += added;
			current.pipelines += created;
			if (first.time < 30'000'000) first.add(now - last);
			current.add(now - last);
			if (current.time >= 5'000'000)
			{
				recent = current;
				current = {};
			}
		}
	};

	std::string pause_summary();
}
