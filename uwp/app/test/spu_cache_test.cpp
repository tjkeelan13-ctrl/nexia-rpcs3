#include "uwp_spu_cache.h"
#include <cassert>
#include <random>
#include <utility>

int main()
{
	using namespace uwp_spu;
	assert(!startup_batch::batched());
	for (const auto policy : {mode::gameplay, mode::quick, mode::standard})
	{
		startup_batch batch(policy);
		startup_batch::binding bind(batch);
		assert(startup_batch::batched() == (policy != mode::standard));
		assert(startup_batch::quick() == (policy == mode::quick));
	}
	assert(!startup_batch::batched());

	// An earlier register pass can erase a store and restart the scan.
	// Check order, duplicate visits and empty registers against a full scan.
	struct block { std::array<bool, 128> store{}; };
	std::mt19937 rng(0x67);
	for (const unsigned count : {1u, 15u, 16u, 77u, 504u})
	{
		std::vector<block> blocks(count);
		std::vector<std::pair<unsigned, block*>> queue;
		for (unsigned n = 0; n < count; ++n)
		{
			queue.emplace_back(n * 4, &blocks[n]);
			for (auto& value : blocks[n].store) value = rng() % 13 == 0;
			blocks[n].store[0] = true;
			blocks[n].store[1] = false;
		}
		std::shuffle(queue.begin(), queue.end(), rng);
		store_writers<block, 128> index;
		for (unsigned pass = 0; pass < 6; ++pass)
		{
			for (unsigned reg = 0; reg < 128; ++reg)
			{
				std::vector<block*> expected, actual;
				for (const auto& entry : queue)
					if (entry.second->store[reg]) expected.push_back(entry.second);
				for (auto* b : index.get(reg, queue))
					if (b->store[reg]) actual.push_back(b);
				assert(actual == expected);
				for (auto* b : actual)
					if (rng() % 3 == 0) b->store[reg] = false;
			}
		}
	}
}
