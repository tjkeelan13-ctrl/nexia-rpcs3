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
		std::atomic<word> discovery{}, first_result{}, last_result{};

		void reset()
		{
			discovery = first_result = last_result = 0;
			state = renderer::original;
		}

		// Only an empty list after the first, non-pipeline device loss.
		// Never follow a host allocation failure or create a second device.
		static constexpr bool eligible(word title, renderer stage, word frames, word vk_failure,
			wide site, bool running)
		{
			return uwp_impact::tracked(title) && stage == renderer::rebuilding && frames &&
				vk_failure == 4 && (site & 0xffff0000u) == 0x07d40000u && running;
		}

		template<class Active, class Wait, class Refresh>
		void rediscover(int result, Active active, Wait wait, Refresh refresh)
		{
			if (!active()) return;
			first_result = static_cast<word>(result);
			discovery = 1;
			if (result != 0 && result != -3 && result != 5) return;
			for (word i = 0; i < 50; ++i)
			{
				wait();
				if (!active()) return;
			}
			discovery = 2;
			discovery = refresh() ? 3u : 4u;
		}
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
		// .33 needed 90 seconds for MK9 shader linking. Renew the
		// 30-second stall watchdog only for forward progress during
		// renderer replacement. A shell-only failure never gets extra time.
		static constexpr wide reload_limit = 30000, hard_limit = 150000, frame_limit = 1500;
		session target{};
		word frames{};
		wide deadline{frame_limit};
		wide stall_limit{reload_limit};
		word last_links{};
		bool sampled{};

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
		constexpr decision check(sample now, wide elapsed, word links = 0)
		{
			if (!now.viable() || elapsed >= stall_limit || elapsed >= hard_limit || now.frames < frames)
				return decision::reject;
			if (now.stage == renderer::rebuilding && target.proven == renderer::original)
			{
				// The launch counter resets at cache load. Its old boot
				// value and the reset itself do not count as progress.
				if (sampled && links > last_links) stall_limit = elapsed + reload_limit;
				sampled = true;
				last_links = links;
			}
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
