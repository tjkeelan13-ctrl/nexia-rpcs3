#include "stdafx.h"
#include "Emu/RSX/VK/VKGSRenderTypes.hpp"
#include "VKTextureCache.h"
#include "VKCompute.h"
#include "VKAsyncScheduler.h"
#include "vkutils/data_heap.h"

#include "util/asm.hpp"
#ifdef RPCS3_UWP
#include "VKGSRender.h"
#include "Emu/Cell/timers.hpp"
#include "uwp/app/uwp_pacing.h"
#include "uwp/app/uwp_rsx_protection.h"
#include "uwp/app/uwp_rsx_transfer.h"
#include "uwp/app/uwp_diagnostics.h"
#include "uwp/app/uwp_rsx_inputs.h"
#include "uwp/app/uwp_scanout.h"
#include "VKFormats.h"
#endif

namespace vk
{
	u64 hash_image_properties(VkFormat format, u16 w, u16 h, u16 d, u16 mipmaps, VkImageType type, VkImageCreateFlags create_flags, VkSharingMode sharing_mode)
	{
		/**
		* Key layout:
		* 00-08: Format  (Max 255)
		* 08-24: Width   (Max 64K)
		* 24-40: Height  (Max 64K)
		* 40-49: Depth   (Max 512)  <- Encoded as depth - 1 since depth is always in the range [1, 512]
		* 49-54: Mipmaps (Max 31)   <- We have some room here, it is not possible to have more than 12 mip levels on PS3 and 16 on PC is pushing it.
		* 54-56: Type    (Max 3)
		* 56-57: Sharing (Max 1)    <- Boolean. Exclusive = 0, shared = 1
		* 57-64: Flags   (Max 127)  <- We have some room here, we only care about a small subset of create flags.
		*/
		ensure(static_cast<u32>(format) < 0xFF);
		ensure(d >= 1 && d <= 512);
		return (static_cast<u64>(format) & 0xFF) |
			(static_cast<u64>(w) << 8) |
			(static_cast<u64>(h) << 24) |
			(static_cast<u64>(d - 1) << 40) |
			(static_cast<u64>(mipmaps) << 49) |
			(static_cast<u64>(type) << 54) |
			(static_cast<u64>(sharing_mode) << 56) |
			(static_cast<u64>(create_flags) << 57);
	}

	texture_cache::cached_image_reference_t::cached_image_reference_t(texture_cache* parent, std::unique_ptr<vk::viewable_image>& previous)
	{
		ensure(previous);

		this->parent = parent;
		this->data = std::move(previous);
	}

	texture_cache::cached_image_reference_t::~cached_image_reference_t()
	{
		// Erase layout information to force TOP_OF_PIPE transition next time.
		data->current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
		data->current_queue_family = VK_QUEUE_FAMILY_IGNORED;

		// Move this object to the cached image pool
		const auto key = hash_image_properties(data->format(), data->width(), data->height(), data->depth(), data->mipmaps(), data->info.imageType, data->info.flags, data->info.sharingMode);
		std::lock_guard lock(parent->m_cached_pool_lock);

		if (!parent->m_cache_is_exiting)
		{
			parent->m_cached_memory_size += data->memory->size();
			parent->m_cached_images.emplace_front(key, data);
		}
		else
		{
			// Destroy if the cache is closed. The GPU is done with this resource anyway.
			data.reset();
		}
	}

	void cached_texture_section::dma_transfer(vk::command_buffer& cmd, vk::image* src, const areai& src_area, const utils::address_range32& valid_range, u32 pitch)
	{
		ensure(src->samples() == 1);

		if (!m_device)
		{
			m_device = &cmd.get_command_pool().get_owner();
		}

		if (dma_fence)
		{
			// NOTE: This can be reached if previously synchronized, or a special path happens.
			// If a hard flush occurred while this surface was flush_always the cache would have reset its protection afterwards.
			// DMA resource would still be present but already used to flush previously.
			vk::get_resource_manager()->dispose(dma_fence);
		}

		if (vk::is_renderpass_open(cmd))
		{
			vk::end_renderpass(cmd);
		}

		src->push_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

		const auto internal_bpp = vk::get_format_texel_width(src->format());
		const auto transfer_width = static_cast<u32>(src_area.width());
		const auto transfer_height = static_cast<u32>(src_area.height());
		real_pitch = internal_bpp * transfer_width;
		rsx_pitch = pitch;

		const bool require_format_conversion = !!(src->aspect() & VK_IMAGE_ASPECT_STENCIL_BIT) || src->format() == VK_FORMAT_D32_SFLOAT;
		const auto tiled_region = rsx::get_current_renderer()->get_tiled_memory_region(valid_range);
		const bool require_tiling = !!tiled_region;
		const bool require_gpu_transform = require_format_conversion || pack_unpack_swap_bytes || require_tiling;

#ifdef RPCS3_UWP
		m_tile_dma_length = 0;
#endif
		auto dma_sync_region = valid_range;
		dma_mapping_handle dma_mapping = { 0, nullptr };

		auto dma_sync = [&](bool load, bool force = false)
		{
			if (dma_mapping.second && !force)
			{
				return;
			}

			dma_mapping = vk::map_dma(dma_sync_region.start, dma_sync_region.length());
			if (load)
			{
				vk::load_dma(dma_sync_region.start, dma_sync_region.length());
			}
		};

		if (require_gpu_transform)
		{
			const auto transfer_pitch = real_pitch;
			const auto task_length = transfer_pitch * src_area.height();
			auto working_buffer_length = calculate_working_buffer_size(task_length, src->aspect());

#if !DEBUG_DMA_TILING
#ifdef RPCS3_UWP
			u32 encode_window = 0;
			const u32 encode_offset = utils::align(static_cast<u32>(task_length), 256u);
#else
			const auto encode_offset = task_length;
#endif
			if (require_tiling)
			{
				dma_sync_region = tiled_region.tile_align(dma_sync_region);
				const u32 tile_bytes = tiled_region.tile->size;
#if defined(RPCS3_UWP) && !VISUALIZE_GPU_TILING
				const u32 tile_offset = dma_sync_region.start - tiled_region.base_address;
				if (pitch == tiled_region.tile->pitch && valid_range.end - tiled_region.base_address < tile_bytes)
				{
					const auto banks = uwp_rsx::tile_banks(tile_bytes, tile_offset, dma_sync_region.length());
					if (banks.length)
					{
						m_tile_dma_start = tiled_region.base_address + banks.offset;
						m_tile_dma_length = banks.length;
						dma_sync_region = utils::address_range32::start_length(m_tile_dma_start, banks.length);
					}
				}
				// Reserve only the bytes actually loaded and copied back. Keep the
				// original allocation for scatter copies or unusual tile geometry.
				encode_window = uwp_rsx::tile_window(tile_bytes, dma_sync_region.start - tiled_region.base_address,
					dma_sync_region.length(), pitch == tiled_region.tile->pitch);
				working_buffer_length += encode_offset - task_length;
				working_buffer_length += encode_window ? encode_window : std::max<u64>(tile_bytes, dma_sync_region.length());
				if (encode_window && tile_bytes - encode_window >= (16u << 20))
				{
					static std::atomic<unsigned> reports{};
					if (reports.load(std::memory_order_relaxed) < 4 && reports.fetch_add(1, std::memory_order_relaxed) < 4)
						rsx_log.notice("UWP DMA: using %u KiB window of %u KiB tile", encode_window >> 10, tile_bytes >> 10);
				}
#else
				working_buffer_length += encode_offset - task_length;
				working_buffer_length += tile_bytes;
#endif
			}
#endif
			u32 result_offset = 0;
			auto working_buffer = vk::get_scratch_buffer(cmd, working_buffer_length,
				VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);

			VkBufferImageCopy region = {};
			region.imageSubresource = { src->aspect(), 0, 0, 1 };
			region.imageOffset = { src_area.x1, src_area.y1, 0 };
			region.imageExtent = { transfer_width, transfer_height, 1 };

			bool require_rw_barrier = true;
			image_readback_options_t xfer_options{};
			xfer_options.swap_bytes = require_format_conversion && pack_unpack_swap_bytes;
			vk::copy_image_to_buffer(cmd, src, working_buffer, region, xfer_options);

			// NOTE: For depth/stencil formats, copying to buffer and byteswap are combined into one step above
			if (pack_unpack_swap_bytes && !require_format_conversion)
			{
				const auto texel_layout = vk::get_format_element_size(src->format());
				const auto elem_size = texel_layout.first;
				vk::cs_shuffle_base* shuffle_kernel;

				if (elem_size == 2)
				{
					shuffle_kernel = vk::get_compute_task<vk::cs_shuffle_16>();
				}
				else if (elem_size == 4)
				{
					shuffle_kernel = vk::get_compute_task<vk::cs_shuffle_32>();
				}
				else
				{
					ensure(get_context() == rsx::texture_upload_context::dma);
					shuffle_kernel = nullptr;
				}

				if (shuffle_kernel)
				{
					vk::insert_buffer_memory_barrier(cmd, working_buffer->value, 0, task_length,
						VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

					shuffle_kernel->run(cmd, working_buffer, task_length);

					if (!require_tiling)
					{
						vk::insert_buffer_memory_barrier(cmd, working_buffer->value, 0, task_length,
							VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
							VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);

						require_rw_barrier = false;
					}
				}
			}

			if (require_tiling)
			{
#if !DEBUG_DMA_TILING
				// Input can come from a plain image copy or a conversion kernel.
				// Complete both before encoding or repurposing conversion scratch.
				vk::insert_buffer_memory_barrier(cmd, working_buffer->value, 0, task_length,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

				// We don't need to calibrate write if two conditions are met:
				// 1. The start offset of our 2D region is a multiple of 64 lines
				// 2. We use the whole pitch.
				// If these conditions are not met, we need to upload the entire tile (or at least the affected tiles wholly)

				// FIXME: There is a 3rd condition - write onto already-persisted range. e.g One transfer copies half the image then the other half is copied later.
				// We don't need to load again for the second copy in that scenario.

				bool partial_tile = valid_range.start != dma_sync_region.start || real_pitch != tiled_region.tile->pitch;
#ifdef RPCS3_UWP
				// A full-width read can stop inside the final 64-line tile.
				// Preserve untouched texels, e.g. 720 visible rows in a 768-row window.
				partial_tile |= valid_range.end != dma_sync_region.end || task_length != dma_sync_region.length();
#endif
				if (partial_tile)
				{
					// Tile indices run to the end of the row (full pitch).
					// Tiles address outside their 64x64 area too, so we need to actually load the whole thing and "fill in" missing blocks.
					// Visualizing "hot" pixels when doing a partial copy is very revealing, there's lots of data from the padding areas to be filled in.

					dma_sync(true);
					ensure(dma_mapping.second);

					// Upload memory to the working buffer
					const auto dst_offset = encode_offset; // Append after the linear input
					VkBufferCopy mem_load{};
					mem_load.srcOffset = dma_mapping.first;
					mem_load.dstOffset = dst_offset;
					mem_load.size = dma_sync_region.length();
					vkCmdCopyBuffer(cmd, dma_mapping.second->value, working_buffer->value, 1, &mem_load);

					// Transfer -> Compute barrier
					vk::insert_buffer_memory_barrier(cmd, working_buffer->value, dst_offset, dma_sync_region.length(),
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
				}

				// Prepare payload
				const RSX_detiler_config config =
				{
					.tile_base_address = tiled_region.base_address,
					.tile_base_offset = valid_range.start - tiled_region.base_address,
					.tile_rw_offset = dma_sync_region.start - tiled_region.base_address,
					.tile_size = tiled_region.tile->size,
#ifdef RPCS3_UWP
					.tile_window_bytes = encode_window,
#endif
					.tile_pitch = tiled_region.tile->pitch,
					.bank = tiled_region.tile->bank,

					.dst = working_buffer,
					.dst_offset = encode_offset,
					.src = working_buffer,
					.src_offset = 0,

					// TODO: Check interaction with anti-aliasing
					.image_width = static_cast<u16>(transfer_width),
					.image_height = static_cast<u16>(transfer_height),
					.image_pitch = real_pitch,
					.image_bpp = context == rsx::texture_upload_context::dma ? internal_bpp : rsx::get_format_block_size_in_bytes(gcm_format)
				};

				// Execute
				const auto job = vk::get_compute_task<vk::cs_tile_memcpy<RSX_detiler_op::encode>>();
				job->run(cmd, config);
#ifdef RPCS3_UWP
				uwp_rsx::scanout.tiles.encode(transfer_height, partial_tile, pitch == tiled_region.tile->pitch);
#endif

				// Update internal variables
				result_offset = encode_offset;
				real_pitch = tiled_region.tile->pitch; // We're always copying the full image. In case of partials we're "filling in" blocks, not doing partial 2D copies.
				require_rw_barrier = true;

#if VISUALIZE_GPU_TILING
				if (g_cfg.video.renderdoc_compatiblity)
				{
					vk::insert_buffer_memory_barrier(cmd, working_buffer->value, result_offset, working_buffer_length,
						VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

					// Debug write
					auto scratch_img = vk::get_typeless_helper(VK_FORMAT_B8G8R8A8_UNORM, RSX_FORMAT_CLASS_COLOR, tiled_region.tile->pitch / 4, 768);
					scratch_img->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

					VkBufferImageCopy dbg_copy{};
					dbg_copy.bufferOffset = config.dst_offset;
					dbg_copy.imageExtent.width = width;
					dbg_copy.imageExtent.height = height;
					dbg_copy.imageExtent.depth = 1;
					dbg_copy.bufferRowLength = tiled_region.tile->pitch / 4;
					dbg_copy.imageSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1 };
					vk::copy_buffer_to_image(cmd, working_buffer, scratch_img, dbg_copy);

					scratch_img->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
				}
#endif

#endif
			}

			if (require_rw_barrier)
			{
				vk::insert_buffer_memory_barrier(cmd, working_buffer->value, result_offset, dma_sync_region.length(),
					VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
					VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
			}

			if (rsx_pitch == real_pitch) [[likely]]
			{
				dma_sync(false);

				VkBufferCopy copy = {};
				copy.srcOffset = result_offset;
				copy.dstOffset = dma_mapping.first;
				copy.size = dma_sync_region.length();
				vkCmdCopyBuffer(cmd, working_buffer->value, dma_mapping.second->value, 1, &copy);
			}
			else
			{
				dma_sync(true);

				rsx::simple_array<VkBufferCopy> copy;
				copy.reserve(transfer_height);

				u32 dst_offset = dma_mapping.first;
				u32 src_offset = result_offset;

				for (unsigned row = 0; row < transfer_height; ++row)
				{
					copy.push_back({ src_offset, dst_offset, transfer_pitch });
					src_offset += real_pitch;
					dst_offset += rsx_pitch;
				}

				vkCmdCopyBuffer(cmd, working_buffer->value, dma_mapping.second->value, transfer_height, copy.data());
			}
		}
		else
		{
			dma_sync(false);

			VkBufferImageCopy region = {};
			region.bufferRowLength = (rsx_pitch / internal_bpp);
			region.imageSubresource = { src->aspect(), 0, 0, 1 };
			region.imageOffset = { src_area.x1, src_area.y1, 0 };
			region.imageExtent = { transfer_width, transfer_height, 1 };

			region.bufferOffset = dma_mapping.first;
			vkCmdCopyImageToBuffer(cmd, src->value, src->current_layout, dma_mapping.second->value, 1, &region);
		}

		// Post-transfer barrier on dma layer
		vk::insert_buffer_memory_barrier(
			cmd, dma_mapping.second->value,
			dma_mapping.first, dma_sync_region.length(),
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
		);

		src->pop_layout(cmd);

		VkBufferMemoryBarrier2KHR mem_barrier =
		{
			.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR,
			.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR,      // Finish all transfer...
			.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
#ifdef RPCS3_UWP
			// flush_dma reads this mapped memory on the CPU. Cover the full
			// tile-aligned transfer, including any leading partial rows.
			.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR | VK_PIPELINE_STAGE_2_HOST_BIT_KHR,
			.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT_KHR,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.buffer = dma_mapping.second->value,
			.offset = dma_mapping.first,
			.size = dma_sync_region.length()
#else
			.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR,  // ...before proceeding with any command
			.dstAccessMask = 0,
			.buffer = dma_mapping.second->value,
			.offset = dma_mapping.first,
			.size = valid_range.length()
#endif
		};

		// Create event object for this transfer and queue signal op
		dma_fence = std::make_unique<vk::event>(*m_device, sync_domain::host);
		dma_fence->signal(cmd,
		{
			.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
			.bufferMemoryBarrierCount = 1,
			.pBufferMemoryBarriers = &mem_barrier
		});

		// Set cb flag for queued dma operations
		cmd.set_flag(vk::command_buffer::cb_has_dma_transfer);
#ifdef RPCS3_UWP
		if (get_context() == rsx::texture_upload_context::framebuffer_storage)
			uwp_rsx::inputs.download(valid_range.start, valid_range.length(), pitch, require_tiling);
#endif

		if (get_context() == rsx::texture_upload_context::dma)
		{
			// Save readback hint in case transformation is required later
			switch (internal_bpp)
			{
			case 2:
				gcm_format = CELL_GCM_TEXTURE_R5G6B5;
				break;
			case 4:
			default:
				gcm_format = CELL_GCM_TEXTURE_A8R8G8B8;
				break;
			}
		}

		synchronized = true;
		sync_timestamp = rsx::get_shared_tag();
	}

	void texture_cache::on_section_destroyed(cached_texture_section& tex)
	{
		if (tex.is_managed() && tex.exists())
		{
			auto disposable = vk::disposable_t::make(new cached_image_reference_t(this, tex.get_texture()));
			vk::get_resource_manager()->dispose(disposable);
		}
	}

	void texture_cache::clear()
	{
		{
			std::lock_guard lock(m_cached_pool_lock);
			m_cache_is_exiting = true;
		}
		baseclass::clear();

		m_cached_images.clear();
		m_cached_memory_size = 0;
	}

#ifdef RPCS3_UWP
	bool cached_texture_section::wait_for_dma_readback()
	{
		if (m_device->is_lost()) return false;

		const auto status = uwp_rsx::timed_dma(VK_TIMEOUT, [&]
		{
			uwp_rsx::activity waiting(uwp_rsx::dma_waits);
			uwp_diagnostics::at(uwp_diagnostics::lane::draw, uwp_diagnostics::unit::texture, 66, __LINE__ + 1);
			return vk::wait_for_event(dma_fence.get(), GENERAL_WAIT_TIMEOUT);
		}, [&](unsigned n, VkResult result)
		{
			rsx_log.notice("UWP DMA: event wait %u result=%d, range=%u bytes, image=%ux%u, pitch=%u",
				n, static_cast<s32>(result), get_confirmed_range().length(), width, height, rsx_pitch);
		}, [] { return get_system_time(); }, m_tex_cache ? &m_tex_cache->uwp_dma.event : nullptr);

		if (status == VK_SUCCESS) return true;
		// Non-timeout errors already went through die_with_error in wait_for_event.
		if (status == VK_TIMEOUT)
			vk::die_with_error(status, "UWP DMA event did not signal. Skipping host copy and requesting renderer recovery.");
		return false;
	}
#endif

#ifdef RPCS3_UWP
	struct temporary_section_timer
	{
		std::atomic<std::uint64_t>& elapsed;
		u64 start = uwp_rsx::scanout.tiles.lbp3() ? get_system_time() : 0;
		std::atomic<std::uint64_t>* path = nullptr;
		bool multi = false, merged = false;

		void record(u32 count, std::atomic<std::uint64_t>& metric)
		{
			path = &metric;
			auto& trace = uwp_rsx::scanout.tiles;
			trace.input_regions.fetch_add(count, std::memory_order_relaxed);
			multi = count > 1;
			if (multi) trace.multi_calls.fetch_add(1, std::memory_order_relaxed);
		}

		~temporary_section_timer()
		{
			if (!start) return;
			const auto end = get_system_time();
			if (end <= start) return;
			elapsed.fetch_add(end - start, std::memory_order_relaxed);
			if (path) path->fetch_add(end - start, std::memory_order_relaxed);
			auto& trace = uwp_rsx::scanout.tiles;
			if (path == &trace.typeless_us)
			{
				if (multi) trace.multi_conversion_us.fetch_add(end - start, std::memory_order_relaxed);
				else trace.observe_single(end - start);
			}
			if (merged) trace.merged_us.fetch_add(end - start, std::memory_order_relaxed);
		}
	};

	// Same conversion as copy_image_typeless for uncompressed color.
	// Gather disjoint regions in one allocation, then shuffle the packed
	// words once. Validate the entire request before recording anything.
	template<class Region>
	static bool copy_converted_color(vk::command_buffer& cmd, vk::image* dst, const Region* regions, u32 count)
	{
		using plan = uwp_rsx::color_conversion;
		if (!count || count > plan::limit || !regions[0].src || !cmd.is_recording() ||
			dst->current_layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL || dst->samples() != 1 ||
			dst->aspect() != VK_IMAGE_ASPECT_COLOR_BIT || !(dst->info.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
			(dst->type() != VK_IMAGE_TYPE_3D && dst->type() != VK_IMAGE_TYPE_2D)) return false;

		const auto first = regions[0].src;
		if (count == 1 && (dst->type() != VK_IMAGE_TYPE_2D || dst->layers() != 1 || first->layers() != 1 ||
			(dst->current_queue_family != VK_QUEUE_FAMILY_IGNORED && dst->current_queue_family != cmd.get_queue_family())))
			return false;
		if (first->aspect() != VK_IMAGE_ASPECT_COLOR_BIT || formats_are_bitcast_compatible(dst, first)) return false;
		const auto from = vk::get_format_convert_flags(first->format());
		const auto to = vk::get_format_convert_flags(dst->format());
		// The other formats without a byte-order operation are block-compressed.
		if ((!from.first && first->format() != VK_FORMAT_R8_UNORM) ||
			(!to.first && dst->format() != VK_FORMAT_R8_UNORM)) return false;
		const u32 a = vk::get_format_texel_width(first->format());
		const u32 b = vk::get_format_texel_width(dst->format());
		if (!a || !b || (256 % a) || (256 % b)) return false;

		const bool volume = dst->type() == VK_IMAGE_TYPE_3D;
		plan scratch;
		std::array<VkBufferImageCopy, plan::limit> input, output;
		for (u32 i = 0; i < count; ++i)
		{
			const auto& s = regions[i];
			const auto src = s.src;
			if (!src || src->value == dst->value || src->format() != first->format() ||
				src->aspect() != VK_IMAGE_ASPECT_COLOR_BIT || src->samples() != 1 ||
				src->type() != VK_IMAGE_TYPE_2D || !(src->info.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
				src->current_layout == VK_IMAGE_LAYOUT_UNDEFINED || s.level >= dst->mipmaps() || s.level >= 16 ||
				(src->current_queue_family != VK_QUEUE_FAMILY_IGNORED && src->current_queue_family != cmd.get_queue_family()))
				return false;
			u32 x = s.src_x, w = s.src_w;
			if (s.xform == rsx::surface_transform::coordinate_transform)
			{
				if ((x * b) % a || (w * b) % a) return false;
				x = x * b / a;
				w = w * b / a;
			}
			else if (s.xform != rsx::surface_transform::identity) return false;
			if (x + w > src->width() || u32{s.src_y} + s.src_h > src->height() || s.src_h != s.dst_h) return false;
			if (const auto surface = dynamic_cast<vk::render_target*>(src))
			{
				if (surface->get_spp() != 1) return false;
				auto sx = static_cast<u16>(x), sw = static_cast<u16>(w), sy = s.src_y, sh = s.src_h;
				surface->transform_samples_to_pixels(sx, sw, sy, sh);
				if (sx != x || sw != w || sy != s.src_y || sh != s.src_h) return false;
			}

			u32 offset = 0, pitch;
			const auto mip = [&](u32 n) { return (std::max)(1u, n >> s.level); };
			if (count == 1)
			{
				// Tight rows already aligned for D3D12 need no padding.
				// Both image extents stay unchanged even when the two
				// formats express the same byte pitch in different texels.
				pitch = scratch.single_pitch(s, dst->width(), dst->height(), w * a, s.dst_w * b);
				if (!pitch) return false;
				if (pitch == w * a)
				{
					uwp_rsx::scanout.tiles.aligned_singles.fetch_add(1, std::memory_order_relaxed);
					return false;
				}
			}
			else if (!scratch.append(regions, i, mip(dst->width()), mip(dst->height()),
				volume ? mip(dst->depth()) : dst->layers(), w * a, s.dst_w * b, offset, pitch)) return false;
			input[i] = VkBufferImageCopy{offset, pitch / a, 0,
				{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
				{static_cast<s32>(x), s.src_y, 0}, {w, s.src_h, 1}};
			output[i] = VkBufferImageCopy{offset, pitch / b, 0,
				{VK_IMAGE_ASPECT_COLOR_BIT, s.level, volume ? 0u : s.dst_z, 1},
				{s.dst_x, s.dst_y, volume ? s.dst_z : 0}, {s.dst_w, s.dst_h, 1}};
		}

		if (vk::is_renderpass_open(cmd)) vk::end_renderpass(cmd);
		auto buffer = vk::get_scratch_buffer(cmd, scratch.bytes, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
		for (u32 i = 0; i < count;)
		{
			const auto src = regions[i].src;
			u32 next = i + 1;
			while (next < count && regions[next].src == src) ++next;
			src->push_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			const auto reads = plan::compact(input.data() + i, next - i, a, false);
			vkCmdCopyImageToBuffer(cmd, src->value, src->current_layout, buffer->value, reads, input.data() + i);
			src->pop_layout(cmd);
			i = next;
		}
		if (from.first != to.first || (from.first && from.second != to.second))
		{
			vk::insert_buffer_memory_barrier(cmd, buffer->value, 0, scratch.bytes,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
			vk::cs_shuffle_base* task;
			if (from.first && to.first) task = vk::get_compute_task<vk::cs_shuffle_32_16>();
			else if ((from.first ? from.second : to.second) == 4) task = vk::get_compute_task<vk::cs_shuffle_32>();
			else task = vk::get_compute_task<vk::cs_shuffle_16>();
			task->run(cmd, buffer, scratch.bytes);
			vk::insert_buffer_memory_barrier(cmd, buffer->value, 0, scratch.bytes,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		}
		else
		{
			vk::insert_buffer_memory_barrier(cmd, buffer->value, 0, scratch.bytes,
				VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		}
		const auto writes = plan::compact(output.data(), count, b, volume);
		vkCmdCopyBufferToImage(cmd, buffer->value, dst->value, dst->current_layout, writes, output.data());
		return true;
	}
#endif

	void texture_cache::copy_transfer_regions_impl(vk::command_buffer& cmd, vk::image* dst, const rsx::simple_array<copy_region_descriptor>& sections_to_transfer) const
	{
		const auto dst_aspect = dst->aspect();
		const auto dst_bpp = vk::get_format_texel_width(dst->format());

		std::unordered_set<decltype(sections_to_transfer.front().src)> processed_input_images;
#ifdef RPCS3_UWP
		temporary_section_timer section_time{uwp_rsx::scanout.tiles.sections_us};
		if (section_time.start)
		{
			auto& trace = uwp_rsx::scanout.tiles;
			const auto count = static_cast<u32>(sections_to_transfer.size());
			section_time.record(count, trace.direct_us);
			if (copy_converted_color(cmd, dst, sections_to_transfer.data(), count))
			{
				section_time.path = &trace.typeless_us;
				trace.color_regions.fetch_add(count, std::memory_order_relaxed);
				if (count == 1)
				{
					trace.padded_singles.fetch_add(1, std::memory_order_relaxed);
				}
				else
				{
					section_time.merged = true;
					trace.merged_regions.fetch_add(count, std::memory_order_relaxed);
					trace.merged_calls.fetch_add(1, std::memory_order_relaxed);
				}
				return;
			}
		}
		// Most temporary images have only one source. Track it directly
		// without allocating a hash table on every copy or refresh.
		const auto single = sections_to_transfer.size() == 1 ? sections_to_transfer.front().src : nullptr;
#endif

		// Generates a region to write data to the final destination
		const auto get_output_region = [&](const copy_region_descriptor& section, s32 in_x, s32 in_y, u32 w, u32 h, vk::image* data_src)
		{
			VkImageCopy copy_rgn = {
				.srcSubresource = { data_src->aspect(), 0, 0, 1},
				.srcOffset = { in_x, in_y, 0 },
				.dstSubresource = { dst_aspect, section.level, 0, 1 },
				.dstOffset = { section.dst_x, section.dst_y, 0 },
				.extent = { w, h, 1 }
			};

			if (dst->info.imageType == VK_IMAGE_TYPE_3D)
			{
				copy_rgn.dstOffset.z = section.dst_z;
			}
			else
			{
				copy_rgn.dstSubresource.baseArrayLayer = section.dst_z;
			}

			return copy_rgn;
		};

		const auto configure_subresource = [&](const copy_region_descriptor& section, coord3i& coord, rsx::image_copy_subresource_layers& mip_layers)
		{
			mip_layers.dst_mip_level = section.level;
			coord.position = { section.dst_x, section.dst_y, 0 };
			coord.size = { section.dst_w, section.dst_h, 1 };

			if (dst->type() == VK_IMAGE_TYPE_3D)
			{
				coord.position.z = section.dst_z;
			}
			else
			{
				mip_layers.dst_layer = static_cast<u8>(section.dst_z);
			}
		};

		for (const auto& section : sections_to_transfer)
		{
			if (!section.src)
			{
				continue;
			}

			const bool typeless = section.src->aspect() != dst_aspect ||
				!formats_are_bitcast_compatible(dst, section.src);

#ifdef RPCS3_UWP
			if (single || !processed_input_images.contains(section.src))
#else
			if (!processed_input_images.contains(section.src))
#endif
			{
				// Avoid inserting unnecessary barrier GENERAL->TRANSFER_SRC->GENERAL in active render targets
				const auto preferred_layout = (section.src->current_layout != VK_IMAGE_LAYOUT_GENERAL) ?
					VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;

				section.src->push_layout(cmd, preferred_layout);
#ifdef RPCS3_UWP
				if (!single)
#endif
					processed_input_images.insert(section.src);
			}

			auto src_image = section.src;
			auto src_x = section.src_x;
			auto src_y = section.src_y;
			auto src_w = section.src_w;
			auto src_h = section.src_h;

			rsx::flags32_t transform = section.xform;
			if (section.xform == rsx::surface_transform::coordinate_transform)
			{
				// Dimensions were given in 'dst' space. Work out the real source coordinates
				const auto src_bpp = vk::get_format_texel_width(section.src->format());
				src_x = (src_x * dst_bpp) / src_bpp;
				src_w = utils::aligned_div<u16>(src_w * dst_bpp, src_bpp);

				transform &= ~(rsx::surface_transform::coordinate_transform);
			}

			if (auto surface = dynamic_cast<vk::render_target*>(section.src))
			{
				surface->transform_samples_to_pixels(src_x, src_w, src_y, src_h);
			}

			if (typeless) [[unlikely]]
			{
#ifdef RPCS3_UWP
				if (section_time.start)
				{
					auto& trace = uwp_rsx::scanout.tiles;
					section_time.path = &trace.typeless_us;
					auto& count = (section.src->aspect() | dst_aspect) == VK_IMAGE_ASPECT_COLOR_BIT ?
						trace.color_regions : trace.depth_regions;
					count.fetch_add(1, std::memory_order_relaxed);
				}
#endif
				const auto src_bpp = vk::get_format_texel_width(section.src->format());
				const u16 convert_w = u16(src_w * src_bpp) / dst_bpp;
				const u16 convert_x = u16(src_x * src_bpp) / dst_bpp;

				if (convert_w == section.dst_w && src_h == section.dst_h &&
					transform == rsx::surface_transform::identity)
				{
					// Optimization to avoid double transfer
					coord3i dst_rect;
					rsx::image_copy_subresource_layers mip_layers;
					configure_subresource(section, dst_rect, mip_layers);

					const auto src_rect = coord3i{{ src_x, src_y, 0 }, { src_w, src_h, 1 }};
					vk::copy_image_typeless(cmd, section.src, dst, src_rect, dst_rect, mip_layers);
					continue;
				}

				src_image = vk::get_typeless_helper(dst->format(), dst->format_class(), convert_x + convert_w, src_y + src_h);
				src_image->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

				const areai src_rect = coordi{{ src_x, src_y }, { src_w, src_h }};
				const areai dst_rect = coordi{{ 0, 0 }, { convert_w, src_h }};
				vk::copy_image_typeless(cmd, section.src, src_image, src_rect, dst_rect);
				src_image->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

				src_x = 0;
				src_y = 0;
				src_w = convert_w;
			}

			ensure(src_image->current_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL || src_image->current_layout == VK_IMAGE_LAYOUT_GENERAL);
			ensure(transform == rsx::surface_transform::identity);

			if (src_w == section.dst_w && src_h == section.dst_h) [[likely]]
			{
				const auto copy_rgn = get_output_region(section, src_x, src_y, src_w, src_h, src_image);
				vkCmdCopyImage(cmd, src_image->value, src_image->current_layout, dst->value, dst->current_layout, 1, &copy_rgn);
			}
			else
			{
#ifdef RPCS3_UWP
				if (section_time.path == &uwp_rsx::scanout.tiles.direct_us)
					section_time.path = &uwp_rsx::scanout.tiles.scaled_us;
#endif
				vk::image* _dst = dst;

				if (src_image->info.format != dst->info.format) [[ unlikely ]]
				{
					// Either a bitcast is required or a scale+copy to mipmap level / layer
					const u32 requested_width = dst->width();
					const u32 requested_height = src_y + src_h + section.dst_h; // Accounts for possible typeless ref on the same helper on src
					_dst = vk::get_typeless_helper(src_image->format(), src_image->format_class(), requested_width, requested_height);
					_dst->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
				}

				auto dst_rect = coord3i{ { section.dst_x, section.dst_y, 0 }, { section.dst_w, section.dst_h, 1 } };
				rsx::image_copy_subresource_layers mip_layers{ .dst_mip_level = section.level };

				if (_dst != dst)
				{
					// We place the output after the source to account for the initial typeless-xfer if applicable
					// If src_image == _dst then this is just a write-to-self. Either way, use best-fit placement.
					dst_rect.position.x = 0;
					dst_rect.position.y = src_y + src_h;
					mip_layers = {};
				}
				else if (dst->type() == VK_IMAGE_TYPE_3D)
				{
					dst_rect.position.z = section.dst_z;
				}
				else
				{
					mip_layers.dst_layer = static_cast<u8>(section.dst_z);
				}

				vk::copy_scaled_image(cmd, src_image, _dst,
					coord3i{ { src_x, src_y, 0 }, { src_w, src_h, 1 } },
					dst_rect,
					mip_layers,
					src_image->format() == _dst->format(),
					VK_FILTER_NEAREST);

				if (_dst != dst) [[unlikely]]
				{
					// Casting comes after the scaling!
					const auto copy_rgn = get_output_region(section, dst_rect.position.x, dst_rect.position.y, section.dst_w, section.dst_h, _dst);
					_dst->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
					vkCmdCopyImage(cmd, _dst->value, _dst->current_layout, dst->value, dst->current_layout, 1, &copy_rgn);
				}
			}
		}

#ifdef RPCS3_UWP
		if (single)
		{
			single->pop_layout(cmd);
			return;
		}
#endif
		// Pop unique image layouts here
		for (auto& image : processed_input_images)
		{
			image->pop_layout(cmd);
		}
	}

	VkComponentMapping texture_cache::apply_component_mapping_flags(u32 gcm_format, rsx::component_order flags, const rsx::texture_channel_remap_t& remap_vector) const
	{
		switch (gcm_format)
		{
		case CELL_GCM_TEXTURE_DEPTH24_D8:
		case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
		case CELL_GCM_TEXTURE_DEPTH16:
		case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
			// Dont bother letting this propagate
			return{ VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R };
		default:
			break;
		}

		VkComponentMapping mapping = {};
		switch (flags)
		{
		case rsx::component_order::default_:
		{
			mapping = vk::apply_swizzle_remap(vk::get_component_mapping(gcm_format), remap_vector);
			break;
		}
		case rsx::component_order::native:
		{
			mapping = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
			break;
		}
		case rsx::component_order::swapped_native:
		{
			mapping = { VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B };
			break;
		}
		default:
			break;
		}

		return mapping;
	}

	vk::image* texture_cache::get_template_from_collection_impl(const rsx::simple_array<copy_region_descriptor>& sections_to_transfer) const
	{
		if (sections_to_transfer.size() == 1) [[likely]]
		{
			return sections_to_transfer.front().src;
		}

		vk::image* result = nullptr;
		for (const auto& section : sections_to_transfer)
		{
			if (!section.src)
				continue;

			if (!result)
			{
				result = section.src;
			}
			else
			{
				if (section.src->native_component_map.a != result->native_component_map.a ||
					section.src->native_component_map.r != result->native_component_map.r ||
					section.src->native_component_map.g != result->native_component_map.g ||
					section.src->native_component_map.b != result->native_component_map.b)
				{
					// TODO
					// This requires a far more complex setup as its not always possible to mix and match without compute assistance
					return nullptr;
				}
			}
		}

		return result;
	}

	std::unique_ptr<vk::viewable_image> texture_cache::find_cached_image(VkFormat format, u16 w, u16 h, u16 d, u16 mipmaps, VkImageType type, VkImageCreateFlags create_flags, VkImageUsageFlags usage, VkSharingMode sharing)
	{
		reader_lock lock(m_cached_pool_lock);

		if (!m_cached_images.empty())
		{
			const u64 desired_key = hash_image_properties(format, w, h, d, mipmaps, type, create_flags, sharing);
			lock.upgrade();

			for (auto it = m_cached_images.begin(); it != m_cached_images.end(); ++it)
			{
				if (it->key == desired_key && (it->data->info.usage & usage) == usage)
				{
					auto ret = std::move(it->data);
					m_cached_images.erase(it);
					m_cached_memory_size -= ret->memory->size();
					return ret;
				}
			}
		}

		return {};
	}

	std::unique_ptr<vk::viewable_image> texture_cache::create_temporary_subresource_storage(
		rsx::format_class format_class, VkFormat format,
		u16 width, u16 height, u16 depth, u16 layers, u8 mips,
		VkImageType image_type, VkFlags image_flags, VkFlags usage_flags)
	{
		auto image = find_cached_image(format, width, height, depth, mips, image_type, image_flags, usage_flags, VK_SHARING_MODE_EXCLUSIVE);

		if (!image)
		{
			image = std::make_unique<vk::viewable_image>(*vk::get_current_renderer(), m_memory_types.device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				image_type,
				format,
				width, height, depth, mips, layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
				VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, image_flags | VK_IMAGE_CREATE_ALLOW_NULL_RPCS3,
				VMM_ALLOCATION_POOL_TEXTURE_CACHE, format_class);

			if (!image->value)
			{
				// OOM, bail
				return nullptr;
			}
#ifdef RPCS3_UWP
			auto& trace = uwp_rsx::scanout.tiles;
			if (trace.lbp3()) trace.allocated.fetch_add(1, std::memory_order_relaxed);
#endif
		}

		return image;
	}

	void texture_cache::dispose_reusable_image(std::unique_ptr<vk::viewable_image>& image)
	{
		auto disposable = vk::disposable_t::make(new cached_image_reference_t(this, image));
		vk::get_resource_manager()->dispose(disposable);
	}

#ifdef RPCS3_UWP
	// Batch the transitions of independent 2D color images in each
	// direction. All validation precedes recording, so any unsupported
	// image or uncertain coverage can still use the normal copy path.
	template<class Region>
	static bool copy_native_color(vk::command_buffer& cmd, vk::image* dst, const Region* sections, u32 count = 1)
	{
		using plan = uwp_rsx::color_snapshot;
		if (!sections || !cmd.is_recording() ||
			(dst->current_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && dst->current_layout != VK_IMAGE_LAYOUT_UNDEFINED) ||
			dst->type() != VK_IMAGE_TYPE_2D || dst->layers() != 1 || dst->mipmaps() != 1 || dst->samples() != 1 ||
			!(dst->info.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
			(dst->current_queue_family != VK_QUEUE_FAMILY_IGNORED && dst->current_queue_family != cmd.get_queue_family()) ||
			!plan::covers(dst->width(), dst->height(), sections, count)) return false;

		if (dst->format() != VK_FORMAT_B8G8R8A8_UNORM && dst->format() != VK_FORMAT_R8G8B8A8_UNORM &&
			dst->format() != VK_FORMAT_R16G16B16A16_SFLOAT && dst->format() != VK_FORMAT_R32_SFLOAT) return false;

		std::array<vk::image*, plan::limit> sources;
		u32 used = 0;
		for (u32 i = 0; i < count; ++i)
		{
			const auto& section = sections[i];
			const auto src = section.src;
			if (!src || src == dst || src->value == dst->value ||
				(src->current_layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
				 src->current_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ||
				src->format() != dst->format() || src->aspect() != VK_IMAGE_ASPECT_COLOR_BIT ||
				src->type() != VK_IMAGE_TYPE_2D || src->layers() != 1 || src->mipmaps() != 1 || src->samples() != 1 ||
				!(src->info.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
				(src->current_queue_family != VK_QUEUE_FAMILY_IGNORED && src->current_queue_family != cmd.get_queue_family()) ||
				u32{section.src_x} + section.src_w > src->width() || u32{section.src_y} + section.src_h > src->height() ||
				(section.xform != rsx::surface_transform::identity && section.xform != rsx::surface_transform::coordinate_transform) ||
				!formats_are_bitcast_compatible(dst, src)) return false;

			if (const auto surface = dynamic_cast<vk::render_target*>(src))
			{
				if (surface->get_spp() != 1) return false;
				auto x = section.src_x, y = section.src_y, w = section.src_w, h = section.src_h;
				surface->transform_samples_to_pixels(x, w, y, h);
				if (x != section.src_x || y != section.src_y || w != section.src_w || h != section.src_h) return false;
			}
			u32 j = 0;
			while (j < used && sources[j] != src)
			{
				if (sources[j]->value == src->value) return false;
				++j;
			}
			if (j == used) sources[used++] = src;
		}

		auto& trace = uwp_rsx::scanout.tiles;
		temporary_section_timer section_time{trace.sections_us};
		if (section_time.start)
		{
			section_time.record(count, count == 1 ? trace.native_us : trace.direct_us);
			if (count > 1)
			{
				trace.batched_calls.fetch_add(1, std::memory_order_relaxed);
				trace.saved_commands.fetch_add(count - used, std::memory_order_relaxed);
			}
		}
		if (vk::is_renderpass_open(cmd)) vk::end_renderpass(cmd);
		constexpr VkPipelineStageFlags shaders = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		constexpr VkAccessFlags read = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
		VkPipelineStageFlags stages = shaders;
		std::array<VkImageMemoryBarrier, plan::limit + 1> barriers;
		VkImageMemoryBarrier base{};
		base.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		base.srcQueueFamilyIndex = base.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		base.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		for (u32 i = 0; i < used; ++i)
		{
			auto& b = barriers[i];
			b = base;
			b.image = sources[i]->value;
			b.oldLayout = sources[i]->current_layout;
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			const bool attachment = b.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			if (attachment) stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			b.srcAccessMask = attachment ? VkAccessFlags{VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT} : read;
			b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		}
		auto& output = barriers[used];
		output = base;
		output.image = dst->value;
		output.oldLayout = dst->current_layout;
		output.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		output.srcAccessMask = dst->current_layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : read;
		output.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, used + 1, barriers.data());

		std::array<VkImageCopy, plan::limit> regions;
		for (u32 i = 0; i < used; ++i)
		{
			const auto src = sources[i];
			u32 n = 0;
			for (u32 j = 0; j < count; ++j)
			{
				const auto& s = sections[j];
				if (s.src != src) continue;
				regions[n++] = VkImageCopy{
					.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
					.srcOffset = {s.src_x, s.src_y, 0},
					.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
					.dstOffset = {s.dst_x, s.dst_y, 0},
					.extent = {s.src_w, s.src_h, 1}
				};
			}
			auto& b = barriers[i];
			vkCmdCopyImage(cmd, src->value, b.newLayout, dst->value, output.newLayout, n, regions.data());
			b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.newLayout = src->current_layout;
			b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			b.dstAccessMask = src->current_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ?
				(VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) : read;
		}
		output.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		output.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		output.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		output.dstAccessMask = read;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, stages, 0, 0, nullptr, 0, nullptr, used + 1, barriers.data());
		dst->current_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		return true;
	}
#endif

	vk::image_view* texture_cache::create_temporary_subresource_view_impl(
		vk::command_buffer& cmd, vk::image* source, VkImageType image_type, VkImageViewType view_type,
		u32 gcm_format, u16 w, u16 h, u16 d, u8 mips,
		const rsx::texture_channel_remap_t& remap_vector,
		const copy_region_descriptor* copy)
	{
		const VkImageCreateFlags image_flags = (view_type == VK_IMAGE_VIEW_TYPE_CUBE) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
		const VkImageUsageFlags usage_flags = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		const VkFormat dst_format = vk::get_compatible_sampler_format(m_formats_support, gcm_format);
		const u16 layers = (view_type == VK_IMAGE_VIEW_TYPE_CUBE) ? 6 : 1;

		// Provision
#ifdef RPCS3_UWP
		auto& trace = uwp_rsx::scanout.tiles;
		const auto started = trace.lbp3() ? get_system_time() : 0;
		// Only complete single-layer copies overwrite retired storage.
		// Leave all composites, conversions and partial regions alone.
		const bool recycle = started && cmd.uwp_recording_id && cmd.is_recording() && copy && source && copy->src == source &&
			image_type == VK_IMAGE_TYPE_2D && view_type == VK_IMAGE_VIEW_TYPE_2D && d == 1 && mips == 1 &&
			!copy->level && !copy->dst_x && !copy->dst_y && !copy->dst_z &&
			copy->dst_w == w && copy->dst_h == h && w && h && w <= 2048 && h <= 2048 &&
			source->info.format == dst_format && source->info.samples == VK_SAMPLE_COUNT_1_BIT &&
			source->aspect() == VK_IMAGE_ASPECT_COLOR_BIT;
		std::unique_ptr<vk::viewable_image> image;
		if (recycle)
		{
			m_uwp_temporary_views.begin(cmd.uwp_recording_id,
				[this](vk::image_view* old) { release_temporary_subresource(old); });
			const auto match = [&](vk::image_view* old)
			{
				const auto dst = old->image();
				const auto& a = source->native_component_map;
				const auto& b = dst->native_component_map;
				return dst != source && dst->current_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
					(dst->current_queue_family == VK_QUEUE_FAMILY_IGNORED || dst->current_queue_family == cmd.get_queue_family()) &&
					dst->info.imageType == image_type && dst->format() == dst_format && dst->format_class() == rsx::classify_format(gcm_format) &&
					dst->width() == w && dst->height() == h && dst->depth() == 1 && dst->layers() == 1 && dst->mipmaps() == 1 &&
					dst->info.samples == VK_SAMPLE_COUNT_1_BIT && (dst->info.usage & usage_flags) == usage_flags &&
					a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
			};
			if (const auto old = m_uwp_temporary_views.take(match))
			{
				image.reset(static_cast<vk::viewable_image*>(old->image()));
				trace.recycled.fetch_add(1, std::memory_order_relaxed);
			}
		}

		if (!image)
			image = create_temporary_subresource_storage(rsx::classify_format(gcm_format), dst_format, w, h, d, layers, mips, image_type, image_flags, usage_flags);
#else
		auto image = create_temporary_subresource_storage(rsx::classify_format(gcm_format), dst_format, w, h, d, layers, mips, image_type, image_flags, usage_flags);
#endif

		// OOM?
		if (!image)
		{
			return nullptr;
		}

		// This method is almost exclusively used to work on framebuffer resources
		// Keep the original swizzle layout unless there is data format conversion
		VkComponentMapping view_swizzle;
		if (!source || dst_format != source->info.format)
		{
			// This is a data cast operation
			// Use native mapping for the new type
			// TODO: Also simulate the readback+reupload step (very tricky)
			const auto remap = get_component_mapping(gcm_format);
			view_swizzle = { remap[1], remap[2], remap[3], remap[0] };
		}
		else
		{
			view_swizzle = source->native_component_map;
		}

		image->set_debug_name(fmt::format("Temp view, fmt=0x%x", gcm_format));
		image->set_native_component_layout(view_swizzle);
		auto view = image->get_view(remap_vector);
#ifdef RPCS3_UWP
		if (started)
		{
			if (recycle && image->memory->size() <= (8u << 20)) m_uwp_temporary_views.watch(view);
			const auto end = get_system_time();
			if (end > started) trace.provision_us.fetch_add(end - started, std::memory_order_relaxed);
		}
#endif

#ifdef RPCS3_UWP
		if (copy && !(started && copy_native_color(cmd, image.get(), copy)))
#else
		if (copy)
#endif
		{
			rsx::simple_array<copy_region_descriptor> region = { *copy };
			vk::change_image_layout(cmd, image.get(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			copy_transfer_regions_impl(cmd, image.get(), region);
			vk::change_image_layout(cmd, image.get(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		}

		// TODO: Floating reference. We can do better with some restructuring.
		image.release();
		return view;
	}

	vk::image_view* texture_cache::create_temporary_subresource_view(vk::command_buffer& cmd, const deferred_subresource& desc)
	{
		ensure(desc.sections_to_copy.size() == 1);
		const auto& section = desc.sections_to_copy.front();
		return create_temporary_subresource_view_impl(cmd, section.src, section.src->info.imageType, VK_IMAGE_VIEW_TYPE_2D,
			desc.gcm_format, desc.width, desc.height, 1, 1, desc.remap, &section);
	}

	vk::image_view* texture_cache::generate_cubemap_from_images(vk::command_buffer& cmd, const deferred_subresource& desc)
	{
		const auto& sections_to_copy = desc.sections_to_copy;
		auto _template = get_template_from_collection_impl(sections_to_copy);
		const u8 mip_count = desc.exact_mip_count();
		auto result = create_temporary_subresource_view_impl(cmd, _template, VK_IMAGE_TYPE_2D,
			VK_IMAGE_VIEW_TYPE_CUBE, desc.gcm_format, desc.width, desc.height, 1, mip_count, desc.remap);

		if (!result)
		{
			// Failed to create temporary object, bail
			return nullptr;
		}

		const auto image = result->image();
		VkImageAspectFlags dst_aspect = vk::get_aspect_flags(result->info.format);
		VkImageSubresourceRange dst_range = { dst_aspect, 0, mip_count, 0, 6 };
		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_range);

		if (desc.force_bg_load)
		{
			// The memory load covers the whole image, no need to clear it first
			initialize_subresource_from_memory(cmd, image, desc, rsx::texture_dimension_extended::texture_dimension_cubemap);
		}
		else if (!(dst_aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
		{
			VkClearColorValue clear = {};
			vkCmdClearColorImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
		}
		else
		{
			VkClearDepthStencilValue clear = { 1.f, 0 };
			vkCmdClearDepthStencilImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
		}

		vk::insert_image_memory_barrier(
			cmd,
			image->handle(),
			image->current_layout, image->current_layout,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
			dst_range);

		copy_transfer_regions_impl(cmd, image, sections_to_copy);

		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dst_range);
		return result;
	}

	vk::image_view* texture_cache::generate_3d_from_2d_images(vk::command_buffer& cmd, const deferred_subresource& desc)
	{
		const auto& sections_to_copy = desc.sections_to_copy;
		auto _template = get_template_from_collection_impl(sections_to_copy);
		const u8 mip_count = desc.exact_mip_count();
		auto result = create_temporary_subresource_view_impl(cmd, _template, VK_IMAGE_TYPE_3D,
			VK_IMAGE_VIEW_TYPE_3D, desc.gcm_format, desc.width, desc.height, desc.depth, mip_count, desc.remap);

		if (!result)
		{
			// Failed to create temporary object, bail
			return nullptr;
		}

		const auto image = result->image();
		VkImageAspectFlags dst_aspect = vk::get_aspect_flags(result->info.format);
		VkImageSubresourceRange dst_range = { dst_aspect, 0, mip_count, 0, 1 };
		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_range);

		if (desc.force_bg_load)
		{
			// The memory load covers the whole image, no need to clear it first
			initialize_subresource_from_memory(cmd, image, desc, rsx::texture_dimension_extended::texture_dimension_3d);
		}
		else if (!(dst_aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
		{
			VkClearColorValue clear = {};
			vkCmdClearColorImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
		}
		else
		{
			VkClearDepthStencilValue clear = { 1.f, 0 };
			vkCmdClearDepthStencilImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
		}

		vk::insert_image_memory_barrier(
			cmd,
			image->handle(),
			image->current_layout, image->current_layout,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
			dst_range);

		copy_transfer_regions_impl(cmd, image, sections_to_copy);

		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dst_range);
		return result;
	}

	vk::image_view* texture_cache::generate_atlas_from_images(vk::command_buffer& cmd, const deferred_subresource& desc)
	{
		const auto& sections_to_copy = desc.sections_to_copy;
		auto _template = get_template_from_collection_impl(sections_to_copy);
		auto result = create_temporary_subresource_view_impl(cmd, _template, VK_IMAGE_TYPE_2D,
			VK_IMAGE_VIEW_TYPE_2D, desc.gcm_format, desc.width, desc.height, 1, 1, desc.remap);

		if (!result)
		{
			// Failed to create temporary object, bail
			return nullptr;
		}

		const auto image = result->image();
		VkImageAspectFlags dst_aspect = vk::get_aspect_flags(result->info.format);
		VkImageSubresourceRange dst_range = { dst_aspect, 0, 1, 0, 1 };
#ifdef RPCS3_UWP
		// An exactly covered native atlas needs neither
		// a preliminary clear nor a transfer-to-transfer dependency.
		if (uwp_rsx::scanout.tiles.lbp3() && !desc.force_bg_load &&
			copy_native_color(cmd, image, sections_to_copy.data(), sections_to_copy.size())) return result;
#endif
		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_range);

		if (desc.force_bg_load)
		{
			// The memory load covers the whole image, no need to clear it first
			initialize_subresource_from_memory(cmd, image, desc, rsx::texture_dimension_extended::texture_dimension_2d);
		}
		else if (sections_to_copy[0].dst_w != desc.width || sections_to_copy[0].dst_h != desc.height)
		{
			if (!(dst_aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
			{
				VkClearColorValue clear = {};
				vkCmdClearColorImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
			}
			else
			{
				VkClearDepthStencilValue clear = { 1.f, 0 };
				vkCmdClearDepthStencilImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
			}
		}

		vk::insert_image_memory_barrier(
			cmd,
			image->handle(),
			image->current_layout, image->current_layout,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
			dst_range);

		copy_transfer_regions_impl(cmd, image, sections_to_copy);

		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dst_range);
		return result;
	}

	vk::image_view* texture_cache::generate_2d_mipmaps_from_images(vk::command_buffer& cmd, const deferred_subresource& desc)
	{
		const auto& sections_to_copy = desc.sections_to_copy;
		const auto mipmaps = ::narrow<u8>(sections_to_copy.size());
		auto _template = get_template_from_collection_impl(sections_to_copy);
		auto result = create_temporary_subresource_view_impl(cmd, _template, VK_IMAGE_TYPE_2D,
			VK_IMAGE_VIEW_TYPE_2D, desc.gcm_format, desc.width, desc.height, 1, mipmaps, desc.remap);

		if (!result)
		{
			// Failed to create temporary object, bail
			return nullptr;
		}

		const auto image = result->image();
		VkImageAspectFlags dst_aspect = vk::get_aspect_flags(result->info.format);
		VkImageSubresourceRange dst_range = { dst_aspect, 0, mipmaps, 0, 1 };
		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_range);

		if (desc.force_bg_load)
		{
			// The memory load covers the whole image, no need to clear it first
			initialize_subresource_from_memory(cmd, image, desc, rsx::texture_dimension_extended::texture_dimension_2d);
		}
		else if (!(dst_aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
		{
			VkClearColorValue clear = {};
			vkCmdClearColorImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
		}
		else
		{
			VkClearDepthStencilValue clear = { 1.f, 0 };
			vkCmdClearDepthStencilImage(cmd, image->value, image->current_layout, &clear, 1, &dst_range);
		}

		vk::insert_image_memory_barrier(
			cmd,
			image->handle(),
			image->current_layout, image->current_layout,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
			dst_range);

		copy_transfer_regions_impl(cmd, image, sections_to_copy);

		vk::change_image_layout(cmd, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dst_range);
		return result;
	}

	void texture_cache::release_temporary_subresource(vk::image_view* view)
	{
		auto resource = dynamic_cast<vk::viewable_image*>(view->image());
		ensure(resource);

		auto image = std::unique_ptr<vk::viewable_image>(resource);
		auto disposable = vk::disposable_t::make(new cached_image_reference_t(this, image));
		vk::get_resource_manager()->dispose(disposable);
	}

#ifdef RPCS3_UWP
	// Stage only the uncovered pixels of a native-size, linear 2D atlas.
	// All the regular transfer barriers and live-surface copies still run.
	// Do not retain guest data or a pointer to it beyond this call.
	template<class Desc>
	static bool stage_atlas_background(vk::command_buffer& cmd, vk::image* dst, const Desc& desc,
		const rsx::subresource_layout& part, vk::data_heap& upload)
	{
		if (desc.swizzled || desc.depth != 1 || desc.mipmaps != 1 || desc.bpp != 4 ||
			g_cfg.video.resolution_scale_percent.get() != 100 ||
			part.border || part.layer || part.level || part.depth != 1 ||
			part.width_in_block != desc.width || part.height_in_block != desc.height ||
			part.width_in_texel != desc.width || part.height_in_texel != desc.height ||
			part.pitch_in_block != desc.pitch / 4 || dst->aspect() != VK_IMAGE_ASPECT_COLOR_BIT ||
			dst->width() != desc.width || dst->height() != desc.height ||
			dst->current_layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
			vk::get_format_texel_width(dst->format()) != 4 || vk::is_renderpass_open(cmd)) return false;

		// Match the scalar word size used by upload_texture_subresource.
		bool pairs = false;
		switch (desc.gcm_format)
		{
		case CELL_GCM_TEXTURE_A8R8G8B8:
		case CELL_GCM_TEXTURE_D8R8G8B8:
		case CELL_GCM_TEXTURE_X32_FLOAT:
			break;
		case CELL_GCM_TEXTURE_Y16_X16:
		case CELL_GCM_TEXTURE_Y16_X16_FLOAT:
			pairs = true;
			break;
		default:
			return false;
		}

		const auto [source, length] = part.data.raw();
		uwp_rsx::atlas_background plan;
		if (!source || !length || length > UINT32_MAX || length - 1 > UINT32_MAX - desc.address ||
			!plan.plan(desc.width, desc.height, desc.pitch, length, desc.sections_to_copy) ||
			!upload.can_stage_atlas(plan.bytes)) return false;

		// Only a guaranteed one-to-one copy can cover a gap. In particular
		// reject feedback, typeless, multisample and rescaling operations.
		for (const auto& s : desc.sections_to_copy)
		{
			if (!s.src || s.src == dst || s.level || s.dst_z || s.src_w != s.dst_w || s.src_h != s.dst_h ||
				s.src->samples() != 1 || s.src->aspect() != dst->aspect() ||
				s.src->format() != dst->format() || u32{s.src_x} + s.src_w > s.src->width() ||
				u32{s.src_y} + s.src_h > s.src->height() ||
				(s.xform != rsx::surface_transform::identity && s.xform != rsx::surface_transform::coordinate_transform))
				return false;
		}
		if (!vm::check_addr(desc.address, vm::page_readable, static_cast<u32>(length))) return false;

		const auto [offset, mapped] = upload.alloc_and_map<512, u8>(plan.bytes);
		if (pairs) plan.stage<2>(mapped, static_cast<const u8*>(source), desc.pitch);
		else plan.stage<4>(mapped, static_cast<const u8*>(source), desc.pitch);
		upload.unmap();

		std::array<VkBufferImageCopy, uwp_rsx::atlas_background::limit> regions{};
		for (u32 i = 0; i < plan.count; ++i)
		{
			const auto& r = plan.gaps[i];
			auto& copy = regions[i];
			copy.bufferOffset = offset + r.offset;
			copy.bufferRowLength = r.stride / 4;
			copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			copy.imageOffset = {static_cast<s32>(r.x), static_cast<s32>(r.y), 0};
			copy.imageExtent = {r.w, r.h, 1};
		}
		vkCmdCopyBufferToImage(cmd, upload.heap->value, dst->value, dst->current_layout, plan.count, regions.data());
		if (auto renderer = static_cast<VKGSRender*>(rsx::get_current_render_backend()))
		{
			if (uwp_pacing::active.load(std::memory_order_relaxed))
				renderer->uwp_note_upload(cmd, plan.pixels_bytes, uwp_graphics::scheduler::upload_type::plain);
			renderer->on_guest_texture_read(cmd);
		}
		uwp_rsx::scanout.tiles.saved_bytes.fetch_add(plan.saved, std::memory_order_relaxed);
		return true;
	}
#endif

	void texture_cache::initialize_subresource_from_memory(vk::command_buffer& cmd, vk::image* dst, const deferred_subresource& desc, rsx::texture_dimension_extended type) const
	{
#ifdef RPCS3_UWP
		temporary_section_timer background_time{uwp_rsx::scanout.tiles.background_us};
		if (background_time.start)
			uwp_rsx::scanout.tiles.backgrounds.fetch_add(1, std::memory_order_relaxed);
#endif
		const auto subresources_layout = rsx::get_subresources_layout(desc, type);
#ifdef RPCS3_UWP
		auto& trace = uwp_rsx::scanout.tiles;
		if (trace.lbp3() && desc.force_bg_load && desc.op == rsx::deferred_request_command::atlas_gather &&
			type == rsx::texture_dimension_extended::texture_dimension_2d)
		{
			if (m_texture_upload_heap && subresources_layout.size() == 1 &&
				stage_atlas_background(cmd, dst, desc, subresources_layout.front(), *m_texture_upload_heap))
			{
				trace.partial_loads.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			trace.full_loads.fetch_add(1, std::memory_order_relaxed);
		}
#endif
		const u16 layer_count = (type == rsx::texture_dimension_extended::texture_dimension_cubemap) ? 6 : 1;
		vk::upload_image(cmd, dst, subresources_layout, desc.gcm_format, desc.swizzled, layer_count,
			dst->aspect(), *vk::get_upload_heap(), desc.pitch, vk::upload_contents_inline);
	}

	void texture_cache::update_image_contents(vk::command_buffer& cmd, vk::image_view* dst_view, const deferred_subresource& desc)
	{
		auto dst = dst_view->image();
#ifdef RPCS3_UWP
		if (uwp_rsx::scanout.tiles.lbp3() && dst->current_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
			copy_native_color(cmd, dst, desc.sections_to_copy.data(), desc.sections_to_copy.size())) return;
#endif
		dst->push_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		copy_transfer_regions_impl(cmd, dst, desc.sections_to_copy);
		dst->pop_layout(cmd);
	}

	cached_texture_section* texture_cache::create_new_texture(vk::command_buffer& cmd, const utils::address_range32& rsx_range, u16 width, u16 height, u16 depth, u16 mipmaps, u32 pitch,
		u32 gcm_format, rsx::texture_upload_context context, rsx::texture_dimension_extended type, bool swizzled, rsx::component_order swizzle_flags, rsx::flags32_t flags)
	{
		const auto section_depth = depth;

		// Define desirable attributes based on type
		VkImageType image_type;
		VkImageUsageFlags usage_flags = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		u8 layer = 0;

		switch (type)
		{
		case rsx::texture_dimension_extended::texture_dimension_1d:
			image_type = VK_IMAGE_TYPE_1D;
			height = 1;
			depth = 1;
			layer = 1;
			break;
		case rsx::texture_dimension_extended::texture_dimension_2d:
			image_type = VK_IMAGE_TYPE_2D;
			depth = 1;
			layer = 1;
			break;
		case rsx::texture_dimension_extended::texture_dimension_cubemap:
			image_type = VK_IMAGE_TYPE_2D;
			depth = 1;
			layer = 6;
			break;
		case rsx::texture_dimension_extended::texture_dimension_3d:
			image_type = VK_IMAGE_TYPE_3D;
			layer = 1;
			break;
		default:
			fmt::throw_exception("Unreachable");
		}

		// Check what actually exists at that address
		const rsx::image_section_attributes_t search_desc = { .gcm_format = gcm_format, .width = width, .height = height, .depth = section_depth, .mipmaps = mipmaps };
		const bool allow_dirty = (context != rsx::texture_upload_context::framebuffer_storage);
		cached_texture_section& region = *find_cached_texture(rsx_range, search_desc, true, true, allow_dirty);
		ensure(!region.is_locked());
#ifdef RPCS3_UWP
		// Capture the old section before async uploads can replace its image
		// and before set_dirty(false) clears evidence of a guest rewrite.
		bool reused_image = false;
		const bool rewritten = region.exists() && region.is_dirty() &&
			region.get_context() == rsx::texture_upload_context::shader_read && region.matches(rsx_range);
#endif

		vk::viewable_image* image = nullptr;
		if (region.exists())
		{
			image = dynamic_cast<vk::viewable_image*>(region.get_raw_texture());
			bool reusable = true;

			if (flags & texture_create_flags::do_not_reuse)
			{
				reusable = false;
			}
			else if (flags & texture_create_flags::shareable)
			{
				reusable = (image && image->sharing_mode() == VK_SHARING_MODE_CONCURRENT);
			}

			if (!reusable || !image || region.get_image_type() != type || image->depth() != depth) // TODO
			{
				// Incompatible view/type
				region.destroy();
				image = nullptr;
			}
			else
			{
				ensure(region.is_managed());

				// Reuse
#ifdef RPCS3_UWP
				reused_image = true;
#endif
				region.set_rsx_pitch(pitch);

				if (flags & texture_create_flags::initialize_image_contents)
				{
					// Wipe memory
					image->change_layout(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

					VkImageSubresourceRange range{ image->aspect(), 0, image->mipmaps(), 0, image->layers() };
					if (image->aspect() & VK_IMAGE_ASPECT_COLOR_BIT)
					{
						VkClearColorValue color = { {0.f, 0.f, 0.f, 1.f} };
						vkCmdClearColorImage(cmd, image->value, image->current_layout, &color, 1, &range);
					}
					else
					{
						VkClearDepthStencilValue clear{ 1.f, 255 };
						vkCmdClearDepthStencilImage(cmd, image->value, image->current_layout, &clear, 1, &range);
					}

					vk::insert_image_memory_barrier(
						cmd,
						image->handle(),
						image->current_layout, image->current_layout,
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
						VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
						range);
				}
			}
		}

		if (!image)
		{
			const bool is_cubemap = type == rsx::texture_dimension_extended::texture_dimension_cubemap;
			const VkFormat vk_format = get_compatible_sampler_format(m_formats_support, gcm_format);
			VkImageCreateFlags create_flags = is_cubemap ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
			VkSharingMode sharing_mode = (flags & texture_create_flags::shareable) ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
			rsx::simple_array<VkFormat> mutable_format_list;

			if (flags & texture_create_flags::mutable_format)
			{
				const VkFormat snorm_fmt = get_compatible_snorm_format(vk_format);
				const VkFormat srgb_fmt = get_compatible_srgb_format(vk_format);

				if (snorm_fmt != VK_FORMAT_UNDEFINED)
				{
					mutable_format_list.push_back(snorm_fmt);
				}

				if (srgb_fmt != VK_FORMAT_UNDEFINED)
				{
					mutable_format_list.push_back(srgb_fmt);
				}

				if (!mutable_format_list.empty())
				{
					create_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
					mutable_format_list.push_back(vk_format);
				}
			}

			if (auto found = find_cached_image(vk_format, width, height, depth, mipmaps, image_type, create_flags, usage_flags, sharing_mode))
			{
				image = found.release();
#ifdef RPCS3_UWP
				reused_image = true;
#endif
			}
			else
			{
				if (sharing_mode == VK_SHARING_MODE_CONCURRENT)
				{
					create_flags |= VK_IMAGE_CREATE_SHAREABLE_RPCS3;
				}

				VkFormatEx create_format = vk_format;
				if (!mutable_format_list.empty())
				{
					create_format.pViewFormats = mutable_format_list.data();
					create_format.viewFormatCount = mutable_format_list.size();
				}

				image = new vk::viewable_image(*m_device,
					m_memory_types.device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
					image_type, create_format,
					width, height, depth, mipmaps, layer, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
					VK_IMAGE_TILING_OPTIMAL, usage_flags, create_flags,
					VMM_ALLOCATION_POOL_TEXTURE_CACHE, rsx::classify_format(gcm_format));
			}

			// New section, we must prepare it
			region.reset(rsx_range);
			region.set_gcm_format(gcm_format);
			region.set_image_type(type);
			region.create(width, height, section_depth, mipmaps, image, pitch, true, gcm_format);
		}

		region.set_view_flags(swizzle_flags);
		region.set_context(context);
		region.set_swizzled(swizzled);
		region.set_dirty(false);

		const auto mapping = apply_component_mapping_flags(gcm_format, swizzle_flags, rsx::default_remap_vector);
#ifdef RPCS3_UWP
		auto& trace = uwp_rsx::scanout.tiles;
		const bool lbp3 = trace.lbp3();
		if (reused_image && (lbp3 || uwp_reflections.materials_enabled()))
		{
			// The Vulkan view key contains the requested remap and aspect,
			// but omits the image's native channels. Changing these on reuse
			// must retire old views or a mask may sample a stale channel.
			const auto& old = image->native_component_map;
			if (old.r != mapping.r || old.g != mapping.g || old.b != mapping.b || old.a != mapping.a)
			{
				image->set_native_component_layout(mapping);
				if (lbp3) trace.remapped.fetch_add(1, std::memory_order_relaxed);
			}
		}
		else
#endif
		{
			image->native_component_map = mapping;
		}

		// Its not necessary to lock blit dst textures as they are just reused as necessary
		switch (context)
		{
		case rsx::texture_upload_context::shader_read:
		case rsx::texture_upload_context::blit_engine_src:
		{
#ifdef RPCS3_UWP
			const bool sampled_2d = context == rsx::texture_upload_context::shader_read &&
				type == rsx::texture_dimension_extended::texture_dimension_2d && image->aspect() == VK_IMAGE_ASPECT_COLOR_BIT;
			const bool mask = gcm_format == CELL_GCM_TEXTURE_B8 || gcm_format == CELL_GCM_TEXTURE_G8B8;
			using guard = uwp_rsx::texture_upload_watch;
			auto hint = guard::classify(sampled_2d, mipmaps, width, height, rsx_range.length(), mask, rewritten);
			if (lbp3 && hint == guard::reason::ordinary &&
				uwp_rsx::watch_mask(sampled_2d, mask, width, height, mipmaps, rsx_range.length()))
			{
				hint = guard::reason::mask;
				trace.protected_masks.fetch_add(1, std::memory_order_relaxed);
			}
			const guard watch(hint);
#endif
			region.protect(utils::protection::ro);
			read_only_range = region.get_min_max(read_only_range, rsx::section_bounds::locked_range);
			break;
		}
		case rsx::texture_upload_context::blit_engine_dst:
			region.set_unpack_swap_bytes(true);
			no_access_range = region.get_min_max(no_access_range, rsx::section_bounds::locked_range);
			break;
		case rsx::texture_upload_context::dma:
		case rsx::texture_upload_context::framebuffer_storage:
			// Should not be initialized with this method
		default:
			fmt::throw_exception("Unexpected upload context 0x%x", u32(context));
		}

		update_cache_tag();
		return &region;
	}

	cached_texture_section* texture_cache::create_nul_section(
		vk::command_buffer& /*cmd*/,
		const utils::address_range32& rsx_range,
		const rsx::image_section_attributes_t& attrs,
		const rsx::GCM_tile_reference& tile,
		bool memory_load)
	{
		auto& region = *find_cached_texture(rsx_range, { .gcm_format = RSX_GCM_FORMAT_IGNORED }, true, false, false);
		ensure(!region.is_locked());

		// Prepare section
		region.reset(rsx_range);
		region.create_dma_only(attrs.width, attrs.height, attrs.pitch);
		region.set_dirty(false);
		region.set_unpack_swap_bytes(true);

		if (memory_load && !tile) // Memory load on DMA tiles will always happen during the actual copy command
		{
			vk::map_dma(rsx_range.start, rsx_range.length());
			vk::load_dma(rsx_range.start, rsx_range.length());
		}

		no_access_range = region.get_min_max(no_access_range, rsx::section_bounds::locked_range);
		update_cache_tag();
		return &region;
	}

	cached_texture_section* texture_cache::upload_image_from_cpu(vk::command_buffer& cmd, const utils::address_range32& rsx_range, u16 width, u16 height, u16 depth, u16 mipmaps, u32 pitch, u32 gcm_format,
		rsx::texture_upload_context context, const std::vector<rsx::subresource_layout>& subresource_layout, rsx::texture_dimension_extended type, bool swizzled)
	{
		if (context != rsx::texture_upload_context::shader_read)
		{
			if (vk::is_renderpass_open(cmd))
			{
				vk::end_renderpass(cmd);
			}
		}

		const bool upload_async = rsx::get_current_renderer()->get_backend_config().supports_asynchronous_compute;
		rsx::flags32_t create_flags = 0;

		if (context == rsx::texture_upload_context::shader_read &&
			!g_cfg.video.disable_hardware_texel_remapping)
		{
			create_flags |= texture_create_flags::mutable_format;
		}

		if (upload_async && ensure(g_fxo->try_get<AsyncTaskScheduler>())->is_host_mode())
		{
			create_flags |= texture_create_flags::do_not_reuse;
			if (m_device->get_graphics_queue() != m_device->get_transfer_queue())
			{
				create_flags |= texture_create_flags::shareable;
			}
		}

		auto section = create_new_texture(cmd, rsx_range, width, height, depth, mipmaps, pitch, gcm_format, context, type, swizzled,
			rsx::component_order::default_, create_flags);

		auto image = section->get_raw_texture();
		image->set_debug_name(fmt::format("Raw Texture @0x%x", rsx_range.start));

		vk::enter_uninterruptible();

		bool input_swizzled = swizzled;
		if (context == rsx::texture_upload_context::blit_engine_src)
		{
			// Swizzling is ignored for blit engine copy and emulated using remapping
			input_swizzled = false;
		}

		rsx::flags32_t upload_command_flags = initialize_image_layout | upload_contents_inline;
		if (context == rsx::texture_upload_context::shader_read && upload_async)
		{
			upload_command_flags |= upload_contents_async;
		}

		std::vector<rsx::subresource_layout> tmp;
		auto p_subresource_layout = &subresource_layout;
		u32 heap_align = upload_heap_align_default;

		if (auto tiled_region = rsx::get_current_renderer()->get_tiled_memory_region(rsx_range);
			context == rsx::texture_upload_context::blit_engine_src && tiled_region)
		{
			if (mipmaps > 1)
			{
				// This really shouldn't happen on framebuffer tiled memory
				rsx_log.error("Tiled decode of mipmapped textures is not supported.");
#ifdef RPCS3_UWP
				uwp_rsx::scanout.tiles.decode(height, true);
#endif
			}
			else
			{
				const auto bpp = rsx::get_format_block_size_in_bytes(gcm_format);
				const auto [scratch_buf, linear_data_scratch_offset] = vk::detile_memory_block(cmd, tiled_region, rsx_range, width, height, bpp);
#ifdef RPCS3_UWP
				uwp_rsx::scanout.tiles.decode(height, false);
#endif

				auto subres = subresource_layout.front();
				// FIXME: !!EVIL!!
				subres.data = { scratch_buf, linear_data_scratch_offset };
				subres.pitch_in_block = width;
				upload_command_flags |= source_is_gpu_resident;
				heap_align = width * bpp;

				tmp.push_back(std::move(subres));
				p_subresource_layout = &tmp;
			}
		}

		const u16 layer_count = (type == rsx::texture_dimension_extended::texture_dimension_cubemap) ? 6 : 1;
		vk::upload_image(cmd, image, *p_subresource_layout, gcm_format, input_swizzled, layer_count, image->aspect(),
			*m_texture_upload_heap, heap_align, upload_command_flags);

		vk::leave_uninterruptible();

		if (context != rsx::texture_upload_context::shader_read)
		{
			// Insert appropriate barrier depending on use. Shader read resources should be lazy-initialized before consuming.
			// TODO: All texture resources should be initialized on use, this is wasteful

			VkImageLayout preferred_layout;
			switch (context)
			{
			default:
				preferred_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				break;
			case rsx::texture_upload_context::blit_engine_dst:
				preferred_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				break;
			case rsx::texture_upload_context::blit_engine_src:
				preferred_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				break;
			}

			if (preferred_layout != image->current_layout)
			{
				image->change_layout(cmd, preferred_layout);
			}
			else
			{
				// Insert ordering barrier
				ensure(preferred_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
				insert_image_memory_barrier(cmd, image->value, image->current_layout, preferred_layout,
					VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
					{ image->aspect(), 0, image->mipmaps(), 0, image->layers() });
			}
		}

		section->last_write_tag = rsx::get_shared_tag();
		return section;
	}

	void texture_cache::set_component_order(cached_texture_section& section, u32 gcm_format, rsx::component_order expected_flags)
	{
		if (expected_flags == section.get_view_flags())
			return;

		const VkComponentMapping mapping = apply_component_mapping_flags(gcm_format, expected_flags, rsx::default_remap_vector);
		auto image = static_cast<vk::viewable_image*>(section.get_raw_texture());

		ensure(image);
		image->set_native_component_layout(mapping);

		section.set_view_flags(expected_flags);
	}

	void texture_cache::insert_texture_barrier(vk::command_buffer& cmd, vk::image* tex, bool strong_ordering)
	{
		if (!strong_ordering && tex->current_layout == VK_IMAGE_LAYOUT_GENERAL)
		{
			// A previous barrier already exists, do nothing
			return;
		}

		vk::as_rtt(tex)->texture_barrier(cmd);
	}

	bool texture_cache::render_target_format_is_compatible(vk::image* tex, u32 gcm_format)
	{
		auto vk_format = tex->info.format;
		switch (gcm_format)
		{
		default:
			//TODO
			warn_once("Format incompatibility detected, reporting failure to force data copy (VK_FORMAT=0x%X, GCM_FORMAT=0x%X)", static_cast<u32>(vk_format), gcm_format);
			return false;
#if !defined(__APPLE__) || !defined(ARCH_X64)
		case CELL_GCM_TEXTURE_R5G6B5:
			return (vk_format == VK_FORMAT_R5G6B5_UNORM_PACK16);
#else
		// R5G6B5 is not supported by Metal on non-Apple GPUs
		case CELL_GCM_TEXTURE_R5G6B5:
			return (vk_format == VK_FORMAT_B8G8R8A8_UNORM);
#endif
		case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT:
			return (vk_format == VK_FORMAT_R16G16B16A16_SFLOAT);
		case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT:
			return (vk_format == VK_FORMAT_R32G32B32A32_SFLOAT);
		case CELL_GCM_TEXTURE_X32_FLOAT:
			return (vk_format == VK_FORMAT_R32_SFLOAT);
		case CELL_GCM_TEXTURE_A8R8G8B8:
		case CELL_GCM_TEXTURE_D8R8G8B8:
			return (vk_format == VK_FORMAT_B8G8R8A8_UNORM || vk_format == VK_FORMAT_D24_UNORM_S8_UINT || vk_format == VK_FORMAT_D32_SFLOAT_S8_UINT);
		case CELL_GCM_TEXTURE_B8:
			return (vk_format == VK_FORMAT_R8_UNORM);
		case CELL_GCM_TEXTURE_G8B8:
			return (vk_format == VK_FORMAT_R8G8_UNORM);
		case CELL_GCM_TEXTURE_DEPTH24_D8:
		case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
			return (vk_format == VK_FORMAT_D24_UNORM_S8_UINT || vk_format == VK_FORMAT_D32_SFLOAT_S8_UINT);
		case CELL_GCM_TEXTURE_X16:
		case CELL_GCM_TEXTURE_DEPTH16:
		case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
			return (vk_format == VK_FORMAT_D16_UNORM || vk_format == VK_FORMAT_D32_SFLOAT);
		}
	}

	void texture_cache::prepare_for_dma_transfers(vk::command_buffer& cmd)
	{
		if (!cmd.is_recording())
		{
			cmd.begin();
		}
	}

	void texture_cache::cleanup_after_dma_transfers(vk::command_buffer& cmd)
	{
#ifdef RPCS3_UWP
		if (m_failed_dma_fence || m_device->is_lost()) return;
#endif
		bool occlusion_query_active = !!(cmd.flags & vk::command_buffer::cb_has_open_query);
		if (occlusion_query_active)
		{
			// We really stepped in it
			vk::do_query_cleanup(cmd);
		}

		// End recording
		cmd.end();

		if (cmd.access_hint != vk::command_buffer::access_type_hint::all)
		{
			// Flush any pending async jobs in case of blockers
			// TODO: Context-level manager should handle this logic
			auto async_scheduler = g_fxo->try_get<AsyncTaskScheduler>();
			vk::semaphore* async_sema = nullptr;

			if (async_scheduler && async_scheduler->is_recording())
			{
				if (async_scheduler->is_host_mode())
				{
					async_sema = async_scheduler->get_sema();
				}
				else
				{
					vk::queue_submit_t submit_info{};
					async_scheduler->flush(submit_info, VK_TRUE);
				}
			}

			// Primary access command queue, must restart it after
#ifdef RPCS3_UWP
			auto submit_fence = std::make_unique<vk::fence>(*m_device);
			vk::queue_submit_t submit_info{ m_submit_queue, submit_fence.get() };
#else
			vk::fence submit_fence(*m_device);
			vk::queue_submit_t submit_info{ m_submit_queue, &submit_fence };
#endif

			if (async_sema)
			{
				vk::queue_submit_t submit_info2{};
				submit_info2.queue_signal(*async_sema);
				async_scheduler->flush(submit_info2, VK_TRUE);

				submit_info.wait_on(*async_sema, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
			}

			cmd.submit(submit_info, VK_TRUE);
#ifdef RPCS3_UWP
			const auto status = uwp_rsx::timed_dma(VK_TIMEOUT, [&]
			{
				uwp_rsx::activity waiting(uwp_rsx::dma_waits);
				uwp_diagnostics::at(uwp_diagnostics::lane::draw, uwp_diagnostics::unit::texture, 67, __LINE__ + 1);
				return vk::wait_for_fence(submit_fence.get(), GENERAL_WAIT_TIMEOUT);
			}, [](unsigned n, VkResult result)
			{
				rsx_log.notice("UWP DMA: submit wait %u result=%d", n, static_cast<s32>(result));
			}, [] { return get_system_time(); }, &uwp_dma.submit);
			if (status != VK_SUCCESS)
			{
				m_failed_dma_fence = std::move(submit_fence);
				vk::die_with_error(status, "UWP DMA submit failed. Command buffer not reset.");
				return;
			}
#else
			vk::wait_for_fence(&submit_fence, GENERAL_WAIT_TIMEOUT);
#endif

			cmd.reset();
			cmd.begin();
		}
		else
		{
			// Auxilliary command queue with auto-restart capability
			vk::queue_submit_t submit_info{ m_submit_queue, nullptr };
			cmd.submit(submit_info, VK_TRUE);
		}

		ensure(cmd.flags == 0);

		if (occlusion_query_active)
		{
			ensure(cmd.is_recording());
			cmd.flags |= vk::command_buffer::cb_load_occluson_task;
		}
	}

	void texture_cache::initialize(vk::render_device& device, VkQueue submit_queue, vk::data_heap& upload_heap)
	{
		m_device = &device;
		m_memory_types = device.get_memory_mapping();
		m_formats_support = device.get_formats_support();
		m_submit_queue = submit_queue;
		m_texture_upload_heap = &upload_heap;
	}

	void texture_cache::destroy()
	{
#ifdef RPCS3_UWP
		m_failed_dma_fence.reset();
#endif
		clear();
	}

	bool texture_cache::is_depth_texture(u32 rsx_address, u32 rsx_size)
	{
		reader_lock lock(m_cache_mutex);

		auto& block = m_storage.block_for(rsx_address);

		if (block.get_locked_count() == 0)
			return false;

		for (auto& tex : block)
		{
			if (tex.is_dirty())
				continue;

			if (!tex.overlaps(rsx_address, rsx::section_bounds::full_range))
				continue;

			if ((rsx_address + rsx_size - tex.get_section_base()) <= tex.get_section_size())
			{
				switch (tex.get_format())
				{
				case VK_FORMAT_D16_UNORM:
				case VK_FORMAT_D32_SFLOAT:
				case VK_FORMAT_D32_SFLOAT_S8_UINT:
				case VK_FORMAT_D24_UNORM_S8_UINT:
					return true;
				default:
					return false;
				}
			}
		}

		//Unreachable; silence compiler warning anyway
		return false;
	}

	bool texture_cache::handle_memory_pressure(rsx::problem_severity severity)
	{
		auto any_released = baseclass::handle_memory_pressure(severity);

		// TODO: This can cause invalidation of in-flight resources
		if (severity <= rsx::problem_severity::low || !m_cached_memory_size)
		{
			// Nothing left to do
			return any_released;
		}

		constexpr u64 _1M = 0x100000;
		if (severity <= rsx::problem_severity::moderate && m_cached_memory_size < (64 * _1M))
		{
			// Some memory is consumed by the temporary resources, but no need to panic just yet
			return any_released;
		}

		std::unique_lock lock(m_cache_mutex, std::defer_lock);
		if (!lock.try_lock())
		{
			rsx_log.warning("Unable to remove temporary resources because we're already in the texture cache!");
			return any_released;
		}

		// Nuke temporary resources. They will still be visible to the GPU.
		auto gc = vk::get_resource_manager();
		any_released |= !m_cached_images.empty();
		for (auto& img : m_cached_images)
		{
			gc->dispose(img.data);
		}
		m_cached_images.clear();
		m_cached_memory_size = 0;

#ifdef RPCS3_UWP
		m_uwp_temporary_views.begin(0, [&](vk::image_view* view)
		{
			release_temporary_subresource(view);
			any_released = true;
		});
#endif
		any_released |= !m_temporary_subresource_cache.empty();
		for (auto& e : m_temporary_subresource_cache)
		{
			ensure(e.second.second);
			release_temporary_subresource(e.second.second);
		}
		m_temporary_subresource_cache.clear();

		return any_released;
	}

	void texture_cache::on_frame_end()
	{
		trim_sections();

		if (m_storage.m_unreleased_texture_objects >= m_max_zombie_objects)
		{
			purge_unreleased_sections();
		}

		if (m_cached_images.size() > max_cached_image_pool_size ||
			m_cached_memory_size > 256 * 0x100000)
		{
			std::lock_guard lock(m_cached_pool_lock);

			const auto new_size = m_cached_images.size() / 2;
			for (usz i = new_size; i < m_cached_images.size(); ++i)
			{
				m_cached_memory_size -= m_cached_images[i].data->memory->size();
			}

			m_cached_images.resize(new_size);
		}

		baseclass::on_frame_end();
		reset_frame_statistics();
	}

	vk::viewable_image* texture_cache::upload_image_simple(vk::command_buffer& cmd, VkFormat format, u32 address, u32 width, u32 height, u32 pitch)
	{
		bool linear_format_supported = false;

		switch (format)
		{
		case VK_FORMAT_B8G8R8A8_UNORM:
			linear_format_supported = m_formats_support.bgra8_linear;
			break;
		case VK_FORMAT_R8G8B8A8_UNORM:
			linear_format_supported = m_formats_support.argb8_linear;
			break;
		default:
			rsx_log.error("Unsupported VkFormat 0x%x", static_cast<u32>(format));
			return nullptr;
		}

		if (!linear_format_supported)
		{
			return nullptr;
		}

		// Uploads a linear memory range as a BGRA8 texture
		auto image = std::make_unique<vk::viewable_image>(*m_device, m_memory_types.host_visible_coherent,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
			VK_IMAGE_TYPE_2D,
			format,
			width, height, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_LAYOUT_PREINITIALIZED,
			VK_IMAGE_TILING_LINEAR, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0,
			VMM_ALLOCATION_POOL_SWAPCHAIN);

		VkImageSubresource subresource{};
		subresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

		VkSubresourceLayout layout{};
		vkGetImageSubresourceLayout(*m_device, image->value, &subresource, &layout);

		VkDeviceSize map_offset = 0;
		VkDeviceSize map_length = layout.rowPitch * height;
#ifdef RPCS3_UWP
		auto& stats = uwp_rsx::scanout;
		if (stats.enabled.load(std::memory_order_relaxed) || stats.tiles.lbp3())
		{
			// Vulkan's first texel may start after the allocation base.
			// The guest pitch and the host row pitch are independent.
			map_offset = layout.offset;
			map_length = stats.map_bytes(width, height, pitch, map_offset,
				layout.rowPitch, layout.size, image->memory->size());
			if (!map_length)
			{
				stats.invalid.fetch_add(1, std::memory_order_relaxed);
				if (stats.tiles.lbp3()) stats.tiles.image_flags.fetch_or(uwp_rsx::tile_trace::bad_layout, std::memory_order_relaxed);
				return nullptr;
			}
			if (map_offset)
			{
				stats.offset_applied.fetch_add(1, std::memory_order_relaxed);
				if (stats.tiles.lbp3()) stats.tiles.image_flags.fetch_or(uwp_rsx::tile_trace::display_offset, std::memory_order_relaxed);
			}
		}
#endif
		void* mem = image->memory->map(map_offset, map_length);

		auto src = vm::_ptr<const char>(address);
		auto dst = static_cast<char*>(mem);

		// TODO: SSE optimization
		for (u32 row = 0; row < height; ++row)
		{
			auto casted_src = reinterpret_cast<const be_t<u32>*>(src + u64{row} * pitch);
			auto casted_dst = reinterpret_cast<u32*>(dst + row * layout.rowPitch);

			for (u32 col = 0; col < width; ++col)
				casted_dst[col] = casted_src[col];
		}

		image->memory->unmap();

		vk::change_image_layout(cmd, image.get(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

		// Fully dispose immediately. These immages aren't really reusable right now.
		auto result = image.get();
		vk::get_resource_manager()->dispose(image);

		return result;
	}

	bool texture_cache::blit(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst, bool interpolate, vk::surface_cache& m_rtts, vk::command_buffer& cmd)
	{
		blitter helper;
		auto reply = upload_scaled_image(src, dst, interpolate, cmd, m_rtts, helper);

		if (reply.succeeded)
		{
			if (reply.dst_range.valid())
			{
				flush_if_cache_miss_likely(cmd, reply.dst_range);
			}

			return true;
		}

		return false;
	}

	u32 texture_cache::get_unreleased_textures_count() const
	{
		return baseclass::get_unreleased_textures_count() + ::size32(m_cached_images);
	}

	u64 texture_cache::get_temporary_memory_in_use() const
	{
		// TODO: Technically incorrect, we should have separate metrics for cached evictable resources (this value) and temporary active resources.
		return m_cached_memory_size;
	}

	bool texture_cache::is_overallocated() const
	{
		const auto total_device_memory = m_device->get_memory_mapping().device_local_total_bytes / 0x100000;
		u64 quota = 0;

		if (total_device_memory >= 2048)
		{
			quota = std::min<u64>(3072, (total_device_memory * 40) / 100);
		}
		else if (total_device_memory >= 1024)
		{
			quota = std::max<u64>(204, (total_device_memory * 30) / 100);
		}
		else if (total_device_memory >= 768)
		{
			quota = 192;
		}
		else
		{
			quota = std::min<u64>(128, total_device_memory / 2);
		}

		quota *= 0x100000;

		if (const u64 texture_cache_pool_usage = vmm_get_application_pool_usage(VMM_ALLOCATION_POOL_TEXTURE_CACHE);
			texture_cache_pool_usage > quota)
		{
			rsx_log.warning("Texture cache is using %lluM of memory which exceeds the allocation quota of %lluM",
				texture_cache_pool_usage, quota);
			return true;
		}

		return false;
	}
}
