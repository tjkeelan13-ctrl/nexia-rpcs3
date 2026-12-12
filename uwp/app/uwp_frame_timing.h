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
		std::uint32_t count{}, slow{};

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

		void gap() { previous = 0; }

		void frame(std::uint64_t now)
		{
			const auto last = previous;
			previous = now;
			if (!last || now <= last) return;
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
