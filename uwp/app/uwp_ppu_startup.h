#pragma once

#include <cstdint>
#include <mutex>

namespace uwp_ppu
{
	// Keep the existing estimate for straight-line functions. Extra basic blocks
	// also require IR construction and control-flow analysis, even for short code.
	constexpr std::uint64_t cost(std::uint32_t bytes, std::uint64_t blocks)
	{
		return bytes ? std::uint64_t{bytes} + 64 + (blocks > 1 ? (blocks - 1) * 16 : 0) : 0;
	}

	// A PPU fragment can contain over a thousand functions. EarlyCSE runs once
	// per function, so analysis results for completed batches need not stay live.
	constexpr bool release_batch(std::uint32_t functions)
	{
		return functions && functions % 64 == 0;
	}

	struct timing
	{
		std::uint64_t total{}, read{}, compile{}, link{}, hits{}, misses{}, direct{}, waited{};

		template <typename Log>
		void print(Log& log) const
		{
			if (total)
				log.notice("UWP game PPU startup: %u ms, cache reads %u ms, compile %u ms, link %u ms, hits %u, misses %u, direct links %u, memory waits %u worker-ms",
					total / 1000, read / 1000, compile / 1000, link / 1000, hits, misses, direct, waited / 1000);
		}
	};

	// Only the thread walking the startup list accumulates times. Preserve a
	// completed copy for the end of a long game log, without retaining any paths.
	inline thread_local timing current;
	inline timing completed;
	inline std::mutex summary_mutex;

	inline void begin()
	{
		current = {};
		std::lock_guard lock(summary_mutex);
		completed = {};
	}

	template <typename Log>
	void finish(Log& log, std::uint64_t elapsed)
	{
		current.total = elapsed;
		{
			std::lock_guard lock(summary_mutex);
			completed = current;
		}
		current.print(log);
	}

	template <typename Log>
	void report(Log& log)
	{
		timing snapshot;
		{
			std::lock_guard lock(summary_mutex);
			snapshot = completed;
			completed = {};
		}
		snapshot.print(log);
	}
}
