#include "uwp_retirement.h"
#include "uwp_output.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>

int main()
{
	using uwp_output::choose;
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
