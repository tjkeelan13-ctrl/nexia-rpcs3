#pragma once

#include "uwp_guest_progress.h"

namespace uwp_loading_probe
{
	using word = std::uint32_t;
	using instant = std::uint64_t;
	using sample = std::array<word, 3>;

	// One observation per second for five minutes. Pack the three counts
	// together so a concurrent frame cannot split an observation in two.
	inline std::atomic<word> pending{};
	inline std::atomic<instant> started{};

	inline void begin(instant now)
	{
		pending.store(0, std::memory_order_relaxed);
		started.store(now, std::memory_order_release);
	}

	inline bool due(instant now, instant& next)
	{
		const auto start = started.load(std::memory_order_acquire);
		if (now < next || now < start || now - start >= 300'000) return false;
		next = now + 1'000;
		return true;
	}

	inline void observe(uwp_guest_progress::sample& blocked, std::string_view function)
	{
		// Offline trophy and other NP calls aren't evidence of networking.
		if (function.starts_with('_')) function.remove_prefix(1);
		if (!function.starts_with("sceNp")) ++uwp_guest_progress::group(blocked, function);
	}

	inline void publish(const uwp_guest_progress::sample& blocked)
	{
		pending.fetch_add(1u | (blocked.ppu_file ? 1u << 10 : 0u) |
			(blocked.ppu_net ? 1u << 20 : 0u), std::memory_order_relaxed);
	}

	// Samples, samples with a file/save wait, samples with a network wait.
	// More than one condition can occur in a sample. No names or IDs leave.
	inline sample take()
	{
		if (!pending.load(std::memory_order_relaxed)) return {};
		const auto n = pending.exchange(0, std::memory_order_relaxed);
		return {n & 1023u, (n >> 10) & 1023u, (n >> 20) & 1023u};
	}
}
