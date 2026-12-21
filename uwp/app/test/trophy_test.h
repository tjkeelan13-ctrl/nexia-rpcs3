#pragma once

#include "uwp_trophy.h"
#include <cassert>

inline void trophy_test()
{
	using namespace uwp_trophy;
	using report = std::array<word, 2>;
	constexpr auto stalled = [](word game)
	{
		wide wait = 0;
		for (word i = 1; i <= 100; ++i)
			wait += 2'000'000 / 100 + grace_us(game, i, i == 100);
		return wait;
	};
	static_assert(stalled(0) == 7'000'000 && stalled(1) == 7'000'000 && stalled(5) == 7'000'000);
	static_assert(stalled(2) == 2'150'000 && stalled(3) == 2'150'000 && stalled(4) == 2'150'000);
	static_assert(grace_us(4, 1, false) == 50'000 && grace_us(4, 2, false) == 50'000);
	static_assert(grace_us(4, 3, false) == 0 && grace_us(4, 100, true) == 50'000);

	observer trace;
	assert(trace.read() == report{});
	const auto first = trace.begin(10);
	trace.advance(first, phase::header, 20);
	trace.advance(first, phase::install, 30);
	assert((trace.read(130) == report{100, 0x13000014}));
	trace.advance(first, phase::user, 230);
	trace.advance(first, phase::sync, 235);
	trace.advance(first, phase::callbacks, 240);
	trace.backlog(first, 5);
	trace.backlog(first, 1);
	assert((trace.read(245) == report{200 | (5u << 16), 0x1605001e}));
	trace.advance(first, phase::done, 2240);
	trace.advance(first, phase::idle, 2250);
	assert((trace.read(5000) == report{200 | (2000u << 16), 0x1705001e}));
	const auto second = trace.begin(2300);
	trace.backlog(first, 50);
	trace.advance(second, phase::idle, 2305);
	assert((trace.read(5000) == report{0, 0x29000005}));
	trace.reset();
	trace.advance(second, phase::done, 5001);
	assert(trace.read() == report{});
	for (word i = 0; i < 20; ++i) trace.begin(10);
	const auto last = trace.begin(10);
	trace.advance(last, phase::callbacks, 70010);
	trace.backlog(last, 512);
	assert((trace.read(140010) == report{0xffff0000, 0xf6ffffff}));
}
