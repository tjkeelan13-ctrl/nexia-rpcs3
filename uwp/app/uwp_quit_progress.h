#pragma once

#include "uwp_teardown.h"
#include <algorithm>
#include <array>
#include <cstddef>

namespace uwp_quit_progress
{
	using word = std::uint32_t;
	using stamp = std::uint64_t;
	// Single shutdown writer. Workers only publish their own current
	// activity. Snapshots are independent of the renderer's lifetime.
	enum stage : word
	{
		none, device_idle, scheduler, workers, queues, saver, final_snapshot, destroy_cache,
		scene_order, shader_writer, shaders, frame_objects, descriptors, readback, globals, device, complete,
		query_objects, primary_pool, primary_fences, secondary_pool, secondary_fences, shader_pack, heaps,
		compiler_finalize, interpreter
	};
	enum job : word { starting, parked, selecting, compiling, callback, returned };
	inline constexpr unsigned slots = 16;
	inline std::array<std::atomic<word>, slots> jobs{};
	inline std::atomic<stamp> current{}, longest{};
	inline std::atomic<word> primary_usage{};
	inline constexpr auto relaxed = std::memory_order_relaxed;

	// Each value carries the stage, one-based worker number if applicable,
	// and either its start time or its duration in ms.
	inline void mark(stage step, word worker = 0, stamp now = uwp_teardown::detail::now() / 1000) noexcept
	{
		const auto prior = current.exchange((now << 16) | ((worker & 255u) << 8) | step, relaxed);
		const auto then = prior >> 16;
		if (!(prior & 255) || (prior & 255) == complete || now < then) return;
		const auto elapsed = now - then;
		if (elapsed > (longest.load(relaxed) >> 16))
			longest.store((elapsed << 16) | (prior & 65535), relaxed);
	}

	inline void clear() noexcept
	{
		uwp_teardown::clear();
		current.store(0, relaxed);
		longest.store(0, relaxed);
		primary_usage.store(0, relaxed);
		for (auto& j : jobs) j.store(0, relaxed);
	}

	// A pool release has no compiler worker. Keep the low status byte
	// unchanged and preserve counts even when a later stage was slower.
	template <typename Usage>
	void record_primary_usage(const Usage& usage) noexcept
	{
		const auto bound = [](std::size_t n, word limit)
		{
			return static_cast<word>((std::min)(n, static_cast<std::size_t>(limit)));
		};
		primary_usage.store((bound(usage.touched, 1023) << 8) |
			(bound(usage.peak_depth, 1023) << 18) | (bound(usage.saturated, 15) << 28), relaxed);
	}

	// Only for a dedicated pool after device idle and the last CPU user.
	// Destroying the pool frees its buffers. Their fences still belong to
	// the individual wrappers, so finalize those before device destruction.
	template <typename Pool, typename Chain>
	void release_idle_chain(Pool& pool, Chain& chain, stage pool_step, stage fence_step)
	{
		mark(pool_step);
		pool.destroy();
		mark(fence_step);
		chain.destroy();
	}

	struct worker
	{
		word index = slots;
		void set(job j) const noexcept { if (index < slots) jobs[index].store(j, relaxed); }
		~worker() { set(returned); }
	};

	struct progress
	{
		word position{}, since_ms{}, peak_position{}, peak_ms{};
	};

	inline progress read(stamp now = uwp_teardown::detail::now() / 1000) noexcept
	{
		const auto cur = current.load(relaxed), peak = longest.load(relaxed);
		const auto phase = static_cast<word>(cur & 255u);
		const unsigned lane = (cur >> 8) & 255u;
		const auto in = lane && lane <= slots ? jobs[lane - 1].load(relaxed) : 0u;
		const auto age = phase && phase != complete && now > (cur >> 16) ? now - (cur >> 16) : 0;
		const auto position = phase == primary_pool || phase == complete
			? phase | primary_usage.load(relaxed) : static_cast<word>(cur & 65535) | (in << 16);
		return {position,
			static_cast<word>((std::min)(age, stamp{UINT32_MAX})), static_cast<word>(peak & 65535),
			static_cast<word>((std::min)(peak >> 16, stamp{UINT32_MAX}))};
	}

	// During object destruction the guest renderer has already stopped.
	// Keep a live draw, the eight checkpoints and the game code intact.
	// With no live draw, the final incident row has room for quit detail.
	inline constexpr word incident_tag = 0x515401;
	template<class Sites>
	void annotate(Sites& sites, const uwp_teardown::sample& s, progress q)
	{
		if (!s.phase || sites[26] || sites[20] || sites[23]) return;
		sites[23] = incident_tag;
		sites[24] = s.phase | (s.family << 8) | (s.peak_phase << 16) | (s.peak_family << 24);
		sites[25] = s.type;
		sites[26] = s.ordinal;
		sites[27] = s.total;
		sites[28] = s.age_ms;
		sites[29] = s.elapsed_ms;
		sites[30] = s.peak_type;
		sites[31] = s.peak_ms;
		sites[33] = q.position & 255u;
		sites[34] = 0; // no descriptor sets in this extension
		sites[35] = q.position;
		sites[36] = q.since_ms;
		sites[37] = q.peak_ms;
	}
}
