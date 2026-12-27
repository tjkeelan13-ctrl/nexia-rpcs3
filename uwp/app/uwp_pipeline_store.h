#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace uwp_shader
{
	// A saved restart strip may be a guest strip joined by the uploader
	// or a quad strip which still needs restart. There is no guest primitive
	// in that legacy record. Prepare both shaders but let the real draw
	// choose its assembly. New exact non-restart records still preload.
	template <typename Assembly, typename Topology>
	constexpr bool prepare_assembly(Assembly& input, Topology strip, Topology fan, Topology list)
	{
		if (input.topology == strip && input.primitiveRestartEnable) return false;
		if (input.topology == fan)
		{
			input.topology = list;
			input.primitiveRestartEnable = 0;
		}
		return true;
	}

	// In Mesa 26.2.5 dzn_graphics_pipeline_compile_shaders the array
	// link_hashes[BLAKE3_KEY_LEN][2] uses a two-byte row for a neighboring
	// shader. An otherwise identical stage can reuse DXIL linked for
	// another partner. Mesa includes the full specialization data in the
	// stage cache key. Map no constants, leaving shader execution unchanged.
	// Both module objects outlive the synchronous driver call.
	using stage_id = std::array<std::uint8_t, 32>;
	template <typename Stage, typename Specialization>
	bool pair_strip_stages(Stage (&stages)[2], Specialization (&info)[2],
		const stage_id* vertex, const stage_id* fragment)
	{
		if (!vertex || !fragment || stages[0].pSpecializationInfo || stages[1].pSpecializationInfo)
			return false;
		info[0] = {0, nullptr, fragment->size(), fragment->data()};
		info[1] = {0, nullptr, vertex->size(), vertex->data()};
		stages[0].pSpecializationInfo = &info[0];
		stages[1].pSpecializationInfo = &info[1];
		return true;
	}

	// A masked output never consumes its own blend equation. The
	// remaining equations can still depend on that source component
	// (e.g. SRC_ALPHA on RGB-only writes), so leave them intact. Both
	// startup descriptors and validated draw keys use this same copy.
	template <typename Attachment>
	constexpr void normalize_blend(Attachment& a)
	{
		// Core ADD through MAX only. Keep extension equations unchanged.
		if (a.colorWriteMask > 15 || a.alphaBlendOp > 4 || a.colorBlendOp > 4) return;
		if (!a.blendEnable || !(a.colorWriteMask & 7u))
		{
			a.srcColorBlendFactor = {};
			a.dstColorBlendFactor = {};
			a.colorBlendOp = {};
		}
		if (!a.blendEnable || !(a.colorWriteMask & 8u))
		{
			a.srcAlphaBlendFactor = {};
			a.dstAlphaBlendFactor = {};
			a.alphaBlendOp = {};
		}
	}

	// RPCS3 stores the VkFormat of the depth/stencil attachment in bits
	// 8..15. Dozen builds its D3D12 depth state before decoding a legacy
	// render pass. Do not submit tests for absent aspects. Unknown formats
	// keep their state. Only the pipeline key copy is changed.
	template <typename State>
	constexpr void match_attachments(State& state, std::uint64_t pass, unsigned d16, unsigned d32)
	{
		const unsigned format = (pass >> 8) & 255u;
		auto& ds = state.ds;
		if (!format)
		{
			ds.depthTestEnable = ds.depthWriteEnable = ds.depthBoundsTestEnable = 0;
			ds.depthCompareOp = {};
			ds.minDepthBounds = ds.maxDepthBounds = 0;
		}
		if (!format || format == d16 || format == d32)
		{
			ds.stencilTestEnable = 0;
			ds.front = {};
			ds.back = {};
		}
		// A masked target still occupies its attachment index, but its
		// blend factors must not create an extra or incompatible PSO.
		for (unsigned i = 0; i < state.cs.attachmentCount && i < 4; ++i)
		{
			auto& a = state.att_state[i];
			if (!a.colorWriteMask) a = {};
			else if (a.colorWriteMask != 15u || !a.blendEnable) normalize_blend(a);
		}
	}

	// Render pass compatibility permits changing image layouts. Build a PSO
	// against an equivalent pass, leaving the actual pass, image transitions
	// and all pipeline state intact. VKRenderPass.cpp encodes five 3-bit
	// layouts beginning at bit 22. Reject unknown flags, inputs, feedback
	// layouts and counts that disagree with the pipeline.
	inline constexpr std::uint64_t compatible_pass(std::uint64_t key, unsigned colors)
	{
		if ((key >> 37) || colors > 4 || bool(key & 0xffu) != bool(colors)) return key;
		const auto samples = (key >> 16) & 63;
		if (!samples || samples > 8 || (samples & (samples - 1))) return key;
		const unsigned attachments = colors + ((key & 0xff00u) != 0);
		const auto layouts = key >> 22;
		auto canonical = key;
		if (layouts >> (3 * attachments)) return key;
		for (unsigned i = 0; i < attachments; ++i)
		{
			const auto layout = (layouts >> (3 * i)) & 7;
			const auto optimal = i == colors ? 3ull : 2ull;
			if (layout == optimal) continue;
			if (layout != 1) return key;
			canonical += (optimal - 1) << (22 + 3 * i);
		}
		return canonical;
	}

	// When an evicted pipeline is rebuilt from its shaders, avoid repeating
	// file operations for recently loaded or saved descriptor bytes. This
	// memo never supplies a shader or a live PSO. A bucket collision can
	// only trigger a normal write through the existing persistence path.
	template <typename Record>
	class recent_descriptors
	{
		struct entry
		{
			std::array<unsigned char, sizeof(Record)> bytes;
			unsigned remaining{};
		};
		static constexpr unsigned count = 1024;
		std::array<std::mutex, 32> locks;
		std::array<entry, count> records;

		static unsigned index(const Record& data)
		{
			const auto h = data.vertex_program_hash ^ data.fragment_program_hash ^ data.pipeline_storage_hash;
			return static_cast<unsigned>((h ^ (h >> 32)) % count);
		}

	public:
		void remember(const Record& data)
		{
			const auto i = index(data);
			std::lock_guard guard(locks[i % locks.size()]);
			std::memcpy(records[i].bytes.data(), &data, sizeof(Record));
			records[i].remaining = 15;
		}

		bool matches(const Record& data)
		{
			const auto i = index(data);
			std::lock_guard guard(locks[i % locks.size()]);
			auto& slot = records[i];
			if (!slot.remaining) return false;
			if (std::memcmp(slot.bytes.data(), &data, sizeof(Record)))
			{
				slot.remaining = 0;
				return false;
			}
			--slot.remaining;
			return true;
		}
	};
}
