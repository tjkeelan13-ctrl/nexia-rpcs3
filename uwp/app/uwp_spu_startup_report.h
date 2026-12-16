#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace uwp_spu
{
	// Numeric measurements only. A successful build includes cache hits. An
	// object added in memory is durable only if written is also set.
	struct startup_report
	{
		std::uint32_t mode{}; // 0 unavailable, 1 Gameplay, 2 Quick, 3 Standard
		std::uint32_t elapsed_ms{}, saved{}, built{}, peak{};
		std::uint32_t hits{}, misses{}, added{}, skipped{}, invalid{};
		std::uint32_t read_ms{}, order_ms{}, interpreter_ms{}, pack_ms{};
		std::uint32_t compile_ms{}, dispatch_ms{}, save_ms{}, workers{}, written{};
		// pack_ms can overlap interpreter_ms. Only this wait adds to startup.
		std::uint32_t pack_wait_ms{};
	};

	// Pending counts registered work up to admission by the memory gate.
	// Active counts the optimizing tier only. Deferrals count scheduler
	// decisions within this game, not the number of distinct queued jobs.
	inline std::atomic<std::uint32_t> live_pending{}, live_active{}, live_deferred{}, live_stall_deferred{};

	namespace startup_detail
	{
		inline std::mutex mutex;
		inline startup_report last;
		inline std::atomic<std::uint32_t> generation{};
	}

	inline std::uint32_t startup_generation()
	{
		return startup_detail::generation.load(std::memory_order_relaxed);
	}

	inline startup_report read_startup_report()
	{
		std::lock_guard lock(startup_detail::mutex);
		return startup_detail::last;
	}

	inline void publish_startup_report(std::uint32_t session, const startup_report& value)
	{
		std::lock_guard lock(startup_detail::mutex);
		if (startup_generation() == session) startup_detail::last = value;
	}

	inline void reset_startup_report()
	{
		std::lock_guard lock(startup_detail::mutex);
		startup_detail::generation.fetch_add(1, std::memory_order_relaxed);
		startup_detail::last = {};
		live_pending.store(0, std::memory_order_relaxed);
		live_active.store(0, std::memory_order_relaxed);
		live_deferred.store(0, std::memory_order_relaxed);
		live_stall_deferred.store(0, std::memory_order_relaxed);
	}
}
