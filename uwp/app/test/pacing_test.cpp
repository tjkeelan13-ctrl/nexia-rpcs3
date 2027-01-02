#include "uwp_pacing.h"
#include "uwp_shader_cache.h"
#include "uwp_yield.h"
#include <cassert>
#include <thread>

static void check_reservation_pressure()
{
	using namespace uwp_pacing;
	const auto before = assist_snapshot();
	record_lr_park(true, 999, true);
	record_lr_park(true, 1'000, true);
	record_lr_park(true, 2'010, false);
	record_lr_park(false, 4'000, true);
	record_lr_park(true, static_cast<us>(-1), true);
	const auto after = assist_snapshot();
	assert(after[label_parks] - before[label_parks] == 2 && after[other_parks] - before[other_parks] == 1);
	assert(after[label_unchanged] - before[label_unchanged] == 1 && after[label_park_time] - before[label_park_time] == 3'010);
	standard = true;
	begin("ANOTHER", "");
	for (word i = 0; i < 8; ++i) label_pressure.observe(50'000);
	assert(!reservation_adaptive());
	// Older installs may have saved Standard. The tested discs ignore it.
	begin("BCUS98372", "");
	for (word i = 0; i < 8; ++i) label_pressure.observe(100);
	assert(reservation_adaptive() && standard);
	standard = false;
	begin("ANOTHER", "");
	assert(!reservation_adaptive());
	label_pressure.observe(21'000);
	label_pressure.observe(20'000);
	label_pressure.observe(21'000);
	label_pressure.observe(21'000);
	assert(!reservation_adaptive());
	label_pressure.observe(21'000);
	assert(reservation_adaptive());
	for (word i = 0; i < 3; ++i) label_pressure.observe(100);
	assert(reservation_adaptive());
	label_pressure.observe(100);
	assert(!reservation_adaptive());
	for (word i = 0; i < 4; ++i) label_pressure.observe(50'000);
	assert(reservation_adaptive());
	end_session();
	assert(!reservation_adaptive());
}

static void check_late_label()
{
	using namespace uwp_pacing;
	constexpr word address = 0x60200020;
	standard = false;
	begin("BCUS98148", "");
	label_pressure.observe(4'966); // a real fast write must preserve the option
	const auto baseline = label_pressure.state.load();
	{
		// Replay an unstamped 109 ms wait in ~1 ms parks. Help only
		// within one frame of exceeding the sync target. Never satisfy it.
		label_watch watch;
		assert(watch.arm(address, true));
		for (us age = 5'000; age <= 109'000; age += 1'000)
		{
			watch.after_park(500'000 + age, age, 1'000, false);
			assert(reservation_adaptive() == (age >= 30'000 && age < 63'333));
			assert(signal_pending() && watched_label == address);
		}
		assert(label_pressure.state == baseline);
	}
	for (unsigned reason = 0; reason < 3; ++reason)
	{
		label_watch watch;
		assert(watch.arm(address, true));
		watch.after_park(30'000, 30'000, 30'000, false); // preemption
		watch.after_park(31'000, 31'000, 200, false);
		watch.after_park(32'000, 32'000, 1'000, true); // renderer work
		watch.after_park(33'000, 33'000, 1'000, false);
		assert(!reservation_adaptive());
		watch.after_park(34'000, 34'000, 1'000, false);
		assert(reservation_adaptive());
		if (reason == 0) continue; // early stop
		if (reason == 1) assert(note_write(address, 34'001));
		else need_audio(34'001);
		watch.after_park(35'000, 35'000, 1'000, reason == 1);
		assert(!reservation_adaptive());
		watch.after_park(45'000, 45'000, 1'000, false);
		assert(!reservation_adaptive());
	}
	assert(!watched_label && label_pressure.state == baseline);
	for (std::string_view id : {"BCUS98148", "BCUS98372", "ANOTHER"})
	{
		begin(id, "");
		label_watch watch;
		// On LBP1 a known writer or custom backoff opts out.
		assert(watch.arm(address, id != "BCUS98148"));
		watch.after_park(31'000, 31'000, 1'000, false);
		watch.after_park(32'000, 32'000, 1'000, false);
		assert(reservation_adaptive() == assist_lbp2.load());
		assert(!(label_pressure.state.load() & reservation_pressure::temporary));
	}
	end_session();
}

static void check_shared_relay()
{
	using namespace uwp_pacing;
	reservation_assist a;
	constexpr word line = 128;
	std::atomic<us> slots[4]{};
	slots[0] = line + 1;
	slots[1] = (us{32} << 32) | 256 | 3;
	slots[2] = 2; // cleared registration
	us now = 100;
	std::atomic<word> notifications{};
	const auto before = assist_snapshot();
	auto relay = [&](us stamp)
	{
		a.relay(line, 128, stamp, slots, [&] { return now; }, [&] { ++notifications; return true; });
	};
	relay(256); // no other waiter on the exact line
	slots[3] = (us{15} << 32) | line | 1;
	relay(128 | 64); // a lock is not a generation advance
	assert(!notifications);
	std::array<std::thread, 6> readers;
	for (auto& t : readers) t = std::thread([&] { relay(256); });
	for (auto& t : readers) t.join();
	assert(notifications == 1 && a.prompt(now)); // producer allowance is independent
	now += 124;
	relay(384);
	assert(notifications == 1);
	++now;
	slots[3] = 0;
	slots[0] = line + 2;
	relay(0);
	assert(notifications == 2);
	a.reset();
	relay(256);
	const auto after = assist_snapshot();
	assert(notifications == 3 && after[relay_wakes] - before[relay_wakes] == 3);
	assert(after[relay_checks] - before[relay_checks] == 9);
	assert(after[relay_limited] - before[relay_limited] == 6);
}

static void check_reclaimed_time()
{
	using namespace uwp_pacing;
	for (word duration : {0u, 1u, 10u, 18u, 25u, 41u, 50u, 55u})
	{
		reservation_assist a;
		const auto before = assist_snapshot();
		us now = 10;
		word probes = 0;
		bool hit = false;
		while (a.check(128, [&] { return now; }, [] { return true; }, [&] { return hit; },
			[&](word) { ++probes; now += duration; hit = true; }, [] {}))
		{
			assert(probes <= 2 * a.credits);
			hit = false;
		}
		const auto after = assist_snapshot();
		assert(!a.remaining && probes == a.credits + after[reclaimed_slices] - before[reclaimed_slices]);
		if (duration <= a.slice) assert(probes * duration <= a.credits * a.slice);
		if (duration >= a.slice) assert(probes == a.credits);
		if (duration <= 25) assert(probes >= 199);
		now += 33'333;
		assert(a.check(128, [&] { return now; }, [] { return true; }, [&] { return hit; },
			[&](word slice) { now += slice; hit = true; }, [] {}));
		assert(a.remaining == a.credits - 1 && a.reclaim_left == a.credits && !a.spare_us);
	}
}

static void check_lbp2_waiters()
{
	using namespace uwp_pacing;
	struct slot
	{
		us value{}, race{};
		us load() const { return value; }
		bool compare_and_swap_test(us expected, us replacement)
		{
			if (race) { value = race; race = 0; }
			if (value != expected) return false;
			value = replacement;
			return true;
		}
	};
	constexpr us key = (us{0x1234} << 32) | 128;
	constexpr us other = (us{0x5678} << 32) | 128;
	slot entries[3]{};
	entries[0].value = other + 1;
	assert(retry_waiter_registration(key, entries) == 2 && entries[2].value == key + 1);
	assert(entries[0].value == other + 1 && !entries[1].value);
	entries[2].race = key + 2; // another reader joined during the attempt
	assert(retry_waiter_registration(key, entries) == 2 && entries[2].value == key + 3);
	entries[2].race = other + 3;
	assert(retry_waiter_registration(key, entries) == 3 && entries[2].value == other + 3);
	entries[1].value = key + 127;
	assert(retry_waiter_registration(key, entries) == 3 && entries[1].value == key + 127);
	entries[1].value = 0;
	entries[1].race = other + 1; // last free entry lost
	assert(retry_waiter_registration(key, entries) == 3 && entries[1].value == other + 1);
	assert(retry_waiter_registration(key, entries) == 3); // genuinely full
}

static void check_lbp2_progress()
{
	using namespace uwp_pacing;
	reservation_assist a;
	us now = 100, generation = 128, current = generation;
	word direct = 0, signal = 0, turn = 0;
	bool advance = false, signalled = false;
	auto clock = [&] { return now; };
	auto pending = [] { return true; };
	auto changed = [&] { return stamp_changed(generation, current) || signalled; };
	auto watch = [&](word duration)
	{
		monitor_reservation(turn++, duration, generation, [&] { return current; },
			[&](us observed, word slice)
			{
				assert(observed == current);
				++direct;
				now += slice;
				if (advance) current += 128;
			}, [&](word slice) { ++signal; now += slice; });
	};
	auto run = [&]
	{
		turn = 0;
		return a.check(128, clock, pending, changed, watch, [] {}, generation);
	};
	const auto before = assist_snapshot();
	assert(!run() && direct == 2 && signal == 2);
	current = generation = 128 | 64; // temporary lock cannot reopen the line
	assert(!run() && direct == 2 && signal == 2);
	current = generation = 256;
	advance = true;
	assert(run() && direct == 3 && signal == 2 && !signalled);
	assert(a.remaining == a.credits - 5 && a.redirects_left == a.redirect_limit - 1);
	const auto after = assist_snapshot();
	assert(after[generation_retries] == before[generation_retries] + 1);
	assert(after[generation_hits] == before[generation_hits] + 1);
	assert(after[direct_monitors] == before[direct_monitors] + 3);
	assert(after[direct_changes] == before[direct_changes] + 1);

	// A stamp change already visible before the hardware wait needs no probe.
	turn = 0;
	watch(50);
	assert(direct == 3 && signal == 2);
	// On alternate slices a data-only notification still gets through.
	monitor_reservation(1, 50, generation, [&] { return current; },
		[](us, word) { assert(false); }, [&](word) { signalled = true; });
	assert(signalled);

	// Stamp churn cannot reset or exceed either cap, even over wrap.
	a.reset();
	signalled = advance = false;
	current = generation = ~us{127};
	assert(!run());
	for (unsigned i = 0; i < a.redirect_limit / 2; ++i)
	{
		generation += 128;
		current = generation;
		assert(!run() && turn == 2);
	}
	assert(!a.redirects_left && a.remaining == a.credits - 4 - a.redirect_limit);
	generation += 128;
	current = generation;
	assert(!run() && turn == 0);
	assert(assist_snapshot()[budget_skips] == before[budget_skips] + 1);
	now += 33'333;
	assert(!run() && turn == 4 && a.remaining == a.credits - 4);
}

static void check_lbp2_assist()
{
	using namespace uwp_pacing;
	standard = true;
	for (unsigned pass = 0; pass < 2; ++pass)
	{
		begin("BCUS98372", "");
		assert(active && assist_lbp2 && reservation_adaptive() && prioritize_scene);
		begin("BCUS98148", "");
		assert(active && !assist_lbp2 && !reservation_adaptive() && prioritize_scene);
		begin("BCUS98119", "");
		assert(!active && !assist_lbp2 && !prioritize_scene);
		begin("BCUS98362", "LittleBigPlanet 3");
		assert(!active && !assist_lbp2 && standard);
		begin("", "");
		assert(!active && !assist_lbp2);
	}
	standard = false;
	begin("BCUS98119", "");
	assert(active && prioritize_scene && !assist_lbp2 && !reservation_adaptive());
	end_session();
	assert(!prioritize_scene);
	begin("OTHER", "");
	assert(active && prioritize_scene && !assist_lbp2);
	begin("BCUS98372", "");
	assert(active && assist_lbp2 && !signal_pending());

	reservation_assist a;
	us now = 100;
	unsigned monitors = 0, checked = 0;
	bool hit = false;
	auto clock = [&] { return now; };
	auto pending = [] { return signal_pending(); };
	auto changed = [&] { return hit; };
	auto wait = [&](word duration) { now += duration; ++monitors; };
	auto scan = [&] { ++checked; };
	auto run = [&] { return a.check(128, clock, pending, changed, wait, scan); };
	need_audio(now);
	assert(!run() && !monitors); // audio alone never uses the new budget
	watched_label = 128;
	assert(!run() && monitors == 4 && checked == 1);
	assert(!run() && monitors == 4); // back off on a miss
	now += 250;
	assert(a.check(128, clock, pending, changed, wait, [&] { hit = true; }));
	assert(monitors == 6 && a.lines[a.bucket(128)].productive && a.remaining == a.credits - 6);
	hit = false;
	assert(!run() && monitors == 14);
	now = 50'000;
	assert(!a.check(128, clock, pending, changed, [&](word)
	{
		// A second SPU cannot queue behind the helper.
		std::thread contender([&] { assert(!run()); });
		contender.join();
		watched_label = (us{1} << 32) | 128;
	}, scan));
	assert(monitors == 14 && a.remaining == a.credits - 1);
	watched_label = 128;
	now = 100'000;
	assert(!a.check(128, clock, pending, changed, [&](word) { now += 5'000; }, scan));
	assert(a.remaining == a.credits - 1); // preemption does not extend a check
	a.reset();
	for (unsigned i = 0; i < a.credits; ++i)
	{
		hit = false;
		assert(a.check(128, clock, pending, changed, [&](word duration) { now += duration; hit = true; }, scan));
	}
	assert(!run() && !a.remaining); // full waits still exhaust the original allowance
	assert(a.prompt(now) && !a.prompt(now) && !a.prompt(now + 124) && a.prompt(now + 125));
	a.reset();
	assert(a.prompt(now) && run());

	a.reset();
	hit = false;
	const auto before = assist_snapshot();
	assert(!run()); // miss on line 128
	assert(!run()); // same line still backs off
	assert(a.check(256, clock, pending, changed, [&](word duration)
	{
		wait(duration);
		hit = true;
	}, scan));
	assert(!run()); // another line's success does not clear the first cooldown
	const auto after = assist_snapshot();
	assert(after[cooldown_skips] == before[cooldown_skips] + 2);
	assert(after[redirected_checks] == before[redirected_checks] + 1);
	assert(after[redirected_hits] == before[redirected_hits] + 1);
	assert(a.remaining == a.credits - 5 && a.redirects_left == a.redirect_limit - 1);

	// Rotating cold misses cannot consume the rest of the shared window.
	a.reset();
	hit = false;
	for (word i = 1; i <= 8; ++i)
		assert(!a.check(i * 128, clock, pending, changed, wait, scan));
	assert(!a.redirects_left && a.remaining == a.credits - 4 - a.redirect_limit);
	now += 250;
	assert(!a.check(8 * 128, clock, pending, changed, wait, scan));
	assert(a.remaining == a.credits - 8 - a.redirect_limit);
	now += 33'333;
	assert(!run() && a.remaining == a.credits - 4 && a.redirects_left == a.redirect_limit);
	a.reset(); // no cooldown or successful line survives a title change
	assert(!run() && a.remaining == a.credits - 4);
	end_session();
	assert(!assist_lbp2 && !signal_pending() && !active);
}

static void check_short_polls()
{
	using namespace uwp_pacing;
	sleep_budget timer;
	assert(!timer.repeated(1));
	timer.finish_poll(1, 30, 90);
	assert(timer.repeated(92) && !timer.allow(92, 30, 500, true, true, true));
	timer.handoff_start = 92;
	assert(timer.take_handoff(97, true) == 5 && !timer.take_handoff(99, true));
	timer.handoff_start = 92;
	assert(timer.take_handoff(132, true) == 40); // Already due
	timer.handoff_start = 92;
	assert(!timer.take_handoff(100, false) && !timer.take_handoff(102, true));
	timer.handoff_start = 92;
	assert(!timer.take_handoff(91, true));
	timer.handoff_start = 92;
	assert(!timer.take_handoff(92 + 33'334, true));
	timer.handoff_start = 242;
	assert(!timer.take_handoff(245, true)); // First call after a gap
	timer.finish_poll(92, 30, 61);
	assert(!timer.allow(154, 30, 500, true, true, true));
	timer.finish_poll(154, 30, 62);
	assert(!timer.allow(217, 30, 500, true, true));
	assert(!timer.allow(217, 30, 500, false, true, true));
	assert(!timer.allow(217, 30, 500, true, false, true));
	assert(!timer.allow(217, 30, 600, true, true, true));
	assert(!timer.allow(217, 101, 500, true, true, true));
	assert(!timer.repeated(215) && timer.repeated(366) && !timer.repeated(367));
	for (us now = 217; now < 217 + 33 * 31; now += 31)
	{
		assert(timer.allow(now, 30, 500, true, true, true));
		timer.finish_poll(now, 30, 30);
	}
	assert(!timer.allow(1240, 30, 500, true, true, true));
	assert(timer.remaining == 1010 && timer.allow(1240, 1000, 500, true, true));
	timer.finish_poll(2000, 30, 30);
	assert(!timer.poll_late_until);
	timer.finish_poll(2031, 30, 62);
	timer.poll_end = 2093 + 33'333;
	assert(!timer.allow(timer.poll_end, 30, 500, true, true, true));

	yield_observer observer;
	yield_observer::parked parked(observer, 0, 128, 256, true);
	std::atomic<us> stamp{384};
	struct flag_t { unsigned n{}; void notify_all() { ++n; } } flag;
	auto acquire = [&](word a) -> auto& { assert(a == 128); return stamp; };
	auto notify = [&](word a, us old, bool delayed)
	{
		assert(a == 128 && old == 256 && delayed);
		return &flag;
	};
	assert(observer.poll_guest(1, false, acquire, notify));
	assert(!observer.poll_guest(50, true, acquire, notify));
	assert(observer.poll_guest(51, true, acquire, notify));
	assert(!observer.poll_guest(100, false, acquire, notify));
	stamp = 256;
	assert(observer.poll_guest(101, true, acquire, notify));
	assert(flag.n == 2 && observer.scans == 1 && observer.timed_scans == 2);
	assert(observer.timed_advanced == 1 && observer.timed_wakes == 1 && observer.wakes == 1);
	observer.record_timer(30, 62, true, true, false, 62);
	observer.record_timer(30, 61, true, true, true, 3);
	observer.record_timer(70, 140, false, false, false);
	observer.sample_zero(true);
	observer.sample_zero(false);
	assert(observer.zero_samples == 2 && observer.zero_pending == 1);
	assert(observer.handoff_us == 33 && observer.handoff_due == 1);
	assert(observer.timed == 3 && observer.timed_30 == 2 && observer.timed_pending == 2);
	assert(observer.timed_repeat == 2 && observer.timed_late == 1 && observer.timed_monitor == 1);
}

static void check_deferred_yield()
{
	using namespace uwp_pacing;
	yield_observer observer;
	constexpr word address = 0x1224, line = 0x1200;
	constexpr us old = (us{1} << 32) + 128;
	struct owner
	{
		word res_notify;
		us res_notify_time;
		word res_notify_postpone_streak;
	} ppu{address, old, 3};
	struct wake { unsigned calls{}; void notify_all() { ++calls; } } flag;
	std::atomic<us> generation{old + 128};
	unsigned reads = 0, attempts = 0;
	bool claim = false;
	auto acquire = [&](word a) -> auto& { assert(a == line); ++reads; return generation; };
	auto notify = [&](word a, us stamp, bool postponed)
	{
		assert(a == address && stamp == old && postponed);
		++attempts;
		return claim ? &flag : nullptr;
	};
	auto handoff = [&] { return observer.handoff_deferred(ppu, acquire, notify, true); };
	yield_observer::parked other(observer, 2, line + 128, old, true);
	yield_observer::parked stale(observer, 3, line, old - 128, true);
	assert(!handoff() && !reads);
	yield_observer::parked parked(observer, 5, line, old, true);
	for (us state : {old, old + 128 + 64, old + 256, us{256}})
	{
		generation = state;
		assert(!handoff() && !attempts);
	}
	generation = old + 128;
	assert(!handoff() && attempts == 1 && !flag.calls); // competing notifier won
	assert(ppu.res_notify == address && ppu.res_notify_postpone_streak == 3);
	claim = true;
	assert(handoff() && !ppu.res_notify && !ppu.res_notify_postpone_streak);
	assert(!handoff() && flag.calls == 1 && attempts == 2);
	assert(observer.deferred_checks == 7 && observer.deferred_wakes == 1);
	ppu = {address, old, 2};
	assert(observer.handoff_deferred(ppu, acquire, [&](word, us, bool)
	{
		ppu.res_notify_time += 128; // don't consume a replacement for the same line
		return &flag;
	}, false));
	assert(ppu.res_notify == address && ppu.res_notify_postpone_streak == 2);
	ppu.res_notify_time = old;
	assert(!observer.handoff_deferred(ppu, [&](word) -> auto&
	{
		parked.entry->key = 0; // worker left before the second check
		return generation;
	}, notify, false));
	assert(attempts == 2 && flag.calls == 2 && observer.deferred_checks == 7 && observer.deferred_wakes == 1);
}

static void check_yield_observer()
{
	using observer = uwp_pacing::yield_observer;
	observer test;
	unsigned now = 10, count = 0, loads = 0;
	const auto poll = [&](std::uint64_t current)
	{
		test.poll(now, [&](unsigned line)
		{
			assert(line == 256);
			++loads;
			return current;
		}, [&](unsigned line, unsigned stamp)
		{
			assert(line == 256 && stamp == 128);
			++count;
			return true;
		});
	};
	{
		observer::parked a(test, 2, 256, (1ull << 32) + 128, true);
		observer::parked alias(test, 18, 384, 128, true);
		observer::parked disabled(test, 4, 512, 128, false);
		observer::parked misaligned(test, 7, 513, 128, true);
		assert(a.entry && !alias.entry && !disabled.entry && !misaligned.entry);
		poll(128);
		now += 50;
		poll(256 | 64); // reservation is still locked
		now += 49;
		poll(256);
		assert(!count && loads == 2);
		++now;
		poll(256);
		assert(count == 1 && test.wakes == 1);
	}
	now += 100;
	poll(384);
	assert(count == 1 && loads == 3);
	// The worker can finish between sampling the ticket and the stamp.
	{
		observer::parked a(test, 2, 256, 128, true);
		test.poll(now + 50, [&](unsigned) { a.entry->key = 0; return 256; },
			[](unsigned, unsigned) { assert(false); return true; });
	}
	assert(test.scans == 5 && test.advanced == 1);
}

static void check_line_monitor()
{
	using namespace uwp_pacing;
	using status = reservation_assist::line_status;
	reservation_assist a;
	std::atomic<us> slots[4]{};
	us now = 100;
	word turns = 0, passes = 0;
	bool pressure = true;
	status result = status::same;
	const auto sample = [] { return assist_snapshot(); };
	const auto initial = sample();
	const auto timer = [&] { return now; };
	const auto pending = [&](us) { return pressure; };
	const auto probe = [&] { return result; };
	const auto scan = [&] { ++passes; };
	const auto run = [&](auto monitor, word line = 128)
	{
		return a.observe_line(line, slots, timer, pending, probe, monitor, scan);
	};
	const auto unexpected = [](word) { assert(false); };
	slots[0] = 129;
	slots[1] = 4; // LV2 cleared the address, readers still deregistering
	assert(!run(unexpected));
	slots[1] = 257;
	assert(!run(unexpected, 0) && !run(unexpected, 129) && !run(unexpected, 384));
	pressure = false;
	assert(!run(unexpected));
	pressure = true;
	a.owned.test_and_set();
	assert(!run(unexpected));
	a.owned.clear();
	// A plain write to the second half well past one timer tick, with
	// no generation or notifier change. Peer checks remain bounded.
	assert(run([&](word offset)
	{
		assert(!run(unexpected));
		assert(offset == (turns & 1u) * 64u);
		now += a.line_slice;
		if (++turns == 56) result = status::data;
	}));
	assert(turns == 56 && passes == 14);
	assert(sample()[line_data_only] == initial[line_data_only] + 1);
	assert(sample()[line_elapsed_us] == initial[line_elapsed_us] + 1792);
	result = status::same;
	assert(run([&](word offset) { assert(!offset); result = status::metadata; }));
	assert(sample()[line_data_only] == initial[line_data_only] + 1);
	assert(sample()[line_resumes] == initial[line_resumes] + 2);
	// An invalid mapping routes to validation without arming a monitor.
	result = status::retry;
	assert(run(unexpected));
	assert(sample()[line_checks] == initial[line_checks] + 2);
	result = status::same;
	turns = 0;
	assert(!run([&](word) { ++turns; pressure = false; }));
	assert(turns == 1 && passes == 14);
	pressure = true;
	assert(!run([&](word) { ++turns; a.reset(); }));
	assert(turns == 2);
	// Frozen clock and immediate returns cannot exhaust the host. A
	// shared line with two readers also qualifies without other slots.
	slots[0] = (1ull << 32) | 130;
	slots[1] = 0;
	turns = passes = 0;
	const auto spurious = [&](word) { ++turns; };
	assert(!run(spurious) && turns == a.line_turns);
	for (word i = 1; i <= a.line_credits / a.line_turns; ++i) assert(!run(spurious));
	assert(turns == a.line_credits && !a.line_left);
	assert(!run(unexpected) && sample()[line_budget_skips] == initial[line_budget_skips] + 1);
	now += 33'333;
	assert(!run([&](word) { now += 13'000; }));
	assert(!a.line_left);
	a.reset();
	assert(!run(spurious) && a.line_left == a.line_credits - a.line_turns);
}

static void check_heap_monitor()
{
	using namespace uwp_pacing;
	using assist = reservation_assist;
	using status = assist::line_status;
	using source = assist::line_source;
	constexpr word line = 0x3000'4000;
	static_assert(assist::source(0x1fff'ff80) == source::direct);
	static_assert(assist::source(0x2000'0000) == source::heap);
	static_assert(assist::source(line) == source::heap);
	static_assert(assist::source(0xbfff'ff80) == source::heap);
	static_assert(assist::source(0xc000'0000) == source::none);
	static_assert(assist::source(0xd000'0000) == source::direct);
	static_assert(assist::source(0xe000'0000) == source::none);
	static_assert(assist::source(line + 1) == source::none);
	assist a;
	std::atomic<us> slots[2]{};
	slots[0] = (us{47} << 32) | (line + 2);
	const auto before = assist_snapshot();
	word turns = 0, scans = 0;
	bool pending = true;
	us now = 100;
	status result = status::same;
	const auto run = [&](auto monitor)
	{
		turns = 0;
		result = status::same;
		return a.observe_line(line, slots, [&] { return now; }, [&](us) { return pending; },
			[&] { return result; }, [&](word offset)
			{
				assert(offset == (turns & 1u) * 64);
				now += assist::line_slice;
				++turns;
				monitor();
			}, [&] { ++scans; });
	};
	const auto idle = [] {};
	assert(run([&] { result = status::notified; }) && turns == 1);
	assert(run([&] { if (turns == 8) result = status::metadata; }) && turns == 8);
	assert(!run(idle) && turns == assist::heap_hot);
	assert(!run(idle) && turns == assist::heap_cold);
	assert(scans == 6);
	// Direct and heap monitors draw from one budget under one owner.
	assert(a.line_left == assist::line_credits - 25);
	const auto after = assist_snapshot();
	assert(after[heap_checks] - before[heap_checks] == 4);
	assert(after[heap_signals] - before[heap_signals] == 1);
	assert(after[heap_stamps] - before[heap_stamps] == 1);
	assert(after[heap_resumes] - before[heap_resumes] == 2);
	assert(after[heap_elapsed_us] - before[heap_elapsed_us] == 25 * assist::line_slice);
	assert(after[line_checks] == before[line_checks]);
	assert(run([&] { result = status::retry; }) && turns == 1);
	assert(!run([&] { pending = false; }) && turns == 1);
	assert(!run(idle) && !turns);
	pending = true;
	slots[0] = line + 1;
	assert(!run(idle) && !turns);
	slots[1] = 129;
	assert(run([&] { result = status::metadata; }));
	a.reset();
	assert(!run(idle) && turns == assist::heap_cold);
	assert(a.line_left == assist::line_credits - assist::heap_cold);
}

static void check_writer_handoffs()
{
	using namespace uwp_pacing;
	constexpr word line = 0x6000'0080, label = 0x1c80;
	for (auto id : {"BCUS98148", "BCUS98372", "BCUS98362", "BLUS30522", "BCUS98119", "OTHER"})
	{
		begin(id, "");
		wait_clock clock;
		timings result;
		us now = 1'000;
		const auto write = [&](word duration)
		{
			clock.enter(now, false, true, label);
			now += duration;
			watched_label = (now << 32) | label;
			clock.leave(result, now);
			watched_label = 0;
		};
		write(7'000'000); // intro stall
		write(30'000);
		write(30'000);
		assert(!writers.pending(now));
		write(30'000);
		assert(writers.pending(now) == (assist_lbp2.load() || std::string_view(id) == "BCUS98362"));
		assert(!writers.pending(now + 100'000));
		for (unsigned i = 0; i < 8; ++i) write(2'000);
		assert(!writers.pending(now));
	}
	end_session();

	writer_pressure local;
	yield_observer registrations;
	yield_observer::parked sleeping(registrations, 0, line, 128, true);
	const auto before = peer_scans.load(), claimed = peer_wakes.load();
	std::atomic<word> attempts{};
	const auto wake = [&](word addr, word stamp)
	{
		assert(addr == line && stamp == 128);
		++attempts;
		return true;
	};
	const auto relay = [&](us now, word stamp)
	{
		local.relay(now, registrations.slots, [=](word addr) { assert(addr == line); return stamp; }, wake);
	};
	relay(100, 128); // no change
	relay(349, 256); // backed off
	relay(350, 256 | 64); // held lock
	relay(600, 384); // stale registration
	assert(!attempts && peer_scans == before + 3);
	std::array<std::thread, 6> contenders;
	for (auto& thread : contenders) thread = std::thread([&] { relay(850, 256); });
	for (auto& thread : contenders) thread.join();
	relay(899, 256);
	assert(attempts == 1 && peer_scans == before + 4 && peer_wakes == claimed + 1);
	// A registration retired during the metadata load must be ignored.
	local.relay(900, registrations.slots, [&](word)
	{
		registrations.slots[0].key = 0;
		return 256u;
	}, wake);
	assert(attempts == 1);
	{
		yield_observer::parked wrapped(registrations, 3, line, 0xffff'ff80, true);
		local.relay(1'150, registrations.slots, [](word) { return us{1} << 32; },
			[&](word addr, word stamp)
			{
				assert(addr == line && stamp == 0xffff'ff80);
				++attempts;
				return false; // VM already notified
			});
		assert(attempts == 2 && peer_wakes == claimed + 1);
	}
	stamp_prediction hint;
	hint.learn(100, 1, line);
	assert(!hint.credit);
	hint.learn(200, 1, line);
	assert(hint.credit && hint.matches(201, 1, line));
	assert(!hint.matches(201, 2, line) && !hint.matches(201, 1, line + 128));
	assert(!hint.matches(100'200, 1, line) && !hint.matches(199, 1, line));
	hint.finish(true);
	assert(hint.credit);
	hint.finish(false);
	assert(!hint.credit);
	dispatch_budget budget;
	budget.finish(1000, line, false);
	assert(!budget.take(1001, line, true));
	for (word i = 0; i < 24; ++i) assert(budget.take(1001 + i, line, true, true));
	assert(!budget.take(1025, line, true, true)); // no extra monitor slots
}

static void check_writer_dispatch(std::string_view title)
{
	using namespace uwp_pacing;
	constexpr word a = 0x6000'0080, b = a + 128;
	constexpr us start = 100'000;
	unsigned probes = 0;
	const auto try_line = [&](us now, word line, bool success)
	{
		bool changed = false;
		return check_dispatch(now, line, true, [&] { return changed; },
			[&] { ++probes; changed = success; });
	};
	const auto train = [&]
	{
		watched_label = 0x1c80;
		for (us t = 30'000; t <= 90'000; t += 30'000) writers.observe(t, 30'000, true);
	};
	const auto set_up = [&](std::string_view id)
	{
		begin(id, "");
		dispatch = {};
		probes = 0;
		train();
		assert(try_line(start, a, true));
		assert(!try_line(start + 100, b, false));
		assert(probes == 2);
	};

	if (title != "BCUS98372")
	{
		standard = true;
		set_up(title);
		assert(!redirect_late_writers && !try_line(start + 180, a, true));
		standard = false;
		set_up(title);
		assert(redirect_late_writers && !assist_lbp2 && !reservation_adaptive());
		end_session();
		assert(!redirect_late_writers && !writers.pending(start));
	}

	for (bool success : {false, true})
	{
		set_up(title);
		assert(!try_line(start + 150, b, true)); // same miss
		assert(!try_line(start + 160, b + 128, true)); // no recent success
		assert(probes == 2);
		assert(try_line(start + 180, a, success) == success);
		assert(probes == 3 && dispatch.remaining == 21);
		assert(!try_line(start + 200, a, true)); // single use
		assert(!try_line(start + 1099, b, true)); // original cooldown intact
		assert(try_line(start + 1100, b, true) && probes == 4);
	}

	for (auto id : {"BCUS98148", "BLUS30522", "BCUS98119", "OTHER"})
	{
		set_up(id);
		assert(!try_line(start + 200, a, true) && probes == 2);
	}
	set_up(title);
	writers.reset();
	assert(!try_line(start + 200, a, true));
	train();
	need_audio(start + 210);
	assert(!try_line(start + 220, a, true));
	update_audio(start + 230, false);
	watched_label = (us{1} << 32) | 0x1c80;
	assert(!try_line(start + 240, a, true));
	begin(title, "");
	train();
	assert(!try_line(start + 250, a, true) && probes == 2); // stale boot
	assert(try_line(start + 2'000, a, true));
	assert(!try_line(start + 3'001, b, false));
	assert(!try_line(start + 3'002, a, true) && probes == 4); // stale hit

	set_up(title);
	for (unsigned i = 0; i < 5; ++i)
	{
		const us t = start + 2'000 * i;
		if (i)
		{
			assert(try_line(t, a, true));
			assert(!try_line(t + 100, b, false));
		}
		assert(try_line(t + 200, a, true) == (i < 4));
	}
	assert(probes == 14 && !dispatch.redirects);
	for (unsigned i = 0; i < 10; ++i) assert(try_line(start + 10'000 + i, a, true));
	assert(!try_line(start + 33'332, a, true) && probes == 24);
	assert(try_line(start + 33'333, a, true) && dispatch.redirects == 4);
	dispatch = {};
	end_session();
}

static void check_foreground_reads()
{
	using namespace uwp_pacing;
	using cache = uwp_shader::driver_cache;
	using writer = cache_write_budget;
	const auto live = [] { return true; };
	const auto quiet = [] { return false; };
	unsigned waited = 0;
	auto wait = [&](word delay) { waited += delay; };
	cache_read_window window;
	constexpr us t = cache_read_window::interval_us;
	window.poll(t);
	assert(!window.ready(t, 1));
	window.poll(t + 2'000'000);
	assert(window.ready(t + 2'000'000, 1));
	assert(!window.ready(t + 2'000'000, t));
	// A read that finished between saver polls still defers capture.
	read_activity{}.complete(1);
	assert(!window.ready(t + 2'000'000, 1));
	window.poll(t + 2'000'000);
	assert(!window.ready(t + 3'999'999, 1));
	assert(window.ready(t + 4'000'000, 1));

	writer budget;
	read_activity write(false);
	assert(budget.yield_to_reads(live, quiet, wait));
	assert(!waited && !foreground_reads);
	{
		read_activity first;
		{ read_activity second; assert(foreground_reads == 2); }
		assert(foreground_reads == 1);
		assert(!window.ready(t + 4'000'000, 1));
		window.poll(t + 4'000'000);
		assert(budget.yield_to_reads(live, quiet, [&](word delay) { wait(delay); first.finish(); }));
		assert(waited == writer::quiet_ticks * writer::quantum_us && !foreground_reads);
	}
	assert(!window.ready(t + 5'000'000, 1));

	// A read and renewed audio pressure between chunks must both pass
	// before continuing at the same offset. No scratch data is rewritten.
	const auto size = 2 * cache::chunk + 17;
	std::size_t total = 0;
	unsigned chunks = 0;
	assert(cache::write_snapshot(size, [&](std::size_t offset, std::size_t count)
	{
		const auto before = waited;
		if (chunks == 1) read_activity{}.complete(1);
		const auto urgent = [&] { return chunks == 1 && waited == before + writer::quantum_us; };
		assert(budget.yield_to_reads(live, urgent, wait));
		assert(waited - before == (chunks == 1 ? (writer::quiet_ticks + 1) * writer::quantum_us : 0));
		assert(offset == total && count == (chunks < 2 ? cache::chunk : 17));
		total += count;
		++chunks;
		return count;
	}, [] { return false; }));
	assert(total == size && chunks == 3 && !budget.deferred);

	// A burst outlasting the remaining allowance interrupts this file.
	// A fallback to another drive must not renew that allowance.
	read_activity busy;
	assert(!cache::write_snapshot(size, [&](std::size_t, std::size_t count)
	{
		return budget.yield_to_reads(live, quiet, wait) ? count : 0;
	}, [] { return false; }));
	assert(!budget.remaining && budget.deferred && waited == writer::max_ticks * writer::quantum_us);
	busy.finish();
	assert(!budget.yield_to_reads(live, quiet, wait));

	// A stop can occur inside a wait. The next check must end it.
	writer ending;
	bool running = true;
	waited = 0;
	assert(!ending.yield_to_reads([&] { return running; }, live, [&](word delay) { wait(delay); running = false; }));
	assert(ending.deferred && !ending.yield_to_reads(live, quiet, wait));
	assert(waited == writer::quantum_us);
	const auto sample = take_io_sample();
	assert(sample[5] == writer::max_ticks + 1 && !sample[0] && !sample[3]);
}

static void check_io_overlap()
{
	using namespace uwp_pacing;
	using sample = std::array<word, 6>;
	const auto reads = completed_reads.load();
	const auto chunks = completed_chunks.load();
	us time = 0;
	const auto now = [&] { return time; };
	assert(take_io_sample() == sample{});
	read_activity ignored(false);
	ignored.complete(30'000);
	{ read_activity aborted; }
	assert(completed_reads == reads && !foreground_reads);
	read_activity{}.complete(19'999);
	read_activity{}.complete(20'000);
	assert((take_io_sample() == sample{1, 0, 0, 0, 0, 0}));

	// One write finishes entirely inside the read. Sampling before
	// the read returns must not erase the evidence of that write.
	read_activity enclosing;
	assert(write_cache_chunk([&] { time += 72; return true; }, now));
	assert((take_io_sample() == sample{0, 0, 0, 1, 72, 0}));
	enclosing.complete(21'000);
	enclosing.complete(21'000);
	assert((take_io_sample() == sample{1, 1, 21'000, 0, 0, 0}));

	// Another write spans two frame samples and several reads. Also
	// exercise the case where the writer is already live at read start.
	read_activity before;
	assert(write_cache_chunk([&]
	{
		assert(active_writes == 1);
		before.complete(20'000);
		assert((take_io_sample() == sample{1, 1, 20'000, 0, 0, 0}));
		read_activity{}.complete(23'000);
		read_activity{}.complete(22'000);
		read_activity{}.complete(19'000);
		assert((take_io_sample() == sample{2, 2, 23'000, 0, 0, 0}));
		time += 75'000;
		return true;
	}, now));
	assert(write_cache_chunk([&] { time += 31; return true; }, now));
	assert((take_io_sample() == sample{0, 0, 0, 2, 75'000, 0}));
	// Failed writes can also overlap but never count as completed chunks.
	read_activity failure;
	assert(!write_cache_chunk([] { return false; }, now));
	failure.complete(UINT64_MAX);
	read_activity{}.complete(30'000);
	assert((take_io_sample() == sample{2, 1, UINT32_MAX, 0, 0, 0}));
	assert(completed_reads == reads + 9 && completed_chunks == chunks + 3);
	assert(!foreground_reads && !active_writes && take_io_sample() == sample{});
	// Session reset drains old frame counters, keeping monitor totals.
	read_activity{}.complete(33'000);
	begin("", "");
	assert(take_io_sample() == sample{} && completed_reads == reads + 10 && completed_chunks == chunks + 3);
	end_session();
}

static void check_fifo_publication()
{
	using namespace uwp_pacing;
	constexpr word mask = 0xa0030003u;
	fifo_publication f;
	std::array<word, 256> cache{};
	word reads = 0;
	const auto get = [&](word next, word put, bool capped = false)
	{
		reads = 0;
		return f.finish(next, put, mask, capped, [&](word offset)
		{
			assert(offset >= next && offset < put && offset % 4 == 0);
			++reads;
			return cache[offset / 4];
		});
	};

	// PUT in the first line. A non-incrementing command with an argument
	// looking like a jump is followed by a real call and another packet.
	cache[24] = 0x40040000;
	cache[25] = 0x20000000;
	cache[26] = 0x1002;
	assert(get(96, 112) == 108 && reads == 2);
	assert(get(96, 108) == 108 && reads == 2); // no change if call ends at PUT
	assert(get(96, 100) == 100 && reads == 1);
	assert(get(104, 100) == 100 && !reads); // waiting for packet arguments
	assert(f.snapshot(false) == 1);

	// The regular walk has consumed a header at 124 with two arguments
	// crossing the line. A capped copy must resume at the *next* header.
	cache[32] = cache[33] = 0x20000000;
	cache[34] = 1u << 18;
	cache[35] = 0x20000000;
	cache[36] = 0x20000;
	assert(get(136, 1024, true) == 148 && reads == 2);
	assert(!f.at_boundary(124, 128, 256)); // normal walk already covers it
	assert(!f.at_boundary(128, 128, 128));
	assert(f.at_boundary(128, 128, 132));
	assert(f.snapshot(false) == 0x01010001u);
	assert(f.snapshot(true) == 0x01010001u && !f.snapshot(false));

	// Across all eight cache lines and every possible aligned PUT,
	// publish at most the first branch and never inspect its successor.
	for (word branch = 0; branch < 1024; branch += 4)
	{
		cache.fill(0);
		cache[branch / 4] = 0x20000000;
		for (word put = 4; put <= 1024; put += 4)
		{
			const word expected = (std::min)(put, branch + 4);
			assert(get(0, put) == expected && reads == expected / 4);
		}
	}
	assert(f.snapshot(true) == 32640);
	f.partial = f.boundary = f.forced = 65536;
	assert(f.snapshot(true) == UINT32_MAX && !f.snapshot(false));
	flow34.partial = 7;
	begin("BCUS98362", "");
	assert(!flow34.snapshot(false));
	end_session();
}

static void check_quiet_transition()
{
	using namespace uwp_pacing;
	struct counters
	{
		word mixed{}, quiet{}, video_output{}, pipelines{};
		struct { struct { word host_upload_bytes{}, geometry_draws{}, skipped_draws{}; } graphics; } rsx;
	} c;
	auto& h = transition33;
	transition_probe probe;
	us now = 100;
	const auto half = [&](bool sound, word peak = 778)
	{
		// Alternate large uploads with short animation flips. The quiet
		// Xbox interval ran at about 29.4 fps and produced 187.5 mixes/s.
		for (unsigned i = 0; i < 15; ++i)
		{
			now += 33'334;
			c.mixed += 6;
			if (!sound) c.quiet += 6;
			c.rsx.graphics.geometry_draws = i % 2 ? peak : 33;
			c.rsx.graphics.host_upload_bytes = i % 2 ? 11'059'200 : 0;
			probe.frame(now, c, h);
		}
	};

	standard = true;
	begin("BCUS98362", "");
	assert(!h.enabled);
	standard = false;
	begin("BCUS98372", "");
	assert(!h.enabled);
	begin("BCUS98362", "");
	assert(h.enabled);
	probe.frame(now, c, h);
	for (unsigned i = 0; i < 6; ++i) half(false);
	assert(!h.snapshot(false)); // startup
	half(true);
	for (unsigned i = 0; i < 6; ++i) { ++c.video_output; half(false); }
	for (unsigned i = 0; i < 6; ++i) { ++c.pipelines; half(false); }
	for (unsigned i = 0; i < 6; ++i) half(false, i % 2 ? 800 : 500);
	c.rsx.graphics.skipped_draws = 1;
	for (unsigned i = 0; i < 6; ++i) half(false);
	c.rsx.graphics.skipped_draws = 0;
	assert(!h.snapshot(false));
	half(false);
	half(false);
	assert(!h.pending());
	half(false);
	assert(h.pending() && h.tracking && h.snapshot(false) == 0x102);
	std::atomic<us> slots[6]{};
	slots[5] = (us{0xabcd} << 32) | 0x120081;
	assert(!transition_prompt(h, 0x210080, now, slots)); // same VM bucket
	assert(!transition_prompt(h, 0x120080, now - 1, slots));
	assert(!transition_prompt(h, 0x120080, now + 500'000, slots));
	assert(!transition_prompt(h, 0, now, slots));
	assert(!transition_prompt(h, 0x120100, now, slots));
	// Both worker paths share the same 64 decisions with the PPU.
	unsigned calls = 0;
	const auto wake = [&] { ++calls; return true; };
	assert(!transition_wake(h, 0x210080, now, slots, false, wake));
	assert(!transition_wake(h, 0x120080, now + 500'000, slots, true, wake));
	assert(!calls);
	assert(!transition_wake(h, 0x120080, now, slots, true, [] { return false; }));
	assert(!h.transfers);
	assert(transition_wake(h, 0x120080, now, slots, true, wake));
	assert(transition_wake(h, 0x120080, now, slots, false, wake));
	assert(calls == 2 && h.transfers == 1 && h.workers == 1);
	for (unsigned i = 3; i < 64; ++i)
		assert(transition_prompt(h, 0x1200fc, now, slots));
	assert(!transition_prompt(h, 0x1200fc, now, slots));
	assert(!transition_wake(h, 0x120080, now, slots, true, wake) && calls == 2);
	assert(h.snapshot(true) == 0x400102 && !h.snapshot(false));
	for (unsigned i = 0; i < 320; ++i) half(false);
	assert(!h.pending() && h.snapshot(false) == 0x2ff);
	half(true);
	assert(!h.tracking && h.snapshot(true) == 0x10002ff);
	half(false); half(false); half(false);
	assert(h.pending());
	now += 300'000;
	probe.frame(now, c, h);
	half(false);
	assert(!h.pending());
	for (unsigned i = 0; i < 6; ++i) half(false);
	assert(h.snapshot(true) == 0x102);
	half(true);
	half(false); half(false); half(false);
	assert(h.pending());
	end_session();
	assert(!h.enabled && !h.pending());
	begin("BCUS98119", "");
	assert(!h.snapshot(false) && !h.enabled && !h.tracking && !h.transfers && !h.workers);
	end_session();
}

static void check_mix_backlog()
{
	using namespace uwp_pacing;
	begin("BCUS98372", "");
	note_full_mix(20'000, false);
	assert(!graphics_audio_pressure(20'001));
	note_full_mix(25'333, true);
	assert(!graphics_audio_pressure(25'332));
	assert(graphics_audio_pressure(25'333) && !audio_pending(25'333));
	update_audio(0, false);
	assert(graphics_audio_pressure(41'332) && !graphics_audio_pressure(41'333));
	note_full_mix(43'000, true);
	begin("BCUS98148", "");
	note_full_mix(43'100, true);
	assert(!graphics_audio_pressure(43'101));
	need_audio(44'000);
	assert(graphics_audio_pressure(49'999) && !graphics_audio_pressure(50'000));
	begin("BCUS98372", "");
	assert(!graphics_audio_pressure(44'000));
	end_session();
}

int main()
{
	check_mix_backlog();
	check_fifo_publication();
	check_quiet_transition();
	check_foreground_reads();
	check_io_overlap();
	assert(!uwp_pacing::foreground_reads);
	check_writer_handoffs();
	check_heap_monitor();
	check_line_monitor();
	check_yield_observer();
	check_deferred_yield();
	check_reservation_pressure();
	check_late_label();
	check_shared_relay();
	check_reclaimed_time();
	check_lbp2_waiters();
	check_short_polls();
	check_lbp2_progress();
	check_lbp2_assist();
	{
		using namespace uwp_pacing;
		begin("GAME_A", "");
		watched_label = 0x1234567800000040ull;
		audio_deadline = 123456;
		end_session();
		assert(!active && !watched_label && !audio_deadline);
		end_session();
		watched_label = 0x100;
		begin("GAME_B", "");
		assert(active && !watched_label && !audio_deadline);
		end_session();
	}
	{
		uwp_pacing::producer_budget worker;
		worker.signaled(10);
		assert(worker.take(11) && !worker.retry(12));
		worker.completed(true);
		assert(worker.take(13) && worker.retry(43) && !worker.retry(44));
		assert(worker.remaining == 21);
		worker.completed(true);
		assert(!worker.retry(50'011));
		uwp_pacing::sleep_budget timer;
		assert(!timer.allow(1, 400, 500, true, true));
		timer.late(2);
		for (unsigned i = 0; i < 10; ++i) assert(timer.allow(3 + 400 * i, 400, 500, true, true));
		assert(!timer.allow(4003, 400, 500, true, true));
		assert(!timer.allow(34'003, 400, 500, true, false));
		assert(!timer.allow(34'003, 400, 500, false, true));
		assert(!timer.allow(250'002, 400, 500, true, true));
	}
	using namespace uwp_pacing;
	static_assert(!share_timer_deadline(999, true, 100));
	static_assert(share_timer_deadline(1000, true, 100));
	static_assert(share_timer_deadline(16'667, true, 100));
	static_assert(share_timer_deadline(50'000, true, 100));
	static_assert(!share_timer_deadline(50'001, true, 100));
	static_assert(!share_timer_deadline(10'000, false, 100));
	static_assert(!share_timer_deadline(10'000, true, 99));
	static_assert(!share_timer_deadline(10'000, true, 101));
	for (auto mode : {assist_mode::balanced, assist_mode::legacy, assist_mode::bulk, assist_mode::legacy_bulk})
	{
		assert(parse_assist(assist_label(mode)) == mode);
		assert(audio_needed(mode, 3, 2, false));
		assert(!audio_needed(mode, 0, 0, false));
		assert(audio_needed(mode, 3, 0, false) == !demand_driven(mode));
		assert(audio_needed(mode, 0, 0, true) == demand_driven(mode));
		selected_assist = mode;
		begin("BCUS98148", "LittleBigPlanet");
		assert(session_assist == assist_mode::legacy);
		assert(bulk_enabled(mode) == (mode == assist_mode::bulk || mode == assist_mode::legacy_bulk));
	}
	assert(parse_assist("invalid") == assist_mode::balanced);
	selected_assist = assist_mode::balanced;
	begin("BCUS98148", "LittleBigPlanet");
	assert(active);
	need_audio(100);
	assert(!audio_pending(99) && audio_pending(100) && audio_pending(6099) && !audio_pending(6100));
	// Audio can be urgent with no graphics dependency, but an expired hint
	// or disabled low-latency mode cannot authorize producer assistance.
	assert(!signal_pending());
	assert(producer_pending(100) && producer_pending(6099));
	assert(!producer_pending(99) && !producer_pending(6100));
	active = false;
	assert(!producer_pending(100));
	active = true;
	watched_label = 0x2000;
	assert(producer_pending(6100));
	watched_label = (us{123} << 32) | 0x2000;
	assert(!producer_pending(6100));
	watched_label = 0;
	// Keep an overdue writer eligible through a long hole without
	// extending stale hints after pause or on a different title.
	for (us now = 100; now <= 85'000; now += 500)
	{
		update_audio(now, true);
		assert(audio_pending(now + 500));
	}
	assert(!audio_pending(91'001));
	update_audio(92'000, true);
	update_audio(92'010, false);
	assert(!audio_pending(92'011) && !audio_deadline.load());
	{
		dispatch_budget b;
		assert(!b.take(1, 0, true) && !b.take(1, 128, false));
		for (unsigned n = 0; n < 24; ++n) assert(b.take(10 + n, 128, true));
		assert(!b.take(33342, 128, true) && b.take(33343, 128, true));
		b.finish(33343, 128, false);
		assert(!b.take(34342, 128, true) && b.take(34343, 128, true));
		int monitored = 0;
		bool changed = true;
		auto read = [&] { return changed; };
		auto probe = [&] { ++monitored; };
		assert(!check_dispatch(100, 128, false, read, probe));
		assert(check_dispatch(100, 128, true, read, probe) && !monitored);
		changed = false;
		assert(!check_dispatch(200, 128, true, read, probe) && monitored == 1);
		assert(!check_dispatch(201, 128, true, read, probe) && monitored == 1);
		assert(check_dispatch(1200, 128, true, read, [&] { changed = true; }));
		auto stats = read_measures();
		assert(stats[registration_races] == 1 && stats[worker_checks] == 2 && stats[worker_changes] == 1);
	}
	begin("BCUS98245", "LittleBigPlanet 2");
	assert(active);
	begin("BCUS98362", "LittleBigPlanet 3");
	assert(active);
	standard = true;
	begin("BCUS98148", "LittleBigPlanet");
	assert(active && standard);
	begin("ANOTHER", "LittleBigPlanet");
	assert(!active);
	need_audio(200);
	assert(!audio_pending(201));
	standard = false;
	begin("BCUS98148", "LittleBigPlanet Karting");
	assert(active);
	begin("BCUS98119", "inFamous");
	assert(active);
	standard = true;
	begin("BCUS98119", "inFamous");
	assert(!active);
	standard = false;
	begin("", "LittleBigPlanet");
	assert(!active);

	// PPU stores only expedite a registered worker before a watched write.
	std::atomic<us> workers[6]{};
	workers[5] = (us{0xabcd} << 32) | 0x120081;
	assert(!prompt_spu(0x120080, true, workers));
	assert(prompt_spu(0x120080, true, workers, true));
	assert(!prompt_spu(0x120100, true, workers, true));
	watched_label = 0x60200010;
	assert(prompt_spu(0x1200fc, true, workers));
	assert(!prompt_spu(0x1200fc, false, workers));
	assert(!prompt_spu(0x120100, true, workers));
	assert(!prompt_spu(0x210080, true, workers)); // same VM bucket
	assert(!prompt_spu(0, true, workers));
	watched_label = (us{72} << 32) | 0x60200010;
	assert(!prompt_spu(0x120080, true, workers));
	watched_label = 0;

	static_assert(!stamp_changed(0x80, 0xff));
	static_assert(stamp_changed(0x80, 0x100));
	static_assert(stamp_changed(~us{127}, 0));
	scan_order scan;
	for (unsigned id = 0; id < 256; ++id)
	{
		unsigned visited[6]{};
		for (unsigned i = 0; i < 6; ++i)
		{
			assert(scan.first(id, 6, false) == id % 6);
			const unsigned start = scan.first(id, 6, true);
			for (unsigned k = 0; k < 4; ++k) ++visited[(start + k) % 6];
		}
		for (unsigned n : visited) assert(n == 4);
	}
	{
		scan_order larger;
		for (unsigned id = 0; id < 256; ++id)
		{
			unsigned visited[16]{};
			for (unsigned i = 0; i < 16; ++i)
			{
				const auto first = larger.first(id, 16, true);
				for (unsigned k = 0; k < 4; ++k) ++visited[(first + k) % 16];
			}
			for (unsigned n : visited) assert(n == 4);
		}
	}
	sleep_budget budget;
	assert(!budget.allow(20, 500, 500, true, true));
	assert(!budget.allow(20, 1001, 500, true, true));
	assert(!budget.allow(20, 777, 500, false, true));
	assert(!budget.allow(20, 777, 500, true, false));
	assert(!budget.allow(20, 777, 600, true, true));
	assert(budget.allow(20, 1000, 500, true, true));
	assert(budget.allow(21, 1000, 500, true, true));
	assert(!budget.allow(33'352, 501, 500, true, true));
	assert(budget.allow(33'353, 501, 500, true, true));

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
	producer_budget helper;
	assert(helper.handoff(1) && helper.take(1) && !helper.take(1));
	assert(!helper.handoff(4000) && helper.handoff(4001));
	helper.signaled(5000);
	assert(!helper.handoff(9000) && helper.credit == 4);
	assert(helper.handoff(55000) && !helper.take(59000));
	assert(helper.handoff(60000));
	for (unsigned i = 0; i < 24; ++i)
	{
		assert(helper.take(60000));
		helper.completed(true);
	}
	assert(!helper.take(60000) && !helper.handoff(64000));
	std::array<unsigned char, 128> initial{}, next{};
	next[0x73] = 2;
	assert(!workload_changed(initial, next));
	next[0x25] = 2;
	assert(!workload_changed(initial, next) && !workload_changed(next, initial));
	initial[5] = next[5] = 1;
	assert(workload_changed(next, initial) && !workload_changed(initial, next));
	next[5] = 0;
	assert(workload_changed(initial, next));
	next = initial;
	next[0x78] = 4;
	assert(workload_changed(initial, next));
	assert(!producer_test.take(1));
	for (unsigned i = 0; i < 6; ++i)
	{
		producer_test.signaled(10);
		for (unsigned j = 0; j < 4; ++j) assert(producer_test.take(10));
		assert(!producer_test.take(10));
	}
	producer_test.signaled(20);
	assert(!producer_test.take(33'342) && producer_test.take(33'343) && !producer_test.take(50'020));
	producer_test = {};
	producer_test.signaled(50);
	for (unsigned i = 0; i < 24; ++i)
	{
		assert(producer_test.take(50 + i * 30));
		producer_test.completed(true);
	}
	assert(!producer_test.take(800));
	assert(producer_test.take(33'383));
	producer_test.completed(false);
	assert(producer_test.credit == 3);
	assert(!producer_test.take(50'050));
	// Only check live registrations. A hash collision, a zero-length
	// write or an adjacent line cannot wake the waiter.
	unsigned hits = 0;
	const auto transfer = [&](word start, word size)
	{
		wake_reservations(start, size, [](word addr) { return addr != 0x2080; },
			[](word addr) { return addr == 0x2000 || addr == 0x2080; },
			[&](word addr) { assert(addr == 0x2000); ++hits; });
	};
	transfer(0x2000, 0);
	transfer(0x1ff0, 16);
	transfer(0x2000, 129);
	transfer(0x2080, 4);
	transfer(UINT32_MAX, 128);
	assert(hits == 0);
	transfer(0x1ff0, 17);
	transfer(0x2000, 128);
	transfer(0x207f, 2);
	assert(hits == 3);
	{
		// Large PUTs can contain a control update in the middle or at
		// either edge. Deduplicate registrations and never wake a line
		// outside the write, even with a stale/hash-colliding entry.
		std::atomic<us> live[6]{};
		live[0] = 0x2001;
		live[1] = 0x2082;
		live[2] = 0x2081;
		live[3] = 0x2100; // no waiter count
		live[4] = 0x4001;
		live[5] = 0x2181;
		unsigned checks = 0;
		std::array<word, 6> woke{};
		unsigned count = 0;
		auto bulk = [&](word addr, word size)
		{
			count = checks = 0;
			wake_bulk_reservations(addr, size, live, [&](word line)
			{
				++checks;
				return line != 0x2180;
			}, [&](word line) { woke[count++] = line; });
		};
		bulk(0x207f, 0x102);
		assert(checks == 3 && count == 2 && woke[0] == 0x2000 && woke[1] == 0x2080);
		bulk(0x2080, 0x100);
		assert(checks == 1 && count == 1 && woke[0] == 0x2080);
		bulk(0x2000, 0x4000);
		assert(checks == 4 && count == 3 && woke[2] == 0x4000);
		for (word size : {0u, 128u, 0x4001u})
		{
			bulk(0x2000, size);
			assert(!checks && !count);
		}
		bulk(0xbfffff80u, 256);
		assert(!checks && !count);
		bulk(UINT32_MAX - 1u, 256);
		assert(!checks && !count);
		// Exercise changing registration sets, partial overlaps and the
		// entire legal transfer range against a byte-range oracle.
		for (unsigned i = 0; i < 1024; ++i)
		{
			const word addr = 0x1000 + (i * 97u % 0x2000u);
			const word size = 129 + (i * 131u % (0x4000u - 128u));
			for (unsigned j = 0; j < 6; ++j)
				live[j] = (0x1000 + ((i * 13u + j * 17u) % 96u) * 128u) | ((i + j) % 3u);
			bulk(addr, size);
			for (unsigned j = 0; j < 6; ++j)
			{
				const word entry = static_cast<word>(live[j].load());
				const word line = entry & ~127u;
				const bool expected = (entry & 127u) && line < addr + size && line + 128 > addr && line != 0x2180;
				assert((std::find(woke.begin(), woke.begin() + count, line) != woke.begin() + count) == expected);
			}
			assert(checks <= 6 && count <= checks);
		}
	}
	{
		// Multiple writers, time wrap, stale reports and per-frame maxima.
		namespace trace = uwp_guest_trace;
		auto issue = [](word addr, us when, word worker)
		{
			bool sampled = false;
			if (note_write(addr, when)) trace::publish_writer(when, [&]
			{
				sampled = true;
				return trace::writer_site::make(worker, 0x1234);
			});
			return sampled;
		};
		{
			label_watch watch;
			watch.arm(0x2000);
			assert(!issue(0x2000, 10, 1)); // no sampling outside a test
		}
		trace::start();
		wait_clock signals;
		timings results;
		const us crossing = us{UINT32_MAX} - 30'000;
		{
			label_watch watch;
			watch.arm(0x2000);
			signals.enter(crossing, false, true);
			assert(!issue(0x2004, crossing + 50, 2));
			assert(issue(0x2000, crossing + 31'000, 0));
			assert(!issue(0x2000, crossing + 31'001, 3));
			signals.leave(results, crossing + 31'002);
			assert(results.waits.writer.value && results.waits.writer.worker() == 0);
			assert(results.waits.writer.pc() == 0x1234 && results.waits.writer_epoch == trace::current());
		}
		for (word i = 1; i <= 2; ++i)
		{
			label_watch watch;
			watch.arm(0x2004);
			const auto when = crossing + 100'000 * i;
			signals.enter(when, false, true);
			assert(issue(0x2004, when + 20'000 * i, i));
			signals.leave(results, when + 20'000 * i + 1);
			assert(results.waits.writer.worker() == (i == 1 ? 0u : 2u));
		}
		assert(results.waits.observed == 3 && results.waits.before_max == 40'000);
		trace::publish_writer(100, [] { return trace::writer_site::make(0, 0); });
		assert(!trace::take_writer(101, trace::current()).value);
		trace::publish_writer(100, [] { return trace::writer_site::make(0, 0); });
		assert(!trace::take_writer(100, trace::current() + 2).value);
		trace::publish_writer(100, [] { return trace::writer_site::make(0, 0); });
		trace::start();
		assert(!trace::take_writer(100, trace::current()).value);
		trace::stop();
	}
	label_history recent;
	for (unsigned i = 0; i < 12; ++i) recent.remember(0x2000 + i * 16, 1, true);
	assert(!recent.known(0x2000, 2) && recent.known(0x2040, 2));
	recent.remember(0x2040, 3, false);
	assert(!recent.known(0x2040, 3) && !recent.known(0x2050, 250'001));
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
		assert(signals.history.known(0x2000, crossing + 32'100) && results.waits.observed == 1);
		assert(results.waits.before_max == 31'000 && results.waits.after_max == 1100);
		assert(results.waits.before_late == 1 && results.waits.after_late == 1);
	}
	{
		wait_clock signals;
		timings results;
		for (unsigned i = 0; i < 6; ++i)
		{
			const word addr = i % 2 ? 0x2010 : 0x2020;
			const us when = 30'000 * i;
			label_watch watch;
			assert(watch.arm(addr));
			signals.enter(when, false, true, addr);
			assert(signals.known == (i >= 2));
			if (i != 5) note_write(addr, when + 300);
			signals.leave(results, when + 305);
		}
		assert(!signals.history.known(0x2010, 160'000) && signals.history.known(0x2020, 160'000));
		assert(results.waits.observed == 5 && results.waits.known == 4 && results.waits.confirmed == 3);
	}

	{
		// Direct PUT monitoring is optional, respects custom backoff, and
		// cannot monopolize the renderer's host thread across a frame.
		fifo_probe_budget fifo;
		assert(!fifo.take(100, false, true, 200, true));
		assert(!fifo.take(100, true, false, 200, true));
		assert(!fifo.take(100, true, true, 0, true));
		assert(!fifo.take(100, true, true, 500, true));
		assert(!fifo.take(100, true, true, 200, false));
		for (unsigned i = 0; i < 20; ++i)
			assert(fifo.take(100 + i * 100, true, true, 200, true));
		assert(!fifo.take(33'432, true, true, 200, true));
		assert(fifo.take(33'433, true, true, 200, true));
		assert(fifo.remaining == 1900);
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
	record_read(13);
	const auto brief = snapshot(6000);
	assert(!brief.longest_read && brief.small_reads == 2 && brief.small_us == 2012);
	assert(!snapshot(6001).small_reads);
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
	for (auto id : {"BCUS98372", "BCUS98362", "NPUA81116", "BCES02068", "NPEA00515", "BCJS30095", "NPJA00123"})
		check_writer_dispatch(id);
}
