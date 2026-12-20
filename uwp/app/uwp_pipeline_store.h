#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace uwp_shader
{
	// Old descriptors may carry triangle fans or the restart variant of
	// a triangle strip. The Xbox uploader now expands fans and joins strips.
	// Only choose a preload candidate here. A quad strip can still require
	// restart and will look up its own exact key through the normal path.
	template <typename Assembly, typename Topology>
	constexpr void prepare_assembly(Assembly& input, Topology strip, Topology fan, Topology list)
	{
		if (input.topology == fan) input.topology = list;
		else if (input.topology != strip) return;
		input.primitiveRestartEnable = 0;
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
			if (!state.att_state[i].colorWriteMask) state.att_state[i] = {};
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
