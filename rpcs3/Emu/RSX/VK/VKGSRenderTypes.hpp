#pragma once

#include "vkutils/commands.h"
#include "vkutils/descriptors.h"
#include "VKDataHeapManager.h"
#include "VKResourceManager.h"

#include "Emu/RSX/Common/simple_array.hpp"
#include "Emu/RSX/Utils/rsx_utils.h"
#include "Emu/RSX/rsx_cache.h"
#include "Utilities/mutex.h"
#include "util/asm.hpp"

#ifdef RPCS3_UWP
#include "uwp/app/uwp_graphics.h"
#include "uwp/app/uwp_retirement.h"
#include <vector>
#endif

#include <optional>
#include <thread>

// Initial heap allocation values. The heaps are growable and will automatically increase in size to accomodate demands
#define VK_ATTRIB_RING_BUFFER_SIZE_M 64
#define VK_TEXTURE_UPLOAD_RING_BUFFER_SIZE_M 64
#define VK_UBO_RING_BUFFER_SIZE_M 16
#define VK_TRANSFORM_CONSTANTS_BUFFER_SIZE_M 16
#define VK_FRAGMENT_CONSTANTS_BUFFER_SIZE_M 16
#define VK_INDEX_RING_BUFFER_SIZE_M 16

#define VK_MAX_ASYNC_CB_COUNT 512

#define FRAME_PRESENT_TIMEOUT 10000000ull // 10 seconds
#define GENERAL_WAIT_TIMEOUT  2000000ull  // 2 seconds

namespace vk
{
	struct buffer_view;
	struct program_cache;
	struct pipeline_props;

	using vertex_cache = rsx::vertex_cache::default_vertex_cache<rsx::vertex_cache::uploaded_range>;
	using weak_vertex_cache = rsx::vertex_cache::weak_vertex_cache;
	using null_vertex_cache = vertex_cache;

	using shader_cache = rsx::shaders_cache<vk::pipeline_props, vk::program_cache>;

	struct vertex_upload_info
	{
		VkPrimitiveTopology primitive;
		u32 vertex_draw_count;
		u32 allocated_vertex_count;
		u32 first_vertex;
		u32 vertex_index_base;
		u32 vertex_index_offset;
		u32 persistent_window_offset;
		u32 volatile_window_offset;
		std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info;
#ifdef RPCS3_UWP
		std::vector<u32> uwp_index_counts{};
		u32 uwp_strip_cuts{};
#endif
	};

	struct command_buffer_chunk : public vk::command_buffer
	{
		u64 eid_tag = 0;
		u64 reset_id = 0;
		shared_mutex guard_mutex;
#ifdef RPCS3_UWP
		// Executed but not yet reset: the driver still holds this buffer's temporary resources
		bool needs_trim = false;
		uwp_graphics::query_dispatch uwp_query{};
#endif

		command_buffer_chunk() = default;

		inline void tag()
		{
			eid_tag = vk::get_event_id();
		}

		void reset()
		{
			if (is_pending && !poke())
			{
				wait(FRAME_PRESENT_TIMEOUT);
			}

			++reset_id;
			vk::command_buffer::reset();
#ifdef RPCS3_UWP
			needs_trim = false;
#endif
		}

#ifdef RPCS3_UWP
		// Dozen (Vulkan on D3D12) keeps a command buffer's temporary D3D12 buffers (image copy
		// staging, upload chunks of 4 MB) until the command buffer is reset, which RPCS3 only does
		// when it reuses the buffer, up to 512 submissions later. A scene with many copies piles up
		// gigabytes that way (GTA V). Resetting finished command buffers early returns that memory.
		// Must run on the thread that records into this chain's pool.
		bool trim()
		{
			if (!poke())
			{
				return false;
			}

			std::lock_guard lock(guard_mutex);

			if (needs_trim && !is_pending && !is_open)
			{
				vk::command_buffer::reset();
				needs_trim = false;
			}
			return !is_pending && !needs_trim && !is_open;
		}
#endif

		bool poke()
		{
			reader_lock lock(guard_mutex);

			if (!is_pending)
			{
				return true;
			}

			if (!m_submit_fence->flushed)
			{
				return false;
			}

#ifdef RPCS3_UWP
			if (m_submit_fence->uwp_submission != VK_SUCCESS)
			{
				lock.upgrade();
				// No submission, and hence no completion watermark. The
				// device gate prevents this buffer from being resubmitted.
				if (is_pending)
				{
					m_submit_fence->flushed.release(false);
					is_pending = false;
					eid_tag = 0;
				}
				return true;
			}
#endif
			const auto status = vkGetFenceStatus(pool->get_owner(), m_submit_fence->handle);
			switch (status)
			{
			case VK_SUCCESS:
				break;
			case VK_NOT_READY:
				return false;
			default:
#ifdef RPCS3_UWP
				vk::finish_pending_fence(m_submit_fence, status);
				break;
#else
				// A lost device never signals the fence. Retire the work so that waiters are released.
				if (vk::die_with_error(status)) break;
				return false;
#endif
			}

			lock.upgrade();

			// Retest
			if (!is_pending)
			{
				return true;
			}

			m_submit_fence->reset();
			vk::on_event_completed(eid_tag);

			is_pending = false;
			eid_tag = 0;
#ifdef RPCS3_UWP
			needs_trim = true;
#endif
			return true;
		}

		VkResult wait(u64 timeout = 0ull)
		{
			reader_lock lock(guard_mutex);

			if (!is_pending)
			{
				return VK_SUCCESS;
			}

			auto ret = vk::wait_for_fence(m_submit_fence, timeout);
#ifdef RPCS3_UWP
			if (m_submit_fence->uwp_submission != VK_SUCCESS)
			{
				lock.upgrade();
				if (is_pending)
				{
					m_submit_fence->flushed.release(false);
					is_pending = false;
					eid_tag = 0;
				}
				return ret;
			}
			// Untimed waits already perform this check. A timed wait can
			// expire with the GPU still using the fence and command buffer.
			if (timeout && ret != VK_SUCCESS)
				ret = vk::finish_pending_fence(m_submit_fence, ret);
#else
			switch (ret)
			{
			case VK_SUCCESS:
				break;
			default:
				// A lost device never signals the fence. Retire the work so that waiters are released.
				// NOTE: A timeout also means the device is hung. Some drivers fail to report the loss, so VK_TIMEOUT is handled as a device loss.
				if (vk::die_with_error(ret)) break;
				return ret;
			}
#endif

			lock.upgrade();

			// Retest
			if (!is_pending)
			{
				return ret;
			}

			m_submit_fence->reset();
			vk::on_event_completed(eid_tag);

			is_pending = false;
			eid_tag = 0;
#ifdef RPCS3_UWP
			needs_trim = true;
#endif
			return ret;
		}

#ifdef RPCS3_UWP
		// A query can outlive its command buffer recording. A newer
		// recording has no dependency on this read. Leave fence reset
		// and retirement to the usual owner of the command buffer.
		VkResult wait_for_queries(u64 recording)
		{
			reader_lock lock(guard_mutex);
			if (!is_pending || reset_id != recording) return VK_SUCCESS;
			return vk::wait_for_fence(m_submit_fence);
		}
#endif

		void flush()
		{
			reader_lock lock(guard_mutex);

			if (!is_pending)
			{
				return;
			}

			m_submit_fence->wait_flush();
		}
	};

	struct occlusion_data
	{
		rsx::simple_array<u32> indices;
		command_buffer_chunk* command_buffer_to_wait = nullptr;
		u64 command_buffer_sync_id = 0;
#ifdef RPCS3_UWP
		u64 uwp_query_recording{};
		u32 uwp_draws_at_close = UINT32_MAX;
#endif

		bool is_current(command_buffer_chunk* cmd) const
		{
			return (command_buffer_to_wait == cmd && command_buffer_sync_id == cmd->reset_id);
		}

		void set_sync_command_buffer(command_buffer_chunk* cmd)
		{
			command_buffer_to_wait = cmd;
			command_buffer_sync_id = cmd->reset_id;
#ifdef RPCS3_UWP
			uwp_query_recording = cmd->uwp_recording_id;
			uwp_draws_at_close = UINT32_MAX;
#endif
		}

		void sync()
		{
			if (command_buffer_to_wait->reset_id == command_buffer_sync_id)
			{
				// Allocation stack is FIFO and very long so no need to actually wait for fence signal
				command_buffer_to_wait->flush();
			}
		}
	};

	struct frame_context_t
	{
		VkSemaphore acquire_signal_semaphore = VK_NULL_HANDLE;
		VkSemaphore present_wait_semaphore = VK_NULL_HANDLE;

		rsx::flags32_t flags = 0;

		u32 present_image = -1;
		command_buffer_chunk* swap_command_buffer = nullptr;

		data_heap_manager::managed_heap_snapshot_t heap_snapshot;
		u64 last_frame_sync_time = 0;

		void init(VkDevice dev)
		{
			VkSemaphoreCreateInfo semaphore_info = {};
			semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
			vkCreateSemaphore(dev, &semaphore_info, nullptr, &present_wait_semaphore);
			vkCreateSemaphore(dev, &semaphore_info, nullptr, &acquire_signal_semaphore);
		}

		void destroy(VkDevice dev)
		{
			vkDestroySemaphore(dev, present_wait_semaphore, nullptr);
			vkDestroySemaphore(dev, acquire_signal_semaphore, nullptr);
		}

		// Copy shareable information
		void grab_resources(frame_context_t& other)
		{
			present_wait_semaphore = other.present_wait_semaphore;
			acquire_signal_semaphore = other.acquire_signal_semaphore;
			flags = other.flags;
			heap_snapshot = other.heap_snapshot;
		}

		void tag_frame_end()
		{
			heap_snapshot = data_heap_manager::get_heap_snapshot();
			last_frame_sync_time = rsx::get_shared_tag();
		}

		void reset_heap_ptrs()
		{
			last_frame_sync_time = 0;
			heap_snapshot.clear();
		}
	};

	struct flush_request_task
	{
		atomic_t<bool> pending_state{ false };  //Flush request status; true if rsx::thread is yet to service this request
		atomic_t<int> num_waiters{ 0 };  //Number of threads waiting for this request to be serviced
		bool hard_sync = false;

		flush_request_task() = default;

		void post(bool _hard_sync)
		{
			hard_sync = (hard_sync || _hard_sync);
			pending_state = true;
			num_waiters++;
		}

		void remove_one()
		{
			num_waiters--;
		}

		void clear_pending_flag()
		{
			hard_sync = false;
			pending_state.store(false);
		}

		bool pending() const
		{
			return pending_state.load();
		}

		void consumer_wait() const
		{
			utils::spin_wait(num_waiters, [](auto v)
			{
				return v == 0;
			});
		}

		void producer_wait() const
		{
			utils::spin_wait(pending_state, [](auto v)
			{
				return !v;
			});
		}
	};

	struct present_surface_info
	{
		u32 address;
		u32 format;
		u32 width;
		u32 height;
		u32 pitch;
		u8  eye;
	};

	struct draw_call_t
	{
		u32 subdraw_id;
	};

	template<int Count>
	class command_buffer_chain
	{
		atomic_t<u32> m_current_index = 0;
		std::array<vk::command_buffer_chunk, Count> m_cb_list;

	public:
		command_buffer_chain() = default;

		void create(command_pool& pool, vk::command_buffer::access_type_hint access)
		{
#ifdef RPCS3_UWP
			m_retirement = {};
			m_current_index = 0;
			// Only the primary chain has a single recording owner. Allocate
			// every secondary entry before concurrent access is possible.
			const auto initial = access == vk::command_buffer::access_type_hint::flush_only
				? uwp_vk::retirement<Count>::reserve : m_cb_list.size();
			for (usz i = 0; i < initial; ++i)
			{
				auto& cb = m_cb_list[i];
#else
			for (auto& cb : m_cb_list)
			{
#endif
				cb.create(pool);
				cb.access_hint = access;
			}
		}

		void destroy()
		{
			for (auto& cb : m_cb_list)
			{
				cb.destroy();
			}
		}

		void poke_all()
		{
			for (auto& cb : m_cb_list)
			{
				cb.poke();
			}
		}

		void wait_all()
		{
			for (auto& cb : m_cb_list)
			{
				cb.wait();
			}
		}

		inline command_buffer_chunk* next()
		{
			const auto result_id = ++m_current_index % Count;
			auto result = &m_cb_list[result_id];

			if (!result->poke())
			{
				rsx_log.error("CB chain has run out of free entries!");
			}

			return result;
		}

		inline command_buffer_chunk* get()
		{
			return &m_cb_list[m_current_index % Count];
		}

#ifdef RPCS3_UWP
		// Every switch of the primary pool passes here, including hard syncs.
		// Secondary buffers can be used from other threads and still use next().
		command_buffer_chunk* next_primary()
		{
			const auto slot = m_retirement.next_primary(m_current_index % Count);
			auto* result = &m_cb_list[slot];
			if (slot >= uwp_vk::retirement<Count>::reserve && !static_cast<VkCommandBuffer>(*result))
			{
				// The reserve may overflow during a GPU burst. Keep the
				// full capacity without waiting on a busy earlier slot.
				result->create(m_cb_list.front().get_command_pool());
				result->access_hint = m_cb_list.front().access_hint;
			}
			m_current_index = static_cast<u32>(slot);
			if (!result->poke())
			{
				rsx_log.error("CB chain has run out of free entries!");
			}
			return result;
		}

		const auto& primary_usage() const { return m_retirement; }

		void trim()
		{
			m_retirement.visit([this](usz i) { return m_cb_list[i].trim(); });
		}

	private:
		uwp_vk::retirement<Count> m_retirement;
#endif
	};
}
