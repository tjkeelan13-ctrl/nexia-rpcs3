#include "uwp_spu_cache.h"
#include <cassert>
#include <random>
#include <utility>

int main()
{
	using namespace uwp_spu;
	// Check worker selection for both measured cache sizes, tight or
	// invalid memory samples, custom reservations and manual settings.
	constexpr std::uint64_t mb = 1ull << 20;
	constexpr auto workers = [](std::size_t count, unsigned baseline = 6, unsigned cpu = 8,
		std::uint64_t used = 1640ull << 20, std::uint64_t limit = 5120ull << 20, unsigned reserve = 1280,
		unsigned job = 128, mode policy = mode::gameplay, bool limited = false)
	{
		return startup_workers(policy, limited, count, baseline, cpu, used, limit, reserve, job);
	};
	static_assert(workers(3733) == 8 && workers(3908) == 8);
	static_assert(workers(0) == 6 && workers(255) == 6 && workers(256) == 8);
	static_assert(workers(3733, 6, 7) == 6);
	static_assert(workers(3733, 6, 8, 0) == 6 && workers(3733, 6, 8, 1, 0) == 6);
	static_assert(workers(3733, 6, 8, 5120 * mb) == 6 && workers(3733, 6, 8, 5121 * mb) == 6);
	static_assert(workers(3733, 6, 8, 2304 * mb) == 8 && workers(3733, 6, 8, 2304 * mb + 1) == 6);
	static_assert(workers(3733, 6, 8, 2305 * mb, 5120 * mb, 0, 0) == 6);
	static_assert(workers(3733, 6, 8, 1640 * mb, 5120 * mb, 2048) == 6);
	static_assert(workers(3733, 6, 8, 1640 * mb, 5120 * mb, 1280, 256) == 6);
	for (const auto policy : {mode::gameplay, mode::quick, mode::standard})
	{
		for (unsigned n = 1; n <= 8; ++n)
		{
			assert(workers(3733, n, 8, 1640 * mb, 5120 * mb, 1280, 128, policy, true) == n);
			assert(workers(3733, n, 8, 1640 * mb, 5120 * mb, 1280, 128, policy) ==
				(n == 6 && policy != mode::standard ? 8 : n));
		}
	}
	for (const auto id : {"BCUS98148", "BCUS98372"})
	{
		assert(startup_workers(mode::gameplay, false, 3733, 6, 8, 1500 * mb, 5120 * mb, 1280, 128, id) == 6);
		assert(startup_workers(mode::quick, false, 3908, 6, 8, 1500 * mb, 5120 * mb, 1280, 128, id) == 8);
		assert(startup_workers(mode::gameplay, true, 3908, 4, 8, 1500 * mb, 5120 * mb, 1280, 128, id) == 4);
	}
	static_assert(startup_workers(mode::gameplay, false, 3908, 6, 8, 1500 * mb, 5120 * mb, 1280, 128, "OTHER") == 8);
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
