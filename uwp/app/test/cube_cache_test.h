#pragma once

#include "uwp_cube_cache.h"
#include <array>
#include <cassert>
#include <utility>
#include <vector>

inline void test_cube_cache()
{
	using namespace uwp_cube_cache;
	struct bytes
	{
		const char* first;
		unsigned count;
		std::pair<const void*, unsigned> raw() const { return {first, count}; }
	};
	struct layout { bytes data; unsigned layer, level; };

	std::array<char, 65536> memory{};
	const auto initial = read();
	for (const auto block : {1u, 4u})
	for (const auto bytes_per_block : {4u, 8u, 16u})
	for (const bool packed : {false, true})
	for (unsigned levels = 1; levels <= 5; ++levels)
	{
		unsigned offset = 0;
		unsigned estimate = 0;
		std::vector<layout> chain;
		for (unsigned layer = 0; layer < 6; ++layer)
		{
			if (packed) offset = (offset + 127) & ~127u;
			for (unsigned level = 0; level < levels; ++level)
			{
				const auto blocks = ((16u >> level) + block - 1) / block;
				const auto pitch = bytes_per_block * (packed ? blocks : 16u / block);
				const auto length = pitch * blocks;
				assert(offset + length <= memory.size());
				chain.push_back({{memory.data() + offset, length}, layer, level});
				offset += length;
				estimate += length;
			}
		}
		unsigned calls = 0;
		const auto result = upload_span(chain, levels, 0x10000, estimate, [&](word start, word n)
		{
			assert(start == 0x10000 + estimate && start + n == 0x10000 + offset);
			++calls;
			return true;
		});
		assert(result == offset && calls == (offset != estimate));
		if (!packed) assert(!calls);
		if (calls) assert(!upload_span(chain, levels, 0x10000, estimate, [](word, word){ return false; }));
		assert(!upload_span(chain, levels, UINT32_MAX - 2, estimate, [](word, word){ return true; }));
		chain.pop_back();
		assert(!upload_span(chain, levels, 0, estimate, [](word, word){ return true; }));
	}
	assert(read()[0] > initial[0]);

	struct section
	{
		unsigned mipmaps = 4, pitch = 64;
		bool swizzled = true;
		unsigned get_mipmaps() const { return mipmaps; }
		unsigned get_rsx_pitch() const { return pitch; }
		bool is_swizzled() const { return swizzled; }
	};
	const section wanted;
	assert(compatible(wanted, wanted, true, true));
	assert(!compatible(section{3}, wanted, true, true));
	assert(!compatible(section{5}, wanted, true, true));
	assert(!compatible(section{4, 32}, wanted, true, true));
	assert(!compatible(section{4, 64, false}, wanted, true, true));
	assert(!compatible(wanted, wanted, false, true));
	assert(!compatible(wanted, wanted, true, false));
	assert(compatible(section{3}, wanted, false, false));
	assert(read()[1] == initial[1] + 6);

	struct region
	{
		unsigned src{}, xform{}, base_addr{}, level{}, src_x{}, src_y{}, src_w{}, src_h{};
		unsigned dst_x{}, dst_y{}, dst_z{}, dst_w{}, dst_h{};
	};
	struct snapshot
	{
		unsigned external_handle{}, pitch{}, slice_h{};
		bool force_bg_load{}, swizzled{};
		std::array<region, 6> sections_to_copy{};
	};
	snapshot a{}, b{};
	assert(same_faces(a, b));
	b.sections_to_copy.back().src = 5;
	assert(!same_faces(a, b));
	a = b;
	a.sections_to_copy.back().dst_z = 5;
	assert(!same_faces(a, b));
	a = b;
	a.force_bg_load = true;
	assert(!same_faces(a, b));
}
