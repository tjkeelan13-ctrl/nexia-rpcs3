#pragma once

#include "uwp_cube_cache.h"
#include <array>
#include <cassert>
#include <utility>
#include <vector>

inline void test_cube_cache()
{
	using namespace uwp_cube_cache;
	{
		struct page
		{
			unsigned base;
			bool clean;
			bool valid_range() const { return base != 0; }
			unsigned get_section_base() const { return base; }
		};
		material_index<page> index;
		std::array<page, 128> block{};
		bool hit = false;
		auto find = [&](unsigned addr)
		{
			return index.lookup(block, addr, [](auto& item) { return item.clean; }, hit);
		};
		block[127] = {128, true};
		assert(find(128) == &block[127] && !hit);
		assert(find(128) == &block[127] && hit);
		index.invalidate(128);
		block[2] = {128, false};
		assert(find(128) == &block[127] && !hit);
		block[2].clean = true;
		assert(find(128) == &block[2] && hit);
		index.clear();
		assert(find(128) == &block[2] && !hit);
		// Two distinct addresses mapping to the same bucket used to
		// force one full block scan per alternating material bind.
		block[124] = {0x100, true};
		block[125] = {0xf7c0, true};
		assert(find(0x100) == &block[124] && !hit);
		assert(find(0xf7c0) == &block[125] && !hit);
		for (unsigned i = 0; i < 10000; ++i)
		{
			assert(find(0x100) == &block[124] && hit);
			assert(find(0xf7c0) == &block[125] && hit);
		}
		block[124].clean = false;
		assert(!find(0x100) && !hit);
		index.invalidate(0x100);
		block[0] = {0x100, true};
		assert(find(0x100) == &block[0] && !hit);
		assert(find(0xf7c0) == &block[125] && !hit);
		index.clear();
		unsigned state = 33;
		for (unsigned i = 0; i < 100000; ++i)
		{
			auto& changed = block[(state >> 8) % block.size()];
			if (i % 3)
			{
				index.invalidate(changed.base);
				changed.base = ((state >> 15) % 32) * 8;
				index.invalidate(changed.base);
			}
			changed.clean = !(state & 4096);
			state = state * 1664525u + 1013904223u;
			const auto addr = ((state >> 6) % 32) * 8;
			const auto expected = std::find_if(block.begin(), block.end(), [&](auto& item)
			{
				return item.valid_range() && item.base == addr && item.clean;
			});
			assert(find(addr) == (expected == block.end() ? nullptr : &*expected));
		}
	}
	{
		struct memory
		{
			const char* source;
			unsigned size;
			auto raw() const { return std::pair{source, size}; }
		};
		struct mip
		{
			memory data;
			unsigned width_in_texel, height_in_texel, width_in_block, height_in_block, pitch_in_block;
			unsigned level, depth = 1, layer = 0, border = 0;
		};
		std::array<char, 65536> storage{};
		// Packed BC1 at 10 x 10 needs 9 blocks and then 4 at 5 x 5.
		// Halving rounded block counts would protect just 9 + 1.
		std::array<mip, 2> rounded{{
			{{storage.data(), 72}, 10, 10, 3, 3, 3, 0},
			{{storage.data() + 72, 32}, 5, 5, 2, 2, 2, 1}
		}};
		unsigned checks = 0;
		const auto readable = [&](word addr, word size)
		{
			++checks;
			return addr == 0x1000 + 80 && size == 24;
		};
		assert(material_span(rounded, 2, 0x1000, 80, readable) == 104 && checks == 1);
		assert(!material_span(rounded, 2, 0x1000, 80, [](word, word){ return false; }));
		assert(!material_span(rounded, 2, UINT32_MAX - 90, 80, readable));
		assert(material_span(rounded, 2, 0x1000, 104, readable) == 104);
		++rounded[1].data.source;
		assert(!material_span(rounded, 2, 0x1000, 80, readable));
		assert(checks == 1);
		for (unsigned bytes : {8, 16})
		for (unsigned width = 5; width < 128; ++width)
		for (unsigned height : {1, 3, 8, 67, 128})
		{
			std::vector<mip> chain;
			unsigned total = 0, w = width, h = height;
			for (;;)
			{
				unsigned x = (w + 3) / 4, y = (h + 3) / 4, n = x * y * bytes;
				chain.push_back({{storage.data() + total, n}, w, h, x, y, x, static_cast<unsigned>(chain.size())});
				total += n;
				if (w == 1 && h == 1) break;
				w = (std::max)(w / 2, 1u);
				h = (std::max)(h / 2, 1u);
			}
			assert(mip_bytes(chain, bytes, 16) == total && !mip_bytes(chain, bytes, 1));
			for (auto& part : chain)
			{
				const auto original = part;
				++part.data.source;
				assert(!mip_bytes(chain, bytes, 16));
				part = original;
				--part.data.size;
				assert(!mip_bytes(chain, bytes, 16));
				part = original;
				++part.pitch_in_block;
				assert(!mip_bytes(chain, bytes, 16));
				part = original;
				++part.depth;
				assert(!mip_bytes(chain, bytes, 16));
				part = original;
			}
		}
	}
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
	assert(material_compatible(wanted, wanted, true));
	assert(material_compatible(section{5}, wanted, true));
	assert(!material_compatible(section{3}, wanted, true));
	assert(!material_compatible(section{4, 32}, wanted, true));
	assert(!material_compatible(section{4, 64, false}, wanted, true));
	assert(!material_compatible(wanted, wanted, false));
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
