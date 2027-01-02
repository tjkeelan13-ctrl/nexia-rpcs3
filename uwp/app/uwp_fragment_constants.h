#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uwp_shader
{
	// Offset entries point into the current fragment microcode. If a table
	// went stale, leave neutral constants in this allocation only.
	inline bool check_constants(std::span<float> output, const void* program, std::size_t bytes,
		std::span<const std::uint32_t> offsets)
	{
		if (offsets.empty()) return true;
		if (program && bytes >= 16 && offsets.size() <= output.size_bytes() / 16 &&
			std::all_of(offsets.begin(), offsets.end(), [bytes](std::uint32_t offset) { return offset <= bytes - 16; }))
			return true;
		std::fill(output.begin(), output.end(), 0.f);
		return false;
	}
}
