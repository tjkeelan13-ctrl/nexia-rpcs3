#pragma once

#include "uwp_guest_progress.h"
#include <iterator>

namespace uwp_loading_probe
{
	using word = std::uint32_t;
	using instant = std::uint64_t;
	using sample = std::array<word, 3>;
	using detail = std::array<word, 16>;

	// Keep the first five minutes at 1 Hz, then continue at most once
	// every two seconds so later animated level loads remain observable.
	inline std::atomic<word> pending{};
	inline std::atomic<instant> extra{};
	static_assert(std::atomic<instant>::is_always_lock_free);
	inline std::atomic<instant> started{};

	inline void begin(instant now)
	{
		pending.store(0, std::memory_order_relaxed);
		extra.store(0, std::memory_order_relaxed);
		started.store(now, std::memory_order_release);
	}

	inline bool due(instant now, instant& next)
	{
		const auto start = started.load(std::memory_order_acquire);
		if (now < next || now < start) return false;
		next = now + (now - start < 300'000 ? 1'000 : 2'000);
		return true;
	}

	inline bool np_call(std::string_view function)
	{
		// Offline trophy and other NP calls aren't evidence of networking.
		if (function.starts_with('_')) function.remove_prefix(1);
		return function.starts_with("sceNp");
	}

	inline void observe(uwp_guest_progress::sample& blocked, std::string_view function)
	{
		if (!np_call(function)) ++uwp_guest_progress::group(blocked, function);
	}

	// One producer and one frame reader. Each set is drained independently.
	// Detail holds 4 bits per count. Each successful observation increments
	// a subset once, so capping its denominator also bounds every subset.
	// Only the separate try-lock miss count can advance without a sample.
	inline void add(instant bits, unsigned shift)
	{
		constexpr auto order = std::memory_order_relaxed;
		auto n = extra.load(order);
		while (((n >> shift) & 15u) < 15u && !extra.compare_exchange_weak(n, n + bits, order)) {}
	}

	inline void busy()
	{
		add(instant{1} << 36, 36);
	}

	inline void publish(const uwp_guest_progress::sample& blocked)
	{
		constexpr auto order = std::memory_order_relaxed;
		const auto bits = 1u | (blocked.ppu_file ? 1u << 10 : 0u) | (blocked.ppu_net ? 1u << 20 : 0u);
		auto n = pending.load(order);
		while ((n & 1023u) < 1023u && !pending.compare_exchange_weak(n, n + bits, order)) {}

		const bool flags[] = {true, !!blocked.ppu_sync, !!blocked.ppu_event, !!blocked.ppu_timer,
			!!blocked.ppu_media, !!blocked.ppu_gpu, !!blocked.ppu_other, blocked.ppu_wait && !blocked.ppu_ready,
			blocked.spu_wait && !blocked.spu_ready, false, !!blocked.ppu_file, !!blocked.ppu_net,
			!!blocked.ppu_ready, !!blocked.spu_ready, !!(blocked.motion & uwp_guest_progress::ppu_changed),
			!!(blocked.motion & uwp_guest_progress::spu_changed)};
		instant mask = 0;
		static_assert(std::size(flags) == detail{}.size());
		for (unsigned i = 0; i < std::size(flags); ++i) mask |= instant{flags[i]} << (4 * i);
		add(mask, 0);
	}

	inline detail take_detail()
	{
		constexpr auto order = std::memory_order_relaxed;
		if (!extra.load(order)) return {};
		const auto n = extra.exchange(0, order);
		detail out{};
		for (unsigned i = 0; i < out.size(); ++i) out[i] = (n >> (4 * i)) & 15u;
		return out;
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
