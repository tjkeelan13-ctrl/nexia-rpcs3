#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace uwp_spu
{
	// A terminal result is required, including during shutdown. Calling a
	// named worker too early enters its infinite notification wait. Sample
	// its published state on the coordinator, never on a compilation lane.
	template<class State, class Wait>
	bool wait_terminal(State state, Wait pause)
	{
		using status = decltype(state());
		for (;;)
		{
			const status current = state();
			if (current == status::finished) return true;
			if (current == status::errored) return false;
			pause();
		}
	}

	enum class boot_step : unsigned { idle, workers, dispatch, packing, writing, publishing };
	inline std::atomic<std::uint64_t> boot_position{};
	inline void checkpoint(boot_step step, unsigned done = 0, unsigned total = 0)
	{
		constexpr unsigned limit = 0x0fffffffu;
		boot_position.store(static_cast<unsigned>(step) |
			(std::uint64_t{std::min(done, limit)} << 8) |
			(std::uint64_t{std::min(total, limit)} << 36), std::memory_order_relaxed);
	}

	inline const char* final_step(std::uint64_t position)
	{
		switch (static_cast<boot_step>(position & 255))
		{
		case boot_step::workers: return "Finishing SPU workers";
		case boot_step::dispatch: return "Linking SPU functions";
		case boot_step::packing: return "Packing SPU cache";
		case boot_step::writing: return "Writing SPU cache";
		case boot_step::publishing: return "Starting game";
		default: return nullptr;
		}
	}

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
		// Additional gameplay diagnostics. The original boot upload stays
		// byte-compatible. Each half saturates independently.
		std::uint32_t miss_profile{}, overflow{}, backend_ms{};
		std::uint32_t ir_cost{}, object_cost{};

		void record_replay(const std::array<std::uint64_t, 4>& us)
		{
			// Four ms per count, packed only after summing across workers.
			const auto units = [](std::uint64_t n)
			{
				return static_cast<std::uint32_t>(std::min<std::uint64_t>(n / 4000, 65535));
			};
			ir_cost = units(us[0]) | (units(us[1]) << 16);
			object_cost = units(us[2]) | (units(us[3]) << 16);
		}

		void record_backend(std::uint32_t timers, std::uint32_t small, std::uint32_t bytes,
			std::uint32_t oversize, std::uint64_t total_us)
		{
			const auto pair = [](std::uint32_t low, std::uint32_t high)
			{
				return std::min(low, 65535u) | (std::min(high, 65535u) << 16);
			};
			miss_profile = pair(timers, small);
			overflow = pair(bytes, oversize);
			backend_ms = static_cast<std::uint32_t>(std::min<std::uint64_t>(total_us / 1000, 0xffffffffu));
		}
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
		checkpoint(boot_step::idle);
		live_pending.store(0, std::memory_order_relaxed);
		live_active.store(0, std::memory_order_relaxed);
		live_deferred.store(0, std::memory_order_relaxed);
		live_stall_deferred.store(0, std::memory_order_relaxed);
	}
}
