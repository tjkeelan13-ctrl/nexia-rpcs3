#include "uwp_retirement.h"
#include "uwp_output.h"
#include "uwp_graphics.h"
#include "uwp_compile_work.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>

int main()
{
	// Sustained pressure only, per-renderer budget, and balanced waiters
	// through success, early stop and nested compiler lifetimes.
	uwp_graphics::optimizer_relief relief{};
	{
		uwp_work::optimizer_wait a;
		a.begin();
		a.begin();
		assert(uwp_work::memory_waiters == 1 && uwp_work::memory_stalls == 1);
		{
			uwp_work::optimizer_wait b;
			b.begin();
			assert(uwp_work::memory_waiters == 2);
		}
		assert(uwp_work::memory_waiters == 1);
	}
	assert(uwp_work::memory_waiters == 0 && uwp_work::memory_stalls == 2);
	assert(!relief.target(false, 512, 4, 10));
	assert(!relief.target(true, 512, 4, 400'000));
	assert(!relief.target(true, 512, 0, 800'000));
	assert(!relief.target(true, 512, 4, 900'000));
	assert(!relief.target(true, 512, 4, 1'149'999));
	assert(relief.target(true, 512, 4, 1'150'000) == 256);
	assert(!relief.target(true, 512, 4, 5'999'999));
	assert(!relief.target(true, 512, 4, 6'150'000));
	assert(relief.target(true, 512, 4, 6'400'000) == 192);
	assert(!relief.target(true, 512, 4, 20'000'000));
	assert(!relief.target(true, 512, 4, 21'000'000));
	uwp_graphics::optimizer_relief fresh{};
	assert(!fresh.target(true, 0, 1, 1));
	assert(!fresh.target(true, 256, 1, 900'000));
	assert(!fresh.target(true, 512, 1, 1'000'000));
	assert(fresh.target(true, 512, 1, 1'250'000) == 256);
	using uwp_output::choose;
	using uwp_output::paired_glass;
	static_assert(paired_glass("BCUS98148", false));
	static_assert(!paired_glass("BCUS98148", true));
	static_assert(!paired_glass("BCUS98372", false));
	static_assert(!paired_glass("", false));
	static_assert(std::string_view(uwp_output::classic_glass_marker) != "lbp1_glass");
	assert(!uwp_output::classic_lbp1.load());
	static_assert(choose(false,false).height == 1080 && !choose(false,false).direct);
	static_assert(choose(true,true).width == 1920 && !choose(true,true).direct);
	static_assert(choose(true,false).width == 1280 && choose(true,false).direct);
	static_assert(choose(true,false).height == 720);

	// Differential test of the Xbox primary chain against .30's 511-buffer
	// pass. Keep out-of-order completions, hard sync and wrapping pending work.
	constexpr unsigned count = 512;
	uwp_vk::retirement<count> work;
	std::array<unsigned, count> reference{}, actual{};
	unsigned old_checks = 0, new_checks = 0;
	for (unsigned step = 1; step <= 24'000; ++step)
	{
		const unsigned prev = (step - 1) % count, current = step % count;
		actual[prev] = reference[prev] = step + (step % 1009 == 0 ? 525 : (step % 7));
		actual[current] = reference[current] = 0;
		work.advance(prev, current);
		// A hard sync may complete the current recording before moving on.
		if (step % 13 == 0) reference[prev] = actual[prev] = 0;
		for (unsigned i = 0; i < count; ++i)
		{
			if (i == current) continue;
			++old_checks;
			if (reference[i] <= step) reference[i] = 0;
		}
		work.visit([&](std::size_t i)
		{
			++new_checks;
			assert(i != current);
			if (actual[i] > step) return false;
			actual[i] = 0;
			return true;
		});
		assert(reference == actual);
	}
	std::printf("24,000 switches: %u vs %u buffer checks, identical outstanding work\n", old_checks, new_checks);
	assert(new_checks < old_checks / 50);
}
