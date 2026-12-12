#pragma once

#include <atomic>
#include <cstdint>

namespace uwp_work
{
	// A worker can be busy with a private batch even when its public queue is empty.
	template <typename Load>
	std::uint32_t least_loaded(std::uint32_t start, std::uint32_t count, Load load)
	{
		if (!count) return 0;
		std::uint32_t best = start % count;
		auto min_work = load(best);
		for (std::uint32_t i = 1; i < count && min_work; ++i)
		{
			const auto candidate = (start + i) % count;
			const auto work = load(candidate);
			if (work < min_work)
			{
				best = candidate;
				min_work = work;
			}
		}
		return best;
	}

	inline std::atomic<std::uint32_t> pipeline_builds{}, busy{};

	// The reservation covers waiting in the mailbox, the worker's private
	// batch, compilation and its callback. Inline work is never queued.
	struct pipeline_load
	{
		std::atomic<std::uint32_t> count{};
		void reserve() { ++count; }
		struct running
		{
			pipeline_load& owner;
			explicit running(pipeline_load& load) : owner(load) { ++busy; }
			~running() { --owner.count; --busy; }
			running(const running&) = delete;
			running& operator=(const running&) = delete;
		};
	};

	// Avoid asking the driver to serialize the entire cache during a burst.
	// Bound the delay for games that keep generating pipelines indefinitely.
	inline constexpr bool save_due(bool changed, bool quiet, bool compiling, std::uint64_t since_save_us)
	{
		return changed && ((!compiling && (quiet || since_save_us >= 60'000'000)) || since_save_us >= 120'000'000);
	}
}
