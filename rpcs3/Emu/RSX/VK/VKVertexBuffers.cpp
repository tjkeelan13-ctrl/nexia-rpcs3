#include "stdafx.h"
#include "VKGSRender.h"
#include "../Common/BufferUtils.h"
#include "../rsx_methods.h"
#include "vkutils/buffer_object.h"

#include <span>
#ifdef RPCS3_UWP
#include "util/to_endian.hpp"
#include "Emu/Memory/vm.h"
#include <cstring>
#endif

#include "Emu/RSX/NV47/HW/context_accessors.define.h"

namespace vk
{
	std::pair<VkPrimitiveTopology, bool> get_appropriate_topology(rsx::primitive_type mode)
	{
		switch (mode)
		{
		case rsx::primitive_type::lines:
			return { VK_PRIMITIVE_TOPOLOGY_LINE_LIST, false };
		case rsx::primitive_type::line_loop:
			return { VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, true };
		case rsx::primitive_type::line_strip:
			return { VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, false };
		case rsx::primitive_type::points:
			return { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, false };
		case rsx::primitive_type::triangles:
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false };
		case rsx::primitive_type::triangle_strip:
		case rsx::primitive_type::quad_strip:
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false };
		case rsx::primitive_type::triangle_fan:
#if !defined(__APPLE__) && !defined(RPCS3_UWP)
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, false };
#else
			// Expand the actual fan on the CPU. Dozen can otherwise
			// reserve a rewrite of the entire bound index view.
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true };
#endif
		case rsx::primitive_type::quads:
		case rsx::primitive_type::polygon:
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true };
		default:
			fmt::throw_exception("Unsupported primitive topology 0x%x", static_cast<u8>(mode));
		}
	}

	bool is_primitive_native(rsx::primitive_type mode)
	{
		return !get_appropriate_topology(mode).second;
	}

	VkIndexType get_index_type(rsx::index_array_type type)
	{
		switch (type)
		{
		case rsx::index_array_type::u32:
			return VK_INDEX_TYPE_UINT32;
		case rsx::index_array_type::u16:
			return VK_INDEX_TYPE_UINT16;
		}
		fmt::throw_exception("Invalid index array type (%u)", static_cast<u8>(type));
	}
}

namespace
{
#ifdef RPCS3_UWP
	uwp_draw::expansion expansion_for(rsx::context* ctx, rsx::primitive_type primitive)
	{
		using enum uwp_draw::expansion;
		if (primitive == rsx::primitive_type::line_loop) return line_loop;
		if (primitive == rsx::primitive_type::quads) return quads;
		if (primitive == rsx::primitive_type::triangle_fan &&
			!(ctx->program.vertex_program.ctrl & RSX_SHADER_CONTROL_FLAT_SHADING))
			return fan_first;
		return fan_last;
	}
#endif

	std::tuple<u32, std::tuple<VkDeviceSize, VkIndexType>> generate_emulating_index_buffer(
		rsx::context* ctx, u32 vertex_count, vk::data_heap& m_index_buffer_ring_info)
	{
		const auto& clause = REGS(ctx)->current_draw_clause;
		u32 index_count = get_index_count(clause.primitive, vertex_count);
#ifdef RPCS3_UWP
		const bool separate = !clause.is_trivial_instanced_draw && !clause.is_single_draw();
		const rsx::draw_range_t single{0, 0, vertex_count};
		std::span<const rsx::draw_range_t> ranges;
		if (separate)
		{
			const auto& parts = clause.get_subranges();
			ranges = {parts.data(), parts.size()};
			if (clause.primitive == rsx::primitive_type::line_loop)
				index_count = vertex_count + ::size32(parts);
		}
		else if (clause.primitive == rsx::primitive_type::triangle_fan)
		{
			ranges = {&single, 1};
		}
		if (!index_count || index_count > UINT32_MAX / sizeof(u32))
			return {};
#endif
		u32 upload_size = index_count * sizeof(u32);

		VkDeviceSize offset_in_index_buffer = m_index_buffer_ring_info.alloc<256>(upload_size);
		void* buf = m_index_buffer_ring_info.map(offset_in_index_buffer, upload_size);

#ifdef RPCS3_UWP
		if (!ranges.empty())
		{
			// No embedded markers in array draws. For each independent
			// range get_index_count already gives the exact output length.
			index_count = uwp_draw::expand_index_ranges(std::span(static_cast<u32*>(buf), index_count),
				vertex_count, [](u32 i) { return i; }, ranges, expansion_for(ctx, clause.primitive), false, 0).written;
		}
		else
#endif
		{
			g_fxo->get<rsx::dma_manager>().emulate_as_indexed(buf, clause.primitive, vertex_count);
		}

		m_index_buffer_ring_info.unmap();
		return std::make_tuple(
			index_count, std::make_tuple(offset_in_index_buffer, VK_INDEX_TYPE_UINT32));
	}

	struct vertex_input_state
	{
		VkPrimitiveTopology native_primitive_type;
		bool index_rebase;
		u32 min_index;
		u32 max_index;
		u32 vertex_draw_count;
		u32 vertex_index_offset;
		std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info;
	};

	struct draw_command_visitor
	{
		draw_command_visitor(rsx::context* ctx, vk::data_heap& index_buffer_ring_info, rsx::vertex_input_layout& layout)
			: m_ctx(ctx)
			, m_index_buffer_ring_info(index_buffer_ring_info)
			, m_vertex_layout(layout)
		{
		}

		vertex_input_state operator()(const rsx::draw_array_command& /*command*/)
		{
			const auto [prims, primitives_emulated] = vk::get_appropriate_topology(REGS(m_ctx)->current_draw_clause.primitive);
			const u32 vertex_count = REGS(m_ctx)->current_draw_clause.get_elements_count();
			const u32 min_index = REGS(m_ctx)->current_draw_clause.min_index();
			const u32 max_index = (min_index + vertex_count) - 1;

			if (primitives_emulated)
			{
				u32 index_count;
				std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info;

				std::tie(index_count, index_info) =
					generate_emulating_index_buffer(m_ctx, vertex_count, m_index_buffer_ring_info);

				return{ prims, false, min_index, max_index, index_count, 0, index_info };
			}

			return{ prims, false, min_index, max_index, vertex_count, 0, {} };
		}

		vertex_input_state operator()(const rsx::draw_indexed_array_command& command)
		{
			const auto& input_assembly = m_ctx->draw_state.input_assembly;
			const auto primitive = REGS(m_ctx)->current_draw_clause.primitive;
			const auto [prims, primitives_emulated] = vk::get_appropriate_topology(primitive);
#ifdef RPCS3_UWP
			// Match decode_vertex_input_assembly_state. The source may
			// contain real all-ones indices when a custom marker is used.
			const bool strip = input_assembly.restart_index_enabled && primitive == rsx::primitive_type::triangle_strip;
			const bool emulate_restart = !strip && input_assembly.restart_index_enabled && vk::emulate_primitive_restart(primitive);
#else
			const bool emulate_restart = input_assembly.restart_index_enabled && vk::emulate_primitive_restart(primitive);
#endif

			rsx::index_array_type index_type = REGS(m_ctx)->current_draw_clause.is_immediate_draw ?
				rsx::index_array_type::u32 :
				input_assembly.index_type;

			u32 type_size = get_index_type_size(index_type);

			u32 index_count = REGS(m_ctx)->current_draw_clause.get_elements_count();
#ifdef RPCS3_UWP
			const auto& clause = REGS(m_ctx)->current_draw_clause;
			const bool loop = primitive == rsx::primitive_type::line_loop;
			const rsx::draw_range_t single{0, 0, index_count};
			std::span<const rsx::draw_range_t> ranges;
			if (strip || primitives_emulated)
			{
				if (!clause.is_trivial_instanced_draw && !clause.is_single_draw())
				{
					const auto& parts = clause.get_subranges();
					ranges = {parts.data(), parts.size()};
				}
				else if (primitive == rsx::primitive_type::triangle_fan || primitive == rsx::primitive_type::polygon ||
					input_assembly.restart_index_enabled)
				{
					ranges = {&single, 1};
				}
			}
			// A loop may require one closure per input index. Independent
			// polygons never exceed the triangle count of a single large fan.
			if (strip)
				index_count = uwp_draw::strip_capacity(index_count, type_size);
			else if (loop && !ranges.empty())
				index_count *= 2;
			else
#endif
			if (primitives_emulated)
				index_count = get_index_count(primitive, index_count);
#ifdef RPCS3_UWP
			if (!index_count || index_count > UINT32_MAX / type_size)
				return {prims, false, 0, 0, 0, 0, {}};
#endif
			u32 upload_size = index_count * type_size;

			if (emulate_restart) upload_size *= 2;

			VkDeviceSize offset_in_index_buffer = m_index_buffer_ring_info.alloc<64>(upload_size);
			void* buf = m_index_buffer_ring_info.map(offset_in_index_buffer, upload_size);

			std::span<std::byte> dst;
			stx::single_ptr<std::byte[]> tmp;
			if (emulate_restart)
			{
				tmp = stx::make_single<std::byte[], false, 64>(upload_size);
				dst = std::span<std::byte>(tmp.get(), upload_size);
			}
			else
			{
				dst = std::span<std::byte>(static_cast<std::byte*>(buf), upload_size);
			}

			/**
			* Upload index (and expands it if primitive type is not natively supported).
			*/
			u32 min_index, max_index;
#ifdef RPCS3_UWP
			// The native triangle path already knows its topology. Do not
			// construct a callback and classify it again for every draw.
			if (primitive == rsx::primitive_type::triangles && !input_assembly.restart_index_enabled &&
				command.raw_index_buffer.size_bytes() == upload_size)
			{
				std::tie(min_index, max_index, index_count) = upload_native_indices(dst, command.raw_index_buffer, index_type);
			}
			else if (!ranges.empty())
			{
				const auto expand = [&]<typename T>()
				{
					const std::span<const std::byte> src = command.raw_index_buffer;
					const std::span<T> out{reinterpret_cast<T*>(dst.data()), dst.size_bytes() / sizeof(T)};
					const auto read = [&](u32 i) -> T
					{
						be_t<T> input;
						std::memcpy(&input, src.data() + std::size_t{i} * sizeof(T), sizeof(T));
						return input;
					};
					if (strip)
						return uwp_draw::expand_restart_strips(out, src.size_bytes() / sizeof(T), read,
							ranges, input_assembly.restart_index, uwp_strip_cuts, ranges.size() > 1 ? &uwp_index_counts : nullptr,
							uwp_lbp3 ? src : std::span<const std::byte>{}, &uwp_accelerated);
					return uwp_draw::expand_index_ranges(out, src.size_bytes() / sizeof(T), read,
						ranges, expansion_for(m_ctx, primitive), input_assembly.restart_index_enabled,
						input_assembly.restart_index, ranges.size() > 1 ? &uwp_index_counts : nullptr);
				};
				const auto result = index_type == rsx::index_array_type::u16 ? expand.operator()<u16>() : expand.operator()<u32>();
				min_index = result.minimum;
				max_index = result.maximum;
				index_count = result.written;
			}
			else
#endif
			{
				std::tie(min_index, max_index, index_count) = write_index_array_data_to_buffer(
					dst,
					command.raw_index_buffer, index_type,
					REGS(m_ctx)->current_draw_clause.primitive,
					input_assembly.restart_index_enabled,
					input_assembly.restart_index,
					[](auto prim) { return !vk::is_primitive_native(prim); });
			}

			if (min_index > max_index ||
				(min_index == max_index && primitive != rsx::primitive_type::points))
			{
				// empty set, do not draw
				m_index_buffer_ring_info.unmap();
				return{ prims, false, 0, 0, 0, 0, {} };
			}

			if (emulate_restart)
			{
				if (index_type == rsx::index_array_type::u16)
				{
					index_count = rsx::remove_restart_index(static_cast<u16*>(buf), reinterpret_cast<u16*>(tmp.get()), index_count, u16{umax});
				}
				else
				{
					index_count = rsx::remove_restart_index(static_cast<u32*>(buf), reinterpret_cast<u32*>(tmp.get()), index_count, u32{umax});
				}
			}

			m_index_buffer_ring_info.unmap();

			std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info =
				std::make_tuple(offset_in_index_buffer, vk::get_index_type(index_type));

			const auto index_offset = REGS(m_ctx)->vertex_data_base_index();
			return {prims, true, min_index, max_index, index_count, index_offset, index_info};
		}

		vertex_input_state operator()(const rsx::draw_inlined_array& /*command*/)
		{
			auto &draw_clause = REGS(m_ctx)->current_draw_clause;
			const auto [prims, primitives_emulated] = vk::get_appropriate_topology(draw_clause.primitive);

			const auto stream_length = REGS(m_ctx)->current_draw_clause.inline_vertex_array.size();
			const u32 vertex_count = u32(stream_length * sizeof(u32)) / m_vertex_layout.interleaved_blocks[0]->attribute_stride;

			if (!primitives_emulated)
			{
				return{ prims, false, 0, vertex_count - 1, vertex_count, 0, {} };
			}

			u32 index_count;
			std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info;
			std::tie(index_count, index_info) = generate_emulating_index_buffer(m_ctx, vertex_count, m_index_buffer_ring_info);
			return{ prims, false, 0, vertex_count - 1, index_count, 0, index_info };
		}

#ifdef RPCS3_UWP
		std::vector<u32> uwp_index_counts{};
		u32 uwp_strip_cuts{};
		bool uwp_lbp3{}, uwp_accelerated{};
#endif
	private:
		rsx::context* m_ctx;
		vk::data_heap& m_index_buffer_ring_info;
		rsx::vertex_input_layout& m_vertex_layout;
	};
}

vk::vertex_upload_info VKGSRender::upload_vertex_data()
{
	draw_command_visitor visitor(m_ctx, m_index_buffer_ring_info, m_vertex_layout);
#ifdef RPCS3_UWP
	visitor.uwp_lbp3 = m_uwp_arrays.lbp3;
	const auto get_input = [&]() -> vertex_input_state
	{
		const auto& clause = REGS(m_ctx)->current_draw_clause;
		const auto& ia = m_ctx->draw_state.input_assembly;
		auto* processor = RSX(m_ctx)->draw_processor();
		if (m_uwp_arrays.enabled && clause.command == rsx::draw_command::indexed && !clause.is_immediate_draw)
		{
			// The indexed variant contains just this span. Keep its live
			// guest translation even for repeated meshes. Dense triangle
			// lists need no topology dispatch, subranges or restart scratch.
			const auto raw = processor->get_raw_index_array(clause);
			if (clause.primitive == rsx::primitive_type::triangles &&
				uwp_draw::native_list(ia.restart_index_enabled, get_index_type_size(ia.index_type),
					clause.get_elements_count(), raw.size_bytes()))
			{
				const auto bytes = static_cast<u32>(raw.size_bytes());
				const VkDeviceSize offset = m_index_buffer_ring_info.alloc<64>(bytes);
				const auto dst = m_index_buffer_ring_info.map<std::byte>(offset, bytes);
				const auto [first, last, count] = upload_native_indices({dst, bytes}, raw, ia.index_type);
				m_index_buffer_ring_info.unmap();
				if (first >= last) return {};
				visitor.uwp_accelerated = true;
				return {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true, first, last, count,
					REGS(m_ctx)->vertex_data_base_index(), std::make_tuple(offset, vk::get_index_type(ia.index_type))};
			}
			return visitor(rsx::draw_indexed_array_command{raw});
		}
		return std::visit(visitor, processor->get_draw_command(*REGS(m_ctx)));
	};
	auto result = get_input();
	m_uwp_graphics.current.triangles20 += visitor.uwp_accelerated;
#else
	auto result = std::visit(visitor, RSX(m_ctx)->draw_processor()->get_draw_command(*REGS(m_ctx)));
#endif

#ifdef RPCS3_UWP
	// Invalid or entirely incomplete ranges need no attribute upload.
	if (!result.vertex_draw_count || result.max_index < result.min_index || result.max_index - result.min_index == UINT32_MAX)
		return {};
#endif
	const u32 vertex_count = (result.max_index - result.min_index) + 1;
	u32 vertex_base = result.min_index;
	u32 index_base = 0;

	if (result.index_rebase)
	{
		vertex_base = rsx::get_index_from_base(vertex_base, REGS(m_ctx)->vertex_data_base_index());
		index_base = result.min_index;
#ifdef RPCS3_UWP
		if (!uwp_draw::indexed_span_valid(vertex_base, vertex_count, m_vertex_layout.interleaved_blocks))
			return {};
#endif
	}

	//Do actual vertex upload
#ifdef RPCS3_UWP
	const u32 regular = result.index_rebase ? m_uwp_arrays.prepare_ranges(m_vertex_layout.interleaved_blocks, vertex_base, vertex_count) : 0;
	const auto required = regular ? std::pair<u32, u32>{regular, 0} :
		RSX(m_ctx)->draw_processor()->calculate_memory_requirements(m_vertex_layout, vertex_base, vertex_count);
#else
	const auto required = RSX(m_ctx)->draw_processor()->calculate_memory_requirements(m_vertex_layout, vertex_base, vertex_count);
#endif
#ifdef RPCS3_UWP
	// Both R8 views must be addressable before allocating or copying.
	if (result.index_rebase && (required.first > m_texbuffer_view_size || required.second > m_texbuffer_view_size))
		return {};
#endif
	u32 persistent_range_base = -1, volatile_range_base = -1;
	usz persistent_offset = -1, volatile_offset = -1;

	if (required.first > 0)
	{
		//Check if cacheable
		//Only data in the 'persistent' block may be cached
		//TODO: make vertex cache keep local data beyond frame boundaries and hook notify command
		bool in_cache = false;
		bool to_store = false;
		u32  storage_address = -1;

		m_ctx->stats.vertex_cache_request_count++;

		if (m_vertex_layout.interleaved_blocks.size() == 1 &&
			REGS(m_ctx)->current_draw_clause.command != rsx::draw_command::inlined_array)
		{
			const auto data_offset = (vertex_base * m_vertex_layout.interleaved_blocks[0]->attribute_stride);
			storage_address = m_vertex_layout.interleaved_blocks[0]->real_offset_address + data_offset;

			if (auto cached = res()->vertex_cache->find_vertex_range(storage_address, required.first))
			{
				ensure(cached->local_address == storage_address);

#ifdef RPCS3_UWP
				// Like LBP1, a small blended HUD run may rewrite later UVs
				// at the same address without changing the first eight bytes
				// checked by the weak cache. Allocate fresh storage on a hit.
				if (m_uwp_arrays.lbp3 && required.first <= uwp_rsx::hud_streams::max_bytes &&
					uwp_rsx::hud_streams::matches(m_draw_buffers.size() == 1,
						m_ctx->program.fp_metadata.referenced_textures_mask,
						(m_ctx->draw_state.blend.enable_mask & 1u) != 0,
						m_ctx->draw_state.depth_stencil.depth_test_enabled && m_ctx->draw_state.depth_stencil.depth_write_enabled, true))
				{
					to_store = true;
					++m_uwp_graphics.current.glyphs20;
				}
				else
#endif
				{
					in_cache = true;
					persistent_range_base = cached->offset_in_heap;
				}
			}
			else
			{
				to_store = true;
			}
		}

		if (!in_cache)
		{
			m_ctx->stats.vertex_cache_miss_count++;

			persistent_offset = static_cast<u32>(m_attrib_ring_info.alloc<256>(required.first));
			persistent_range_base = static_cast<u32>(persistent_offset);

			if (to_store)
			{
				//store ref in vertex cache
				res()->vertex_cache->store_range(storage_address, required.first, static_cast<u32>(persistent_offset));
			}
		}
	}

	if (required.second > 0)
	{
		volatile_offset = static_cast<u32>(m_attrib_ring_info.alloc<256>(required.second));
		volatile_range_base = static_cast<u32>(volatile_offset);
	}

	//Write all the data once if possible
	if (required.first && required.second && volatile_offset > persistent_offset)
	{
		//Do this once for both to save time on map/unmap cycles
		const usz block_end = (volatile_offset + required.second);
		const usz block_size = block_end - persistent_offset;
		const usz volatile_offset_in_block = volatile_offset - persistent_offset;

		void *block_mapping = m_attrib_ring_info.map(persistent_offset, block_size);
		RSX(m_ctx)->draw_processor()->write_vertex_data_to_memory(m_vertex_layout, vertex_base, vertex_count, block_mapping, static_cast<char*>(block_mapping) + volatile_offset_in_block);
		m_attrib_ring_info.unmap();
	}
	else
	{
		if (required.first > 0 && persistent_offset != umax)
		{
			void *persistent_mapping = m_attrib_ring_info.map(persistent_offset, required.first);
#ifdef RPCS3_UWP
			if (regular && persistent_mapping)
			{
				auto& dma = g_fxo->get<rsx::dma_manager>();
				uwp_draw::upload_regular(m_vertex_layout.interleaved_blocks, persistent_mapping,
					[&](char* dst, u32 address, u32 offset, u32 bytes)
					{
						dma.copy(dst, vm::_ptr<char>(address) + offset, bytes);
					});
				++m_uwp_graphics.current.uploads19;
			}
			else
#endif
			{
				RSX(m_ctx)->draw_processor()->write_vertex_data_to_memory(m_vertex_layout, vertex_base, vertex_count, persistent_mapping, nullptr);
			}
			m_attrib_ring_info.unmap();
		}

		if (required.second > 0)
		{
			void *volatile_mapping = m_attrib_ring_info.map(volatile_offset, required.second);
			RSX(m_ctx)->draw_processor()->write_vertex_data_to_memory(m_vertex_layout, vertex_base, vertex_count, nullptr, volatile_mapping);
			m_attrib_ring_info.unmap();
		}
	}

	if (vk::test_status_interrupt(vk::heap_changed))
	{
		// Check for validity
		if (m_persistent_attribute_storage &&
			m_persistent_attribute_storage->info.buffer != m_attrib_ring_info.heap->value)
		{
			vk::get_resource_manager()->dispose(m_persistent_attribute_storage);
		}

		if (m_volatile_attribute_storage &&
			m_volatile_attribute_storage->info.buffer != m_attrib_ring_info.heap->value)
		{
			vk::get_resource_manager()->dispose(m_volatile_attribute_storage);
		}

		m_vertex_env_buffer_info = { *m_vertex_env_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_vertex_constants_buffer_info = { *m_transform_constants_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_fragment_env_buffer_info = { *m_fragment_env_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_fragment_texture_params_buffer_info = { *m_fragment_texture_params_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_raster_env_buffer_info = { *m_raster_env_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_vertex_layout_stream_info = { *m_vertex_layout_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_fragment_constants_buffer_info = { *m_fragment_constants_ring_info.heap, 0, VK_WHOLE_SIZE };

		vk::clear_status_interrupt(vk::heap_changed);
	}

	if (persistent_range_base != umax)
	{
		if (!m_persistent_attribute_storage || !m_persistent_attribute_storage->in_range(persistent_range_base, required.first, persistent_range_base))
		{
			ensure(m_texbuffer_view_size >= required.first); // "Incompatible driver (MacOS?)"
			vk::get_resource_manager()->dispose(m_persistent_attribute_storage);

			//View 64M blocks at a time (different drivers will only allow a fixed viewable heap size, 64M should be safe)
			const usz view_size = (persistent_range_base + m_texbuffer_view_size) > m_attrib_ring_info.size() ? m_attrib_ring_info.size() - persistent_range_base : m_texbuffer_view_size;
			m_persistent_attribute_storage = std::make_unique<vk::buffer_view>(*m_device, m_attrib_ring_info.heap->value, VK_FORMAT_R8_UINT, persistent_range_base, view_size);
			persistent_range_base = 0;
		}
	}

	if (volatile_range_base != umax)
	{
		if (!m_volatile_attribute_storage || !m_volatile_attribute_storage->in_range(volatile_range_base, required.second, volatile_range_base))
		{
			ensure(m_texbuffer_view_size >= required.second); // "Incompatible driver (MacOS?)"
			vk::get_resource_manager()->dispose(m_volatile_attribute_storage);

			const usz view_size = (volatile_range_base + m_texbuffer_view_size) > m_attrib_ring_info.size() ? m_attrib_ring_info.size() - volatile_range_base : m_texbuffer_view_size;
			m_volatile_attribute_storage = std::make_unique<vk::buffer_view>(*m_device, m_attrib_ring_info.heap->value, VK_FORMAT_R8_UINT, volatile_range_base, view_size);
			volatile_range_base = 0;
		}
	}

	return{ result.native_primitive_type,                 // Primitive
			result.vertex_draw_count,                     // Vertex count
			vertex_count,                                 // Allocated vertex count
			vertex_base,                                  // First vertex in stream
			index_base,                                   // Index of vertex at data location 0
			result.vertex_index_offset,                   // Index offset
			persistent_range_base, volatile_range_base,   // Binding range
			result.index_info,                            // Index buffer info
#ifdef RPCS3_UWP
			std::move(visitor.uwp_index_counts),
			visitor.uwp_strip_cuts,
#endif
	};
}
