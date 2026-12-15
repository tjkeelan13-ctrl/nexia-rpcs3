#include "uwp_descriptor_reuse.h"

#include <cassert>
#include <cstdint>
#include <limits>

int main()
{
	using namespace uwp_descriptors;
	static_assert(!eligible(false, 4, 4));
	static_assert(!eligible(true, 0, 0));
	static_assert(!eligible(true, 8, 9));
	static_assert(!eligible(true, max_bindings + 1, max_bindings + 1));
	static_assert(eligible(true, max_bindings, max_bindings));
	for (unsigned slots = 1; slots <= max_bindings; ++slots)
	{
		// No outstanding descriptor pointer may be invalidated by a
		// reallocation, including the update that triggers a flush.
		assert(flush_at - 1 + slots <= capacity);
	}

	recent_sets<unsigned> cache;
	std::array<binding, 3> a{{{1, 2, 3, 4}, {5, 6, 7, 8}, {9, 10, 11, 12}}};
	auto b = a;
	++b.back()[0]; // Same Vulkan handles reused for a new resource.
	assert(!cache.find(1, 1, a));
	cache.remember(1, 1, a, 101);
	cache.remember(1, 1, b, 102);
	assert(cache.find(1, 1, a) == 101 && cache.find(1, 1, b) == 102);
	assert(!cache.find(2, 1, a) && !cache.find(1, 2, a));
	assert(!cache.find(1, 1, {a.data(), 2}));
	assert(!cache.find(1, 1, {}));
	for (auto& slot : a)
	{
		for (auto& value : slot)
		{
			value ^= std::numeric_limits<std::uint64_t>::max();
			assert(!cache.find(1, 1, a));
			value ^= std::numeric_limits<std::uint64_t>::max();
		}
	}

	cache.remember(2, 1, b, 103);
	assert(!cache.find(2, 1, a) && !cache.find(1, 1, b));
	cache.remember(2, 2, a, 104);
	assert(!cache.find(2, 2, b) && !cache.find(2, 1, b));
	for (unsigned i = 1; i <= 4; ++i)
	{
		b.front()[0] = 200 + i;
		cache.remember(2, 2, b, 300 + i);
	}
	assert(!cache.find(2, 2, a));
	assert(cache.find(2, 2, b) == 304);
	std::array<binding, max_bindings + 1> oversized{};
	cache.remember(2, 2, oversized, 999);
	assert(!cache.find(2, 2, oversized));

	// Model a recurring material intermixed with image changes. The
	// latest template still refers to its last written slots, even when
	// the previous draw rebound an older immutable set.
	std::array<binding, 3> committed{};
	std::array<bool, 3> dirty{};
	auto current = a;
	auto draw = [&](std::array<binding, 3> next, unsigned handle)
	{
		for (unsigned i = 0; i < current.size(); ++i)
		{
			if (current[i] != next[i]) dirty[i] = true;
		}
		current = next;
		if (auto hit = cache.find(7, 3, current)) return hit;
		for (unsigned i = 0; i < current.size(); ++i)
		{
			if (dirty[i]) committed[i] = current[i];
		}
		assert(committed == current);
		dirty.fill(false);
		cache.remember(7, 3, current, handle);
		return handle;
	};
	dirty.fill(true);
	assert(draw(a, 1) == 1);
	assert(draw(b, 2) == 2);
	assert(draw(a, 3) == 1);
	++a[1][1];
	assert(draw(a, 4) == 4);
}
