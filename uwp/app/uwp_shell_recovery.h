#pragma once

#include "uwp_impact.h"
#include <atomic>
#include <cstdint>

namespace uwp_shell_recovery
{
	using word = std::uint32_t;
	using wide = std::uint64_t;

	// Report only the existing backend replacement. Nothing in the
	// display path may initiate a reset, submit work, or clear a VK error.
	enum class renderer { original, rebuilding, ready, repeated };
	struct replacement
	{
		std::atomic<renderer> state{renderer::original};
		void lost()
		{
			auto expected = renderer::original;
			if (!state.compare_exchange_strong(expected, renderer::rebuilding)) state = renderer::repeated;
		}
		void resumed()
		{
			auto expected = renderer::rebuilding;
			state.compare_exchange_strong(expected, renderer::ready);
		}
	};
	inline replacement backend;

	struct session
	{
		wide game{};
		word lifecycle{}, epoch{};
		renderer proven{};
	};
	struct sample
	{
		renderer stage{};
		word epoch{}, frames{}, vk_failure{};
		bool healthy{}, paused{}, device_lost{};

		constexpr bool viable() const
		{
			return healthy && stage != renderer::repeated && (vk_failure <= 1 || vk_failure == 4);
		}
		constexpr bool needs_backend() const
		{
			return device_lost || vk_failure == 4 || stage != renderer::original;
		}
		constexpr bool presentable(const session& game) const
		{
			return viable() && epoch == game.epoch && stage == game.proven && !paused &&
				(!needs_backend() || stage == renderer::ready);
		}
	};

	enum class decision { reject, observe, replace };
	struct probe
	{
		// The existing renderer replacement reloads the shader cache.
		// MK9's 9,911-entry boot alone took 14.7 seconds. A panel-only
		// failure has no such work and gets just the frame deadline.
		static constexpr wide reload_limit = 30000, frame_limit = 1500;
		session target{};
		word frames{};
		wide deadline{frame_limit};

		// The 720p path owns no device-bound intermediate texture.
		static constexpr bool allowed(word game, bool direct, bool removed_or_reset, bool attempted, bool running)
		{
			return uwp_impact::tracked(game) && direct && removed_or_reset && !attempted && running;
		}
		// The memory flag is cumulative. A removed device can subsequently
		// reject allocations. Only the first recorded non-pipeline VK loss
		// may enter the replacement probe with both flags latched. An
		// allocation fault first, a heap fault or a fatal is still terminal.
		static constexpr bool memory_ok(bool memory, bool lost, word vk_failure, wide first_site)
		{
			return !memory || (lost && vk_failure == 4 && (first_site & 0xffff0000u) == 0x07d40000u);
		}

		// More new CPU frames than all three swapchain images combined.
		// A late callback from an already submitted image is insufficient.
		constexpr decision check(sample now, wide elapsed)
		{
			if (!now.viable() || elapsed >= reload_limit || now.frames < frames) return decision::reject;
			if (now.needs_backend() && target.proven == renderer::original)
			{
				// A queue failure can precede the device-loss callback.
				// The RSX thread pauses, replaces the backend, reloads
				// shaders and resumes. Ignore all frames until it finishes.
				if (now.stage == renderer::original) return elapsed < deadline ? decision::observe : decision::reject;
				if (now.stage == renderer::rebuilding || now.paused) return decision::observe;
				target.proven = renderer::ready;
				target.epoch = now.epoch;
				frames = now.frames;
				deadline = elapsed + frame_limit;
			}
			if (!now.presentable(target) || elapsed >= deadline) return decision::reject;
			return now.frames - frames >= 4 ? decision::replace : decision::observe;
		}
	};

	// The presentation thread parks before publishing the request. Only
	// the UI thread can detach a panel. A timeout is terminal, even if a
	// late UI tick was already inside the driver. Never touch the old
	// pointers from the display thread after abandoning a handoff.
	enum class phase { idle, requested, building, ready, failed };
	struct handoff
	{
		std::atomic<phase> state{phase::idle};
		session target{};

		void request(session game)
		{
			target = game;
			state.store(phase::requested, std::memory_order_release);
		}
		bool claim()
		{
			phase expected = phase::requested;
			return state.compare_exchange_strong(expected, phase::building, std::memory_order_acq_rel);
		}
		void complete(bool success)
		{
			phase expected = phase::building;
			state.compare_exchange_strong(expected, success ? phase::ready : phase::failed, std::memory_order_release);
		}
		phase poll(bool abort)
		{
			auto value = state.load(std::memory_order_acquire);
			while (abort && (value == phase::requested || value == phase::building))
			{
				if (state.compare_exchange_weak(value, phase::failed, std::memory_order_acq_rel)) return phase::failed;
			}
			return value;
		}
	};
}
