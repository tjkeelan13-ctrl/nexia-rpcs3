#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

// Only immutable fragment inputs emitted into the current command
// recording. Never keep a mapped address or read back from GPU memory.
namespace uwp_uniform
{
	using wide = std::uint64_t;
	using word = std::uint32_t;

	struct region
	{
		word start, bytes;
	};

	constexpr region texture_span(std::uint16_t mask)
	{
		// Mirror fragment_program_texture_config::masked_transfer, down
		// to the intervening slots for a non-contiguous sampler mask.
		if (!mask) return {};
		const word first = std::countr_zero(mask);
		const word end = 16 - std::countl_zero(mask);
		return {first * 48, (end - first) * 48};
	}

	template<word Capacity>
	class record
	{
		wide command{}, resource{}, base{}, length{}, relative{};
		region stored{};
		alignas(16) std::array<std::uint8_t, Capacity> data{};

	public:
		template<class Descriptor>
		bool find(wide recording, wide heap_id, const Descriptor& view, const void* source,
			region part, wide& offset) const
		{
			if (!command || recording != command || resource != heap_id || resource != view.resourceId ||
				base != view.offset || length != view.range || part.start != stored.start || part.bytes != stored.bytes)
				return false;
			const auto* p = static_cast<const std::uint8_t*>(source) + part.start;
			if (std::memcmp(data.data(), p, part.bytes)) return false;
			offset = relative;
			return true;
		}

		template<class Descriptor>
		void remember(wide recording, const Descriptor& view, const void* source, region part, wide offset)
		{
			command = 0;
			if (!recording || !view.resourceId || !part.bytes || part.start > Capacity ||
				part.bytes > Capacity - part.start || offset > view.range || Capacity > view.range - offset) return;
			stored = part;
			command = recording;
			resource = view.resourceId;
			base = view.offset;
			length = view.range;
			relative = offset;
			std::memcpy(data.data(), static_cast<const std::uint8_t*>(source) + part.start, part.bytes);
		}
	};

	// Keep a second material for alternating draws with the same texture
	// span. Consecutive hits still need just one comparison. A slot index
	// selects the newest entry without copying a block of parameters.
	struct texture_pair
	{
		std::array<record<768>, 2> entries{};
		unsigned newest{};

		template<class Descriptor>
		bool find(wide recording, wide heap_id, const Descriptor& view, const void* source,
			region part, wide& offset)
		{
			if (entries[newest].find(recording, heap_id, view, source, part, offset)) return true;
			if (!entries[newest ^ 1u].find(recording, heap_id, view, source, part, offset)) return false;
			newest ^= 1u;
			return true;
		}

		template<class Descriptor>
		void remember(wide recording, const Descriptor& view, const void* source, region part, wide offset)
		{
			newest ^= 1u;
			entries[newest].remember(recording, view, source, part, offset);
		}
	};

	struct inputs
	{
		std::array<texture_pair, 8> textures{};
		// Consecutive draws tend to change the output state and then
		// switch back. A single entry missed nearly every LBP2 request.
		// Fold the exact fog, ROP, alpha and window bits into a slot.
		// A match still needs the complete descriptor and all 32 bytes.
		std::array<record<32>, 16> contexts{};
		record<32>& context(const std::array<std::uint8_t, 32>& state)
		{
			const auto words = std::bit_cast<std::array<wide, 4>>(state);
			const wide mix = words[0] ^ std::rotl(words[1], 17) ^ std::rotl(words[2], 33) ^ std::rotl(words[3], 49);
			return contexts[(mix * 11400714819323198485ull) >> 60];
		}

		texture_pair& bucket(region part)
		{
			return textures[(part.bytes / 48 + part.start / 48) & 7];
		}
	};
}
