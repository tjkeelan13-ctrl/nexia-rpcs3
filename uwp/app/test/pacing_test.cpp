#include "uwp_pacing.h"
#include <cassert>
#include <thread>

int main()
{
	using namespace uwp_pacing;
	begin("BCUS98148", "LittleBigPlanet");
	assert(active);
	begin("BCUS98245", "LittleBigPlanet 2");
	assert(active);
	begin("BCUS98362", "LittleBigPlanet 3");
	assert(active);
	standard = true;
	begin("BCUS98148", "LittleBigPlanet");
	assert(!active);
	standard = false;
	begin("BCUS98148", "LittleBigPlanet Karting");
	assert(!active);
	begin("", "LittleBigPlanet");
	assert(!active);

	// A store can write one byte of the label or an entire DMA range.
	// Adjacent, empty and wrapped ranges must not wake another wait.
	static_assert(!overlaps_label(0, 0, 16));
	static_assert(overlaps_label(0x2000, 0x1ff0, 17));
	static_assert(overlaps_label(0x2000, 0x2003, 1));
	static_assert(overlaps_label(0x2000, 0x2000, 4));
	static_assert(!overlaps_label(0x2000, 0x2000, 0));
	static_assert(!overlaps_label(0x2000, 0x2004, 4));
	static_assert(!overlaps_label(0x2000, 0x1ff0, 16));
	static_assert(!overlaps_label(1, UINT32_MAX, 4));
	{
		label_watch watch;
		assert(!watched_label && watch.arm(0x2000));
		assert(!watch.arm(0x2000));
		std::thread writer([]() { assert(overlaps_label(static_cast<word>(watched_label.load()), 0x2000, 16)); });
		writer.join();
	}
	assert(!watched_label);
	producer_budget producer_test;
	assert(!producer_test.take(1));
	for (unsigned i = 0; i < 4; ++i)
	{
		producer_test.signaled(10);
		for (unsigned j = 0; j < 4; ++j) assert(producer_test.take(10));
		assert(!producer_test.take(10));
	}
	producer_test.signaled(20);
	assert(!producer_test.take(33'342) && producer_test.take(33'343) && !producer_test.take(50'020));
	{
		label_watch watch;
		wait_clock signals;
		timings results;
		const us crossing = us{UINT32_MAX} - 30'000;
		signals.enter(crossing, false, true);
		watch.arm(0x2000);
		note_write(0x2004, crossing + 2); // stale writer
		note_write(0x2000, crossing + 31'000);
		note_write(0x2000, crossing + 32'000);
		signals.leave(results, crossing + 32'100);
		assert(prior_signaler == 0x2000 && results.waits.observed == 1);
		assert(results.waits.before_max == 31'000 && results.waits.after_max == 1100);
		assert(results.waits.before_late == 1 && results.waits.after_late == 1);
	}

	// A pending interrupt only asks the renderer to check again. It cannot
	// release an unsatisfied semaphore, even after a long wait.
	wait_policy p;
	assert(p.next(100, 99, 200, true, false, false, false, true) == step::monitor);
	assert(p.next(100, 100, 200, true, false, false, false, true) == step::sleep);
	assert(p.next(100, 100, 200, true, true, false, false, true) == step::monitor);
	assert(p.next(100, 100, 200, true, false, true, false, true) == step::complete);
	assert(p.next(100, 100, 200, true, false, false, true, true) == step::retry);
	for (const bool hw : {false, true})
	for (const bool flip : {false, true})
	for (const bool interrupted : {false, true})
	for (const unsigned age : {0u, 999u, 1000u, 3999u, 4000u, 200'000u})
	{
		assert(p.next(age, age, 200, hw, flip, true, interrupted) == step::complete);
		const auto result = p.next(age, age, 200, hw, flip, false, interrupted);
		assert(result != step::complete);
		if (interrupted) assert(result == step::retry);
		else if (age < 1000) assert(result == step::monitor);
		else if (hw && !flip && age < 4000) assert(result == step::monitor);
		else assert(result == step::sleep);
	}
	assert(p.next(5000, 5000, 0, false, false, false, false) == step::monitor);
	assert(p.next(5000, 1500, 100, true, false, false, false) == step::sleep);

	// Adjacent waits share a budget. An early wake still spends the slot.
	p = {};
	for (unsigned i = 0; i < 40; ++i)
		assert(p.next(1000 + i, 1000, 200, true, false, false, false) == step::monitor);
	assert(p.next(34'332, 1100, 200, true, false, false, false) == step::sleep);
	assert(p.next(34'333, 1100, 200, true, false, false, false) == step::monitor);

	// A submit inside the renderer callback divides one ongoing wait into
	// two segments. The previous segment must not inflate the next frame.
	auto& timer = uwp_pacing::clock;
	timer.enter(100, true, true);
	timer.service(130);
	auto a = snapshot(200);
	assert(a.semaphore == 100 && a.waits.count == 1 && a.waits.longest == 100);
	assert(a.waits.service == 70 && a.waits.flip == 100 && a.waits.hardware);
	timer.resumed(work, 220);
	timer.woke(work, 1500, true);
	timer.leave(work, 1740);
	timer.enter(1800, false, true);
	timer.service(1805);
	timer.resumed(work, 1810);
	timer.woke(work, 300, false);
	timer.leave(work, 2110);
	auto b = snapshot(3000);
	assert(b.semaphore == 1950 && b.waits.count == 2 && b.waits.longest == 1540);
	assert(b.waits.service == 25 && b.waits.flip == 1540 && b.waits.longest_sleep == 1500);
	assert(b.waits.sleeps == 2 && b.waits.slept == 1800 && b.waits.signals == 1);
	auto c = snapshot(4000);
	assert(c.semaphore == b.semaphore && !c.waits.count && !c.waits.slept && !c.waits.service);
	timer.enter(5000, false, false);
	timer.leave(work, 5000);
	assert(!snapshot(5000).waits.count);

	record_read(1999);
	assert(!snapshot(6000).longest_read);
	std::thread reader([] { record_read(21'000); });
	record_read(2'000);
	reader.join();
	work.fifo = 1234;
	const auto measured = snapshot(7000);
	assert(measured.longest_read == 21'000 && measured.fifo == 1234);
	assert(!snapshot(8000).longest_read && snapshot(9000).fifo == 1234);
	record_read(UINT64_MAX);
	assert(snapshot(10'000).longest_read == UINT32_MAX);
	record_read(3000);
	begin("BCUS98148", "LittleBigPlanet");
	assert(snapshot(11'000).enabled && !snapshot(12'000).longest_read);
}
