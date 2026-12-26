#pragma once

#include "swapchain_core.h"
#include "Emu/Cell/timers.hpp"
#include "util/logs.hpp"

#include "uwp/app/uwp_present.h"
#include "uwp/app/uwp_diagnostics.h"
#include "uwp/app/uwp_gpu_submit.h"
#include "uwp/app/uwp_rsx_transfer.h"
#include <optional>

LOG_CHANNEL(uwp_present_log, "UWPPRESENT");

// UWP has no Vulkan window-system integration (Dozen only presents to HWNDs). Frames are
// copied to host memory like the other native swapchains and handed to the app shell,
// which shows them in its own CoreWindow swapchain.
extern void uwp_get_display_size(u32& width, u32& height);
extern void uwp_present_frame(const void* bgra_pixels, u32 width, u32 height, u64 fence_us, uwp_gameplay::submission source);

namespace vk
{
	void acquire_global_submit_lock();
	void release_global_submit_lock();
	void uwp_reject_submission(VkResult result);
	extern atomic_t<u64> g_uwp_present_wait_us, g_uwp_present_copy_us; // VKCommandStream.cpp
	// Off: the RSX thread copies each frame to the shell itself, as before (LocalState/sync_present_copy).
	extern bool g_uwp_async_present_copy; // VKCommandStream.cpp

	class swapchain_UWP : public native_swapchain_base
	{
		// Each host buffer belongs to its submitted image. Only the RSX thread
		// updates availability, and only after the copier has finished reading.
		std::vector<VkFence> m_fences;
		std::optional<uwp_present::worker<VkResult>> m_copier;
		s32 m_pending = -1;
		uwp_gameplay::submission m_pending_source{};
		atomic_t<u64> m_copier_us = 0;

		// Frame pacing stats, logged every c_stats_frames presents.
		static constexpr u32 c_stats_frames = 300;
		u64 m_last_present_us = 0;
		u64 m_interval_sum_us = 0, m_interval_max_us = 0, m_wait_sum_us = 0, m_copier_sum_us = 0;
		u32 m_stats_count = 0;

		VkResult copy_frame(uwp_present::frame job)
		{
			const u64 start = get_system_time();
			unsigned waits = 0;
			const VkResult status = uwp_present::readback([&]
			{
				return uwp_present::wait_for_readback([&]
				{
					++waits;
					uwp_rsx::activity waiting(uwp_rsx::readback_waits);
					// Preserve the failing fence operation before the handoff
					// reports it through the shared rejection handler. Ordinary
					// wait slices and not-ready polls are not driver failures.
					uwp_diagnostics::at(uwp_diagnostics::lane::transfer, uwp_diagnostics::unit::swapchain, 59, __LINE__ + 1);
					const auto waited = vkWaitForFences(dev, 1, &m_fences[job.image], VK_TRUE, 1'000'000'000ull);
					if (waited < 0) uwp_diagnostics::renderer_failure(static_cast<int>(waited), __LINE__ - 1, false);
					return uwp_vk::recheck_timeout(waited, VK_NOT_READY, VK_TIMEOUT, [&]
					{
						const auto polled = vkGetFenceStatus(dev, m_fences[job.image]);
						if (polled < 0) uwp_diagnostics::renderer_failure(static_cast<int>(polled), __LINE__ - 1, false);
						return polled;
					});
				}, VK_TIMEOUT);
			}, [&]
			{
				const u64 ready = get_system_time();
				if (ready - start > 30'000)
					uwp_graphics::slow_readback.store(true, std::memory_order_relaxed);
				auto& buffer = swapchain_images[job.image].second;
				uwp_diagnostics::at(uwp_diagnostics::lane::transfer, uwp_diagnostics::unit::swapchain, 60, __LINE__ + 1);
				uwp_present_frame(buffer->get_pixels(), job.width, job.height, ready - start, job.source);
				uwp_diagnostics::at(uwp_diagnostics::lane::transfer, uwp_diagnostics::unit::swapchain, 61, __LINE__ + 1);
				buffer->free_pixels();
				const u64 end = get_system_time();
				g_uwp_present_wait_us += ready - start;
				g_uwp_present_copy_us += end - ready;
				m_copier_us += end - ready;
			});
			if (status != VK_SUCCESS)
			{
				// A failed readback can outlive the final call to present.
				// Publish the fault here but leave recovery on the RSX thread.
				uwp_diagnostics::present_error(static_cast<int>(status));
				u32 bits = uwp_diagnostics::graphics;
				if (status == VK_ERROR_DEVICE_LOST) bits |= uwp_diagnostics::device_lost;
				if (status == VK_ERROR_OUT_OF_HOST_MEMORY || status == VK_ERROR_OUT_OF_DEVICE_MEMORY)
					bits |= uwp_diagnostics::memory_error;
				uwp_diagnostics::flags.fetch_or(bits);
				uwp_present_log.error("Readback fence failed for image %u (%d) after %u wait(s)", job.image, static_cast<s32>(status), waits);
			}
			else if (waits > 1)
				uwp_present_log.notice("Readback fence recovered for image %u after %u wait(s)", job.image, waits);
			return status;
		}

		VkResult hand_over(u32 image)
		{
			const u64 start = get_system_time();
			if (m_copier)
			{
				const auto result = m_copier->submit({image, m_width, m_height, uwp_gameplay::current_submit},
					uwp_pacing::active.load(std::memory_order_relaxed),
					[this](u32 finished) { swapchain_images[finished].first = false; },
					[] { return get_system_time(); });
				if (result != VK_SUCCESS)
					return result == VK_TIMEOUT ? VK_ERROR_OUT_OF_DATE_KHR : result;
			}
			else
			{
				// Keep the legacy one-frame delay for sync_present_copy.
				if (m_pending >= 0)
				{
					const auto previous = static_cast<u32>(m_pending);
					const auto result = copy_frame({previous, m_width, m_height, m_pending_source});
					if (result != VK_SUCCESS)
						return result == VK_TIMEOUT ? VK_ERROR_OUT_OF_DATE_KHR : result;
					swapchain_images[previous].first = false;
				}
				m_pending = static_cast<s32>(image);
				m_pending_source = uwp_gameplay::current_submit;
			}
			m_wait_sum_us += get_system_time() - start;
			return VK_SUCCESS;
		}

		void release_fences()
		{
			// Both resize and shutdown wait for device idle before destroy.
			// Join before touching the fence list, buffers or device.
			uwp_diagnostics::at(uwp_diagnostics::lane::transfer, uwp_diagnostics::unit::swapchain, 65, __LINE__ + 1);
			m_copier.reset();
			m_pending = -1;
			for (VkFence f : m_fences)
				if (f != VK_NULL_HANDLE) vkDestroyFence(dev, f, nullptr);
			m_fences.clear();
		}

	public:
		using native_swapchain_base::native_swapchain_base;

		~swapchain_UWP() override
		{
			m_copier.reset();
		}

		bool init() override
		{
			if (!swapchain_images.empty())
				destroy(false);

			uwp_get_display_size(m_width, m_height);
			uwp_graphics::slow_readback = false;
			init_swapchain_images(dev, 3);

			m_fences.resize(swapchain_images.size());
			for (VkFence& f : m_fences)
			{
				const VkFenceCreateInfo info{ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
				if (vkCreateFence(dev, &info, nullptr, &f) != VK_SUCCESS)
				{
					f = VK_NULL_HANDLE;
					destroy(false);
					return false;
				}
			}
			if (g_uwp_async_present_copy)
				m_copier.emplace([this](uwp_present::frame job) { return copy_frame(job); });
			return true;
		}

		void create(display_handle_t& handle) override
		{
			window_handle = handle;
		}

		void destroy(bool full = true) override
		{
			release_fences();
			swapchain_images.clear();

			if (full)
				dev.destroy();
		}

		VkResult present(VkSemaphore /*semaphore*/, u32 image) override
		{
			// Fence behind this frame's work (queue order: signals once the copy is done).
			if (const auto result = vkResetFences(dev, 1, &m_fences[image]); result != VK_SUCCESS)
			{
				uwp_diagnostics::renderer_failure(static_cast<int>(result), __LINE__ - 2, false);
				uwp_reject_submission(result);
				return result;
			}
			VkResult submitted{};
			{
				uwp_rsx::activity submitting(uwp_rsx::queue_submits);
				uwp_diagnostics::at(uwp_diagnostics::lane::submit, uwp_diagnostics::unit::swapchain, 62, __LINE__ + 1);
				acquire_global_submit_lock();
				submitted = dev.uwp_submits.issue([&]
				{
					uwp_diagnostics::at(uwp_diagnostics::lane::submit, uwp_diagnostics::unit::swapchain, 63, __LINE__ + 1);
					const auto status = vkQueueSubmit(dev.get_graphics_queue(), 0, nullptr, m_fences[image]);
					if (status < 0) uwp_diagnostics::renderer_failure(static_cast<int>(status), __LINE__ - 1, false);
					return status;
				});
				release_global_submit_lock();
			}
			if (submitted != VK_SUCCESS)
			{
				uwp_reject_submission(submitted);
				return submitted;
			}

			uwp_diagnostics::at(uwp_diagnostics::lane::submit, uwp_diagnostics::unit::swapchain, 64, __LINE__ + 1);
			if (const auto result = hand_over(image); result != VK_SUCCESS)
			{
				// A timeout still quarantines all pending images until the
				// normal swapchain drain. Actual device errors need recovery.
				if (result != VK_ERROR_OUT_OF_DATE_KHR) uwp_reject_submission(result);
				return result;
			}

			const u64 now = get_system_time();
			if (!m_last_present_us)
				uwp_present_log.notice("First frame submitted (frame copy on %s)", g_uwp_async_present_copy ? "its own thread" : "the RSX thread");
			if (m_last_present_us)
			{
				const u64 interval = now - m_last_present_us;
				if (interval >= 250'000)
					uwp_present_log.notice("Frame gap of %.3f s", interval / 1e6);
				m_interval_sum_us += interval;
				m_interval_max_us = std::max(m_interval_max_us, interval);
				if (++m_stats_count == c_stats_frames)
				{
					const u64 copier_us = m_copier_us.load();
					uwp_present_log.notice(" %.1f fps avg, frame interval avg %.1f ms max %.1f ms, RSX readback handoff %.2f ms, pixel copy %.2f ms",
						1e6 * m_stats_count / m_interval_sum_us, m_interval_sum_us / 1000.0 / m_stats_count, m_interval_max_us / 1000.0,
						m_wait_sum_us / 1000.0 / m_stats_count, (copier_us - m_copier_sum_us) / 1000.0 / m_stats_count);
					m_stats_count = 0;
					m_interval_sum_us = m_interval_max_us = m_wait_sum_us = 0;
					m_copier_sum_us = copier_us;
				}
			}
			m_last_present_us = now;
			return VK_SUCCESS;
		}
	};

	using swapchain_NATIVE = swapchain_UWP;

	[[maybe_unused]] static
	VkSurfaceKHR make_WSI_surface(VkInstance, display_handle_t, WSI_config*)
	{
		return VK_NULL_HANDLE;
	}
}
