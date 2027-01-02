// Deterministic guest dependency model. This runs the real writer guard,
// not a PS3 game. Compare the same generated schedule with/without the
// new MIX cap. An event-driven writer may not be able to finish until
// the guest gets its next MIX event; a polling writer remains independent.
#include "uwp_audio.h"
#include <cassert>
#include <cstdio>

using namespace uwp_continuity;
constexpr us period = 5333;
constexpr us initial_depth = 180'000;

struct result
{
	us hold{};
	bool supplied{};
	unsigned polls{};
};

static result trial(bool capped, bool event_driven, us last_mix, us start,
	us ready_after, bool pressure = false, us reserve = initial_depth)
{
	writer_guard guard;
	counters stats;
	for (unsigned i = 1; i <= 10; ++i)
		guard.finish(i * period, 3, 0, 3, stats);
	mix_dependency_budget dependency;
	us now = start;
	unsigned polls = 0;
	bool supplied = false;
	for (;;)
	{
		const us elapsed = now - start;
		supplied = elapsed >= ready_after;
		const word holes = supplied ? 0 : 2;
		const auto deadline = capped ? dependency.observe(now, last_mix, period, event_driven, true) : 0;
		const auto depth = reserve > elapsed ? reserve - elapsed : 0;
		if (!guard.check(now, depth, 3, holes, 0, pressure, true, stats, !event_driven, deadline))
			break;
		// A single guest slot is held. No duplicate MIX or fake PCM.
		now += 500;
		assert(++polls < 300);
	}
	guard.finish(now, 3, supplied ? 0 : 2, supplied ? 3 : 1, stats);
	assert(stats.read()[returned_sound] == (supplied && polls ? 1u : 0u));
	return {now - start, supplied, polls};
}

int main()
{
	unsigned blocked = 0, independent = 0, recovered = 0, tradeoffs = 0;
	us worst_old = 0, worst_new = 0;
	for (unsigned i = 0; i < 256; ++i)
	{
		const us age = period + (i * 7919u % 160'000);
		const us start = 200'000, last = start - age;
		// This worker cannot produce until the next MIX: letting it
		// wait for 120 ms cannot recover audio in this model.
		const auto old = trial(false, true, last, start, 1'000'000);
		const auto next = trial(true, true, last, start, 1'000'000);
		assert(!old.supplied && !next.supplied);
		assert(next.hold <= old.hold && next.hold <= 24'500);
		worst_old = std::max(worst_old, old.hold);
		worst_new = std::max(worst_new, next.hold);
		++blocked;

		const us arrival = i * 3571u % 115'000;
		const auto a = trial(false, false, last, start, arrival);
		const auto b = trial(true, false, last, start, arrival);
		assert(a.hold == b.hold && a.supplied == b.supplied && a.polls == b.polls);
		++independent;

		const auto fast = trial(true, true, last, start, 2000);
		assert(fast.supplied);
		++recovered;

		// An event-driven writer may also simply be late. Report the
		// trade-off rather than claiming the short cap restores every word.
		const auto delayed = trial(true, true, last, start, arrival);
		const auto original = trial(false, true, last, start, arrival);
		assert(delayed.hold <= original.hold);
		tradeoffs += original.supplied && !delayed.supplied;
		assert(!trial(true, true, last, start, 10'000, true).hold);
		assert(!trial(true, true, last, start, 10'000, false, 26'000).hold);
	}
	std::printf("MIX-dependent blocked schedules: %u; max hold %llu -> %llu us\n",
		blocked, static_cast<unsigned long long>(worst_old), static_cast<unsigned long long>(worst_new));
	std::printf("Independent polling schedules unchanged: %u; quick arrivals recovered: %u\n", independent, recovered);
	std::printf("Independently late event-driven schedules losing recovery opportunity: %u\n", tradeoffs);
}
