#include "uwp_couch.h"
#include "uwp_frame_timing.h"
#include "uwp_xmb.h"

#include <cassert>
#include <memory>
#include <thread>
#include <vector>

int main()
{
	using namespace uwp_xmb;
	static_assert(workers(52, 6, false) == 6);
	static_assert(workers(52, 6, true) == 2);
	static_assert(workers(52, 2, true) == 1);
	static_assert(workers(1, 6, false) == 1);
	static_assert(workers(0, 6, true) == 0);
	static_assert(workers(8, 1, false) == 1);
	assert(!background_enabled(false, false, false));
	assert(background_enabled(true, false, false));
	assert(!background_enabled(true, true, false));
	assert(!background_enabled(true, false, true));
	for (unsigned bits = 0; bits < 16; ++bits)
		assert(quick_mode(bits & 1, bits & 2, bits & 4, bits & 8) == (bits == 3));

	// Reuse old objects on upgrade. Never hand quick code to a normal game.
	for (unsigned mode = 0; mode < 8; ++mode)
	{
		const bool quick = mode & 1, old = mode & 2, fast = mode & 4;
		std::string name = "v9-example.obj";
		auto result = load_object(name, quick, [&](const std::string& key) -> std::unique_ptr<int>
		{
			if (key == "v9-example.obj" && old) return std::make_unique<int>(1);
			if (key == "xmb1-v9-example.obj" && fast) return std::make_unique<int>(2);
			return {};
		});
		assert((result ? *result : 0) == (quick && fast ? 2 : old ? 1 : 0));
		assert(name.starts_with(prefix) == (quick && (fast || !old)));
	}

	{
		startup session(true);
		assert(phase == stage::analyzing && !measured);
		constexpr std::uint64_t mib = 1ull << 20;
		assert(!budget.reserve(mib, 4100 * mib, 5120 * mib, 1280 * mib));
		assert(!budget.reserve(mib, 1800 * mib, 0, 1280 * mib));
		assert(!budget.reserve(33 * mib, 1800 * mib, 5120 * mib, 1280 * mib));
		std::vector<std::thread> pool;
		std::atomic<unsigned> copies{};
		for (unsigned i = 1; i <= 6; ++i)
			pool.emplace_back([&, i]
			{
				record_workers(i);
				while (budget.reserve(mib, 1800 * mib, 5120 * mib, 1280 * mib))
					++copies;
			});
		for (auto& t : pool) t.join();
		assert(copies == 32 && budget.used == readback_budget::cap && peak_workers == 6);
		session.finish(23);
	}
	assert(phase == stage::idle && measured && seconds == 23);
	{ startup game(false); }
	assert(measured && peak_workers == 6);
	{ startup aborted(true); }
	assert(!measured && phase == stage::idle && !budget.used && !peak_workers);

	uwp_couch::pads pads{};
	uwp_couch::pause_hold hold;
	pads[0] = {true, false, true};
	assert(!hold.poll(pads, false, 0));
	pads[0].combo = false;
	pads[1] = {true, false, true};
	assert(!hold.poll(pads, false, 900));
	assert(!hold.poll(pads, false, 1001));
	assert(hold.poll(pads, false, 1900));
	assert(!hold.poll(pads, false, 2900));
	assert(!hold.poll(pads, true, 3000));
	assert(!hold.poll(pads, true, 4500));
	std::array<unsigned, 4> slots{10, 20, 0, 40}, packets{1,2,3,4}, times{5,6,7,8};
	assert(!uwp_couch::make_first(slots, packets, times, 2));
	assert(!uwp_couch::make_first(slots, packets, times, 4));
	assert(uwp_couch::make_first(slots, packets, times, 1));
	assert(slots[0] == 20 && slots[1] == 10 && slots[3] == 40);
	assert(times[0] == 0 && times[1] == 0 && packets[0] == 2 && packets[1] == 3);

	uwp_timing::meter timing;
	for (unsigned i = 0; i <= 900; ++i)
		timing.frame(1 + i * 1'000'000ull / 30);
	assert(timing.first.fps() == 30.0 && timing.first.count == 900);
	assert(timing.recent.fps() == 30.0 && timing.recent.slow == 0);
	timing.gap();
	timing.frame(100'000'000);
	timing.frame(100'080'000);
	assert(timing.current.longest == 80'000 && timing.current.slow == 1);
	assert(timing.first.count == 900);
}
