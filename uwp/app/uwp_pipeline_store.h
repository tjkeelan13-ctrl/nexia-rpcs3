#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace uwp_shader
{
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
