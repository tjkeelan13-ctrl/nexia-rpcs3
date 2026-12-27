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

	struct inputs
	{
		// Preserve common one-to-four-slot cases across material switches.
		// Each bucket retains exactly one full comparison, never a hash hit.
		std::array<record<768>, 8> textures{};
		record<32> context{};
		record<768>& bucket(region part)
		{
			return textures[(part.bytes / 48 + part.start / 48) & 7];
		}
	};
}
