#include "stdafx.h"
#include "VKCommandStream.h"
#include "VKResourceManager.h"
#include "vkutils/descriptors.h"
#include "vkutils/sync.h"

#include "Emu/IdManager.h"
#include "Emu/RSX/RSXOffload.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/system_config.h"
#ifdef RPCS3_UWP
#include "uwp/app/uwp_rsx_transfer.h"
#include "uwp/app/uwp_diagnostics.h"
#include "vkutils/shared.h"
#include "vkutils/device.h"
#include <mutex>
#endif

namespace vk
{
	// global submit guard to prevent race condition on queue submit
	shared_mutex g_submit_mutex;

#ifdef RPCS3_UWP
	// Time in queue submits (lock + vkQueueSubmit) and in the swapchain's frame hand-over
	// (fence wait for the previous frame, copy to the shell); read by the hitch frame log.
	atomic_t<u64> g_uwp_submit_us{0}, g_uwp_present_wait_us{0}, g_uwp_present_copy_us{0};
	// The swapchain's copy of each frame to the shell runs on a thread of its own (swapchain_uwp.hpp).
	bool g_uwp_async_present_copy = true;

	void uwp_reject_submission(VkResult result)
	{
		u32 bits = uwp_diagnostics::graphics;
		if (result == VK_ERROR_DEVICE_LOST) bits |= uwp_diagnostics::device_lost;
		if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY) bits |= uwp_diagnostics::memory_error;
		uwp_diagnostics::flags.fetch_or(bits);
		// vkQueueSubmit failures already close the gate. A failed reset
		// must also block submission with a potentially signalled fence.
		{
			std::lock_guard lock(g_submit_mutex);
			if (g_render_device) g_render_device->uwp_submits.reject(result);
		}
		if (!g_render_device || !g_render_device->is_lost())
			die_with_error(result, "UWP Vulkan submission or fence failed. Requesting renderer recovery.");
	}
#endif

	void acquire_global_submit_lock()
	{
		g_submit_mutex.lock();
	}

	void release_global_submit_lock()
	{
		g_submit_mutex.unlock();
	}

	FORCE_INLINE
	static void queue_submit_impl(const queue_submit_t& submit_info)
	{
		ensure(submit_info.pfence);
#ifdef RPCS3_UWP
		const u64 uwp_start = get_system_time();
		uwp_rsx::activity submitting(uwp_rsx::queue_submits);
#endif
		acquire_global_submit_lock();
		VkSubmitInfo info
		{
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.pNext = nullptr,
			.waitSemaphoreCount = submit_info.wait_semaphores_count,
			.pWaitSemaphores = submit_info.wait_semaphores.data(),
			.pWaitDstStageMask = submit_info.wait_stages.data(),
			.commandBufferCount = 1,
			.pCommandBuffers = &submit_info.commands,
			.signalSemaphoreCount = submit_info.signal_semaphores_count,
			.pSignalSemaphores = submit_info.signal_semaphores.data()
		};

#ifdef RPCS3_UWP
		const auto submit = [&]
		{
			// Record only a real driver failure. The gate can return an
			// earlier rejection without submitting this command buffer.
			const auto status = vkQueueSubmit(submit_info.queue, 1, &info, submit_info.pfence->handle);
			if (status < 0) uwp_diagnostics::renderer_failure(static_cast<int>(status), __LINE__ - 1, false);
			return status;
		};
		const VkResult result = g_render_device ? g_render_device->uwp_submits.issue(submit) : submit();
#else
		vkQueueSubmit(submit_info.queue, 1, &info, submit_info.pfence->handle);
#endif
		release_global_submit_lock();
#ifdef RPCS3_UWP
		g_uwp_submit_us += get_system_time() - uwp_start;
		submit_info.pfence->uwp_submission = result;
		if (result != VK_SUCCESS)
		{
			// Publish the rejection before recovery can wait on this work.
			// The consumer may release the fence as soon as it sees flushed.
			submit_info.pfence->signal_flushed();
			uwp_reject_submission(result);
			return;
		}
#endif

		// Signal fence
		submit_info.pfence->signal_flushed();
	}

	void queue_submit(const queue_submit_t& submit_info, VkBool32 flush)
	{
		rsx::get_current_renderer()->get_stats().submit_count++;

		// Access to this method must be externally synchronized.
		// Offloader is guaranteed to never call this for async flushes.
		vk::descriptors::flush();

		if (!flush && g_cfg.video.multithreaded_rsx)
		{
			auto packet = new queue_submit_t(submit_info);
			g_fxo->get<rsx::dma_manager>().backend_ctrl(rctrl_queue_submit, packet);
		}
		else
		{
			queue_submit_impl(submit_info);
		}
	}

	void queue_submit(const queue_submit_t* packet)
	{
		// Flush-only version used by asynchronous submit processing (MTRSX)
		queue_submit_impl(*packet);
	}

	void driver_manager_t::operator()()
	{
		while (thread_ctrl::state() != thread_state::aborting)
		{
			const auto wake_token = m_wake_event.observe();
			const auto last_eid = m_last_completed_eid.load();

			if (auto eid = m_eid_ctr.load(); eid != last_eid)
			{
				vk::get_resource_manager()->eid_completed(eid);

				m_last_completed_eid.store(eid);
				m_completed_signal++;
				m_completed_signal.notify_all();
			}

			thread_ctrl::wait_on(m_wake_event, wake_token);
		}
	}

	void driver_manager_t::notify_completed(u64 eid)
	{
		if (!m_enabled)
		{
			// Do not wake
			return;
		}

		m_eid_ctr.atomic_op([eid](u64& value)
		{
			value = std::max(value, eid);
		});

		m_wake_event++;
		m_wake_event.notify_one();
	}

	void driver_manager_t::drain()
	{
		const u64 target_eid = m_eid_ctr.load(); //<- Last request at time of calling

		// Now, we spam queue wake until our EID is reached
		while (true)
		{
			const u32 completion_token = m_completed_signal.observe();
			if (m_last_completed_eid.load() >= target_eid)
			{
				// Abort, watermark reached.
				break;
			}

			if (thread_ctrl::state() == thread_state::aborting)
			{
				// Abort, emulation state changed.
				break;
			}

			// Wake the worker thread.
			m_wake_event++;
			m_wake_event.notify_one();

			// Wait for worker thread.
			thread_ctrl::wait_on(m_completed_signal, completion_token);
		}
	}

	void driver_manager_t::set_enabled(bool state)
	{
		m_enabled.store(state);
	}
}
