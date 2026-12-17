#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace uwp_xmb
{
	// Keep Home-only code separate from the normal v9 codegen namespace. An existing
	// optimized object is still useful, even halfway through a first launch.
	inline constexpr std::string_view prefix = "xmb1-";
	inline std::atomic<bool> standard{false}, background{false}, disabled{false};

	inline bool quick_mode(bool vsh, bool home_module, bool debug, bool use_standard)
	{
		return vsh && home_module && !debug && !use_standard;
	}

	template <typename Loader>
	auto load_object(std::string& name, bool quick, Loader load)
	{
		if (!quick)
			return load(name);

		const std::string variant = std::string(prefix) + name;
		if (auto hit = load(variant))
		{
			name = variant;
			return hit;
		}
		auto old = load(name);
		if (!old)
			name = variant;
		return old;
	}

	inline bool background_enabled(bool requested, bool disabled, bool precompile)
	{
		return requested && !disabled && !precompile;
	}

	// Only one firmware file is open for analysis at a time. Parallelize its
	// separate chunks, keeping a JIT slot for on-demand work when possible.
	inline constexpr std::uint32_t workers(std::uint32_t jobs, std::uint32_t limit, bool optional)
	{
		limit = std::max(limit, 1u);
		if (optional)
			limit = limit >= 3 ? 2u : 1u;
		return std::min(jobs, limit);
	}

	// Schedule the expensive work first within each resolver priority group.
	// Only the queue of pointers changes: original object and link order stay intact.
	template <typename Jobs, typename Resolver, typename Cost>
	void order_ppu_jobs(Jobs& jobs, Resolver resolver, Cost cost)
	{
		std::stable_sort(jobs.begin(), jobs.end(), [&](const auto& a, const auto& b)
		{
			const bool ar = resolver(a), br = resolver(b);
			return ar != br ? ar : cost(a) > cost(b);
		});
	}

	inline std::atomic<std::uint32_t> peak_workers{};
	inline void record_workers(std::uint32_t count)
	{
		auto old = peak_workers.load();
		while (old < count && !peak_workers.compare_exchange_weak(old, count)) {}
	}

	// A shared, non-replenishing allowance per foreground launch, including concurrent
	// workers. The normal disk loader takes over when memory is tight.
	struct readback_budget
	{
		static constexpr std::uint64_t cap = 32ull << 20;
		std::atomic<std::uint64_t> used{0};

		bool reserve(std::uint64_t size, std::uint64_t usage, std::uint64_t limit, std::uint64_t headroom)
		{
			if (!size || size > cap || !usage || usage >= limit || limit - usage <= headroom || limit - usage - headroom <= cap)
				return false;
			auto value = used.load();
			while (value <= cap - size)
			{
				if (used.compare_exchange_weak(value, value + size))
					return true;
			}
			return false;
		}
	};

	inline readback_budget budget;

	// Only the caller walking the game's boot module list can opt a link job in.
	// Workers get the decision on the job, never via their own thread-local state.
	inline thread_local bool game_startup = false;
	enum class stage { idle, analyzing, reading, compiling, linking };
	inline std::atomic<stage> phase{stage::idle};
	inline std::atomic<std::uint32_t> hits{}, misses{}, seconds{};
	inline std::atomic<bool> measured{};

	// Only the foreground PPU startup owns this display. Later plugin and
	// background work must not overwrite the last completed measurement.
	struct startup
	{
		const bool active;
		const bool previous_game = game_startup;
		explicit startup(bool home, bool game = false) : active(home)
		{
			game_startup = game && !home;
			if (active || game_startup)
				budget.used = 0;
			if (active)
			{
				measured = false;
				hits = misses = 0;
				peak_workers = 0;
				phase = stage::analyzing;
			}
		}
		~startup()
		{
			game_startup = previous_game;
			if (active)
				phase = stage::idle;
		}
		void finish(std::uint32_t elapsed) const
		{
			if (active)
			{
				seconds = elapsed;
				measured = true;
			}
		}
	};

	inline const char* title(stage current)
	{
		switch (current)
		{
		case stage::analyzing: return "Checking PS3 Home";
		case stage::reading: return "Loading saved PS3 Home code";
		case stage::compiling: return "Compiling PS3 Home code";
		case stage::linking: return "Linking PS3 Home code";
		default: return "Preparing PS3 code on this Xbox";
		}
	}
}
