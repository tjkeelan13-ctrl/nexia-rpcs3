#include "uwp_recovery.h"
#include "uwp_continuity.h"
#include <cassert>

static void test_regular_wakes()
{
	using namespace uwp_recovery;
	using path = uwp_protected_park::path;
	for (unsigned active : {1u, 3u, 0x80u, 0xffu})
	{
		mixer_wake::regular_guard g;
		const auto test = [&](us now, us depth = 160'000){ return g.use(now, depth, active); };
		constexpr us start = 2'000'000;
		g.observe(start, 12'000, active, path::ordinary);
		assert(!test(start + 1));
		// Probe and protected lateness are not new evidence.
		for (auto kind : {path::reactive, path::preventive, path::probe})
			g.observe(start + 1, 12'000, active, kind);
		g.observe(start + 2, 1'999, active, path::ordinary);
		g.observe(start + 3, 6'000, 0, path::ordinary);
		assert(!test(start + 4));
		g.observe(start + 1'000'000, 6'000, active, path::ordinary);
		assert(!test(start + 1'000'001));
		g.observe(start + 1'000'002, 6'000, active ^ 0x40u, path::ordinary);
		constexpr us again = start + 1'400'000;
		g.observe(again, 2'000, active, path::ordinary);
		assert(!test(again + 1));
		constexpr us armed = again + 999'999;
		g.observe(armed, 2'000, active, path::ordinary);
		assert(!test(armed - 1) && !test(armed, 64'999));
		assert(!g.use(armed, 160'000, 0) && !g.use(armed, 160'000, active ^ 0x40u));
		assert(test(armed, 65'000));
		for (auto kind : {path::reactive, path::preventive, path::probe, path::ordinary})
			g.observe(armed + 500'000, 88'888, active, kind);
		assert(test(armed + g.duration - 1) && !test(armed + g.duration));
		g.observe(armed + g.duration + 1, 5'000, active, path::ordinary);
		assert(!test(armed + g.duration + 2));
	}

	// Every unprotected OS sleep is late in this contention model.
	// Compare the same number of guest blocks with and without a history.
	// The priority boost must end before the monitor and the mixer.
	for (bool hardware : {false, true})
	{
		const auto simulate = [&](bool learn)
		{
			mixer_wake wake;
			us now = 5'000'000, delays{}, monitor_time{};
			bool raised = false;
			for (unsigned n = 0; n < 900; ++n)
			{
				const us deadline = now + 5'333;
				const bool regular = learn && wake.regular.use(deadline, 150'000, 1);
				const auto slip = wake.scheduled_wait(deadline, 250, hardware, wake.urgent(now, 150'000),
					[&](bool value){ assert(value != raised); raised = value; return true; },
					[&]{ return now; },
					[&](us duration){ now += duration + (raised ? 0 : 8'000); },
					[&](us duration)
					{
						if (wake.last_wait == path::preventive) assert(!raised);
						monitor_time += duration;
						now += duration;
					}, regular);
				assert(!raised && now >= deadline - 250);
				if (slip)
				{
					++delays;
					wake.regular.observe(now, slip, 1, wake.last_wait);
					wake.observe(now, slip);
				}
			}
			take_mixer_detail();
			return std::pair{delays, monitor_time};
		};
		const auto base = simulate(false);
		const auto next = simulate(true);
		assert(next.first && next.first * 2 < base.first);
		if (hardware) assert(next.second * 2 < base.second);
	}
}

static void test_polling_handoff()
{
	using namespace uwp_recovery;
	assert(contiguous_lead(8, [](unsigned n) { return n != 3; }) == 2);
	assert(contiguous_lead(8, [](unsigned n) { return n == 7; }) == 0);
	assert(contiguous_lead(8, [](unsigned) { return true; }) == 7);
	constexpr us now = 1'000'000, original = now + 5'333;
	for (unsigned n : {1u, 7u, 8u, 9u, 16u, 17u})
	for (bool wrap : {false, true})
	for (bool held : {false, true})
	{
		polling_report report;
		polling_handoff h;
		h.commit(1, 3, 0, 1, false, false, 0, report);
		for (unsigned i = 0; i < n; ++i)
			h.commit(2 + i, 3, 3, 0, held && !i, wrap && i == 0, 0, report);
		h.commit(100, 3, 0, 1, false, false, 3, report);
		const bool earned = wrap && held && (n == 8 || n == 16);
		assert(h.limit(now, 51'000, 3, 1, false, original) == original);
		assert(h.limit(now, 51'000, 3, 3, true, original) == original);
		assert(h.limit(now, 51'000, 7, 7, false, original) == original);
		assert(h.limit(now, 39'999, 3, 3, false, original) == original);
		assert(h.limit(now, 65'000, 3, 3, false, original) == original);
		assert(h.limit(now, 51'000, 3, 3, false, now + 500) == now + 500);
		assert(h.limit(now, 51'000, 3, 3, false, original) == (earned ? now + 1'500 : original));
		assert(h.limit(now + 500, 51'000, 3, 3, false, original) == (earned ? now + 1'500 : original));
		h.commit(now + 500, 3, 0, 1, true, false, 5, report);
		assert(h.limit(now + 1000, 51'000, 3, 3, false, original) == original);
		const auto a = report.snapshot(false);
		assert(a[0] == (2u << 16 | 4u << 8));
		assert(a[1] == ((wrap ? 1u : 0u) | (earned ? 0x01010100u : 0u)));
		assert(report.snapshot(true) == a);
		assert(report.snapshot(false)[0] == 0 && report.snapshot(false)[1] == 0);
	}
}

static void test_lbp2_handoff()
{
	using namespace uwp_recovery;
	constexpr us tick = 5333;
	group_guard group;
	const auto train = [&]
	{
		for (unsigned i = 0; i < 8; ++i) group.finish(3, 0, 1, true, false);
	};
	for (us start : {100'000, 200'000})
	{
		train();
		assert(group.limit(start, 55'000, tick, 3, 3, true, false, 0, true) == start + 2 * tick);
		assert(group.finish(3, 3, 0, true, true));
	}
	train();
	const auto stalled = group;
	constexpr us now = 300'000;
	for (us depth : {55'000, 100'000})
	{
		group = stalled;
		assert(group.limit(now, depth, tick, 3, 3, true, false, 0, true) == now + 2'000);
		assert(group.limit(now + 500, depth, tick, 3, 3, true, false, 0, true) == now + 2'000);
		assert(group.limit(now + 800, depth, tick, 3, 3, true, false, now + 1000, true) == now + 1000);
		assert(group.limit(now + 1200, depth, tick, 3, 3, true, false, 0, false) == now + 1000);
		assert(group.finish(3, 0, 1, true, true));
		assert(group.limit(now + 20'000, depth, tick, 3, 3, true, false, 0, true) == now + 20'000 + 2 * tick);
	}
	group = stalled;
	assert(!group.limit(now, 55'000, tick, 3, 1, true, false, 0, true));
	assert(!group.limit(now, 55'000, tick, 3, 3, true, true, 0, true));
	assert(group.limit(now, 55'000, tick, 3, 3, true, false, 0, false) == now + tick);
	group = stalled;
	for (unsigned i = 0; i < 5625; ++i) group.finish(3, 0, 1, true, false);
	assert(group.limit(now, 55'000, tick, 3, 3, true, false, 0, true) == now + 2 * tick);
	uwp_protected_park::audio_detail.recovery16(true);
}

static void test_lbp2_wrapped_recovery()
{
	using namespace uwp_recovery;
	constexpr us tick = 5333, base = 100'000;
	// A delayed commit on a full ring used to leave the deadline behind
	// indefinitely. Model the previous and new gates over all callback
	// phases, with no change to sample count or device cadence.
	for (bool enabled : {false, true})
	for (us phase = 100; phase <= 10'000; phase += 100)
	{
		media_clock clock;
		mix_reserve reserve;
		steady_refill steady;
		us now = 1'000'000, callback = now + phase, samples = 52 * 48;
		const auto depth = [&]{ return samples * 1000 / 48; };
		for (unsigned i = 0; i < 32; ++i)
			assert(!reserve.commit(3, enabled, false, false, 95'000, base, tick));
		assert(!reserve.commit(3, false, true, false, depth(), base, tick));
		clock.period(now - tick - 14'000, 256, 48'000, depth(), 180'000, false, true);
		us repaid = 0, restored = 0;
		for (unsigned i = 0; i < 1000; ++i)
		{
			const auto period = [&]{ return clock.period(now, 256, 48'000, depth(), 180'000, false, true, false, enabled); };
			const auto normal = period();
			assert(normal == period());
			if (!i) assert(clock.refill.deferred == (enabled ? 14'000 : 0));
			const auto dt = steady.period(normal, now, clock.due, tick, 3, true);
			assert(dt >= tick - tick / 24 && dt <= tick + 1);
			now += dt;
			while (callback <= now)
			{
				assert(samples >= 480);
				samples -= 480;
				callback += 10'000;
			}
			const bool ordinary = clock.refill.deferred != 0;
			const bool ready = now <= clock.due + tick / 12;
			assert(!clock.refill.commit(false, depth(), base, tick));
			const auto refund = steady.commit(3, true, ready, depth(), base, tick, clock.refill.deferred, ready, true);
			const auto extra = reserve.commit(3, ready && enabled, false, ordinary, depth(), base, tick);
			assert(!extra || (!ordinary && !refund && extra <= tick / 96));
			if (extra) steady.wrapped_step = extra;
			clock.due -= refund + extra;
			repaid += refund;
			restored += extra;
			samples += 256;
		}
		if (enabled)
		{
			assert(repaid == 14'000 && restored >= 24'000 && restored <= 8 * tick);
			assert(depth() >= 84'000 && depth() < 104'000);
		}
		else assert(!repaid && !restored && depth() < 65'000);
	}
	uwp_protected_park::audio_detail.recovery15(true);
}

int main()
{
	test_lbp2_handoff();
	test_lbp2_wrapped_recovery();
	test_polling_handoff();
	test_regular_wakes();
	{
		using namespace uwp_recovery;
		// A rejection followed by a delivered MIX can leave the group
		// marked busy even while the late writer is filling this slot.
		constexpr us due = 100'000;
		group_guard g;
		const auto probe = [&](us now = 100'000, unsigned age = 7, bool sent = true,
			bool unsafe = false, unsigned holes = 3, unsigned ahead = 0, us depth = 80'000)
		{
			return g.pressure_limit(now, due, depth, 3, holes, 1, ahead, age, sent, unsafe);
		};
		for (unsigned i = 0; i < 7; ++i) g.finish(3, 0, 1, true, false);
		assert(!probe());
		g.finish(3, 0, 1, true, false);
		assert(!probe(due + 2000));
		assert(!probe(due, 8) && !probe(due, 0) && !probe(due, 7, false));
		assert(!probe(due, 7, true, true));
		assert(!probe(due, 7, true, false, 2)); // missing writer was silent
		assert(!probe(due, 7, true, false, 3, 1));
		assert(!probe(due, 7, true, false, 3, 0, 64'999));
		assert(!g.pressure_limit(due, due, 80'000, 7, 1, 1, 0, 7, true, false));
		const auto ready = g;
		// The mixer can enter in its early scheduling margin.
		assert(probe(due - 100) == due + 1900 && probe(due + 500) == due + 1900);
		g = ready;
		for (us delay : {150, 650, 1150, 1650, 1999})
			assert(probe(due + delay) == due + 2000);
		assert(!probe(due + 2000));
		assert(!probe(due + 800, 7, true, true)); // new dependency
		assert(!probe(due + 800, 7, true, false, 3, 0, 63'000));
		assert(!probe(due + 800, 7, true, false, 0)); // writer returned
		assert(!g.finish(3, 0, 1, true, false));
		assert(pressure34.snapshot(false) == 0x10001);
		for (unsigned i = 0; i < 8; ++i)
		{
			assert(!probe());
			g.finish(3, 0, 1, true, false);
		}
		assert(probe(due, 1, true, false, 1, 2) == due + 2000);
		assert(!g.finish(3, 1, 2, true, false)); // peer sound is not a rescue
		for (unsigned i = 0; i < 32; ++i)
		{
			assert(!probe());
			g.finish(3, 0, 1, true, false);
		}
		assert(probe());
		g.finish(3, 0, 0, true, false); // written silence
		assert(pressure34.snapshot(true) == 0x10003 && !pressure34.snapshot(false));
		g = ready;
		g.driven = false;
		assert(!probe());
		g = ready;
		g.until = due + 900;
		assert(!probe()); // no stacking with an existing hold
		g = ready;
		assert(probe());
		g.finish(7, 0, 1, true, false);
		assert(!g.watched && !g.pressure_end && !pressure34.snapshot(false));
	}
	{
		// Under LBP2 MIX pressure the first rejection can precede
		// the first empty slot. Vary that distance across the ring.
		using namespace uwp_recovery;
		constexpr us tick = 5333;
		auto& detail = uwp_protected_park::audio_detail;
		detail.recovery33(true);
		event_refill debt;
		debt.defer(5336);
		assert(debt.fits(tick, 8));
		debt.defer(1);
		assert(!debt.fits(tick, 8) && debt.fits(tick));
		const auto train = [&](unsigned offset, bool lbp2 = true)
		{
			event_gap g;
			for (unsigned i = 16; i; --i)
				g.commit(3, 0, 1, 3, i <= offset, true, 85'000, tick, 0, 100'000,
					i <= offset, lbp2, false, i == offset, true);
			return g;
		};
		const auto hole = [&](event_gap& g, us depth = 85'000, unsigned ahead = 0, unsigned missing = 3,
			bool wrap = false, bool owed = false, bool room = false, us hazard = 0)
		{
			g.commit(3, missing, 0, ahead, true, wrap, depth, tick, hazard, 100'000,
				true, true, owed, false, true, room);
			return g.covered;
		};
		auto g = train(1);
		assert(!hole(g, 64'999) && !hole(g));
		assert(!hole(g = train(1), 88'000, 1));
		assert(!hole(g = train(1), 88'000, 0, 1));
		assert(!hole(g = train(1), 88'000, 0, 3, true));
		assert(!hole(g = train(1), 88'000, 0, 3, false, true));
		assert(!hole(g = train(1), 88'000, 0, 3, false, false, false, 70'000));
		assert(!hole(g = train(9)));
		assert(!hole(g = train(1, false)));
		g = train(2);
		g.restore = 85'000;
		assert(!hole(g));
		g = train(3);
		g.commit(3, 0, 0, 0, true, false, 80'000, tick, 0, 100'000, true, true, false, true, true);
		assert(!hole(g));
		for (unsigned offset = 1; offset <= 8; ++offset)
		{
			g = train(offset);
			assert(!g.stable);
			assert(hole(g, 65'000, 0, 3, false, true, true));
			assert(hole(g, 50'666));
			assert(!hole(g, 50'665) && !hole(g));
		}
		assert(detail.recovery33(true)[1] == (8 | 16u << 16));
		g = train(4);
		assert(hole(g) && !hole(g, 80'000, 3) && !hole(g));
		g = train(8);
		for (unsigned n = 0; n < 8; ++n) assert(hole(g));
		assert(!hole(g));
		assert(detail.recovery33(true)[1] == (2 | 9u << 16));
		std::array<float, 512> pcm{};
		const auto blank = [&](unsigned absent, unsigned prior, unsigned ahead)
		{
			return event_gap::blank_partial(3, absent, prior, ahead, pcm.data(), pcm.size());
		};
		assert(!blank(0, 1, 2) && !blank(3, 1, 2) && !blank(1, 2, 2) && !blank(1, 1, 1));
		pcm.back() = 0.0000001f;
		assert(!blank(1, 1, 2));
		pcm.back() = -0.0f;
		assert(blank(1, 1, 2));
		g = train(3);
		const auto commit = [&](bool zero, unsigned ahead, unsigned sound)
		{
			g.commit(3, 1, sound, ahead, true, false, 86'000, tick, 0, 100'000, true,
				true, false, false, true, false, zero);
			return g.covered;
		};
		assert(commit(true, 2, 0) && !commit(false, 2, 0));
		g = train(3);
		assert(!commit(true, 3, 0));
		g = train(3);
		assert(!commit(true, 2, 2));
		g = train(3);
		assert(commit(true, 2, 0) && hole(g));
		assert(detail.recovery33(true)[1] == (2 | 3u << 16));
		detail.recovery14(true);
	}
	{
		// Repeated MIX rejections while repaying an earlier interruption.
		// The producer writes behind the read index on the second hole.
		using namespace uwp_recovery;
		constexpr us tick = 5333;
		const auto prime = [&](unsigned run, us depth)
		{
			event_gap gap;
			gap.ports = 3;
			gap.restore = 85'000;
			for (unsigned i = 0; i < run; ++i)
				gap.commit(3, 0, 1, 3, true, true, depth, tick, 0, 100'000,
					true, true, true, true, true, true);
			return gap;
		};
		assert(prime(15, 85'000).restore && prime(16, 84'999).restore);
		const auto primed = prime(16, 85'000);
		assert(!primed.restore);
		for (unsigned room = 0; room <= 8; ++room)
		{
			event_refill debt;
			debt.defer(debt.limit - room * tick);
			auto gap = primed;
			for (unsigned i = 0; i < 9; ++i)
			{
				gap.commit(3, 3, 0, 0, true, i != 0, 85'000, tick, 0, 100'000,
					true, true, true, true, true, debt.fits(tick));
				assert(gap.covered == (i < room));
				if (gap.covered) debt.defer(tick);
			}
			assert(debt.deferred == debt.limit && !debt.fits(tick));
		}
		for (unsigned reason = 0; reason < 5; ++reason)
		{
			auto gap = primed;
			gap.commit(3, 3, 0, 0, true, false, 85'000, tick, 0, 100'000,
				true, true, true, true, true, true);
			assert(gap.covered);
			gap.commit(3, reason == 0 ? 1 : 3, reason == 1 ? 1 : 0, reason == 2 ? 1 : 0,
				true, true, reason == 3 ? 50'665 : 85'000, tick, reason == 4 ? 60'000 : 0,
				100'000, true, true, true, true, true, true, true);
			assert(!gap.covered && !gap.span);
		}
		uwp_protected_park::audio_detail.recovery33(true);
		uwp_protected_park::audio_detail.recovery14(true);
	}
	{
		using namespace uwp_recovery;
		constexpr us tick = 5333;
		// Refill for one second between successive LBP2/3 losses.
		// Start at a measured 50 ms reserve with a prior 48 ms debt.
		// Require complete, continuously supplied wraps on both ports.
		unsigned before = 0, after = 0;
		for (const bool accelerated : {false, true})
		for (us phase = 100; phase <= 10'000; phase += 100)
		{
			steady_refill refill;
			event_gap gap;
			media_clock clock;
			us t = 1'000'000, callback = t + phase, samples = 50 * 48, paid = 0;
			const auto level = [&]{ return samples * 1000 / 48; };
			for (unsigned i = 0; i < 196; ++i)
			{
				const bool complete = i < 188;
				assert(clock.select(t, 2, 0, 0));
				const auto proposed = clock.period(t, 256, 48'000, level(), 180'000, false, complete);
				if (!i) clock.refill.defer(48'000);
				const auto step = refill.period(proposed, t, clock.due, tick, 3, complete);
				assert(step >= tick - tick / 24 && step <= tick + 1);
				if (!complete || i < 16) assert(step >= tick);
				t += step;
				while (callback <= t)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
				gap.commit(3, complete ? 0 : 3, complete ? 1 : 0, complete ? 3 : 0, !complete,
					complete, level(), tick, 0, 100'000, !complete, true, clock.refill.deferred != 0, !complete, accelerated);
				if (gap.covered)
				{
					++(accelerated ? after : before);
					clock.refill.defer(tick);
				}
				const auto delta = refill.commit(3, true, complete, level(), 100'000, tick,
					clock.refill.deferred, complete, accelerated);
				paid += delta;
				assert(paid <= 48'000 && delta <= tick / 24);
				clock.due -= delta;
				if (!gap.covered) samples += 256;
				clock.finish(complete ? 0 : 3, complete);
			}
		}
		assert(before == 170 && after == 701);
		uwp_protected_park::audio_detail.recovery14(true);
		uwp_protected_park::audio_detail.recovery15(true);
		// Never grant the faster step on a partial supply, across a
		// restart, or using a balance larger than the original loss.
		steady_refill r;
		us owed = 4000;
		for (unsigned i = 0; i < 16; ++i)
			r.commit(3, true, true, 68'000, 100'000, tick, owed, true, true);
		assert(r.wrapped_step == tick / 24);
		assert(r.commit(3, true, true, 84'999, 100'000, tick, owed, true, true) == 1);
		assert(!r.commit(3, true, false, 65'000, 100'000, tick, owed, true, true));
		assert(!r.wrapped_step && !r.supplied_run);
		for (unsigned i = 0; i < 16; ++i)
			r.commit(3, true, true, 69'000, 100'000, tick, owed, false, true);
		assert(!r.supplied_run && r.commit(3, true, true, 68'000, 100'000, tick, owed, true, true) == tick / 96);
		assert(!r.commit(7, true, true, 65'000, 100'000, tick, owed, true, true) && r.supplied_run == 1);
		uwp_protected_park::audio_detail.recovery15(true);
		for (const bool repaying : {false, true})
		for (const bool story : {false, true})
		for (unsigned depth : {79'999u, 80'000u, 90'000u})
		{
			event_gap e;
			e.ports = 3;
			e.stable = 16;
			e.restore = 90'000;
			e.commit(3, 3, 0, 0, true, false, depth, tick, 0, 100'000, true, false, repaying, true, story);
			assert(e.covered == (story && !repaying && depth >= 80'000));
		}
		uwp_protected_park::audio_detail.recovery14(true);
	}
	{
		using namespace uwp_recovery;
		// The .30 LBP2 run spent minutes near 39 ms, too shallow
		// for any coverage. Model a writer that refills all the way
		// round the ring, then misses an entire ring during loading.
		constexpr us tick = 5333;
		assert(!steady_refill::supplied_wrap(false, true, 3, 3, 0));
		assert(!steady_refill::supplied_wrap(true, false, 3, 3, 0));
		assert(!steady_refill::supplied_wrap(true, true, 3, 1, 0));
		assert(!steady_refill::supplied_wrap(true, true, 3, 3, 1));
		assert(!steady_refill::supplied_wrap(true, true, 1, 1, 0));
		assert(!steady_refill::supplied_wrap(true, true, 0, 0, 0));
		for (const bool enable : {false, true})
		for (const us initial : {40u, 45u})
		for (const us debt : {24'850u, 48'000u})
		for (us phase = 100; phase <= 10'000; phase += 100)
		{
			steady_refill slow;
			media_clock clock;
			event_gap event;
			us now = 1'000'000, callback = now + phase, samples = initial * 48, paid = 0;
			unsigned covered = 0;
			const auto depth = [&]{ return samples * 1000 / 48; };
			for (unsigned i = 0; i < 1108; ++i)
			{
				const bool hole = i >= 1100;
				const bool supplied = slow.supplied_wrap(enable, !hole, 3, hole ? 0 : 3, 0);
				assert(clock.select(now, 2, 0, 0));
				const auto normal = clock.period(now, 256, 48'000, depth(), 180'000, false, !hole);
				if (!i) clock.refill.defer(debt);
				const auto step = slow.period(normal, now, clock.due, tick, 3, supplied);
				assert(step == slow.period(normal, now, clock.due, tick, 3, supplied));
				assert(step >= tick - tick / 96 && step <= tick + 1);
				assert(!hole || step >= tick);
				assert(slow.period(tick, now, now + 1, tick, 3, false) == tick);
				assert(slow.period(tick, now, now + 1, tick, 7, supplied) == tick);
				assert(slow.period(tick, now, now, tick, 3, supplied) == tick);
				assert(slow.period(tick + 100, now, now + 1, tick, 3, supplied) == tick + 100);
				now += step;
				while (callback <= now)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
				event.commit(3, hole ? 3 : 0, hole ? 0 : 1, hole ? 0 : 3, hole, !hole,
					depth(), tick, 0, 100'000, hole, true, clock.refill.deferred != 0, hole);
				if (event.covered)
				{
					assert(hole);
					++covered;
					clock.refill.defer(tick);
				}
				assert(!clock.refill.commit(false, depth(), 100'000, tick));
				const bool ready = supplied && now <= clock.due + tick / 12;
				const auto refund = slow.commit(3, true, ready, depth(), 100'000, tick, clock.refill.deferred, ready);
				assert(refund <= tick / 96 && (i >= 15 || !refund) && (!hole || !refund));
				paid += refund;
				clock.due -= refund;
				if (!event.covered) samples += 256;
				clock.finish(hole ? 3 : 0, !hole);
			}
			assert(paid <= debt);
			if (!enable) assert(!paid && !covered);
			else if (debt < 48'000) assert(paid == debt && covered >= 1);
			else if (initial == 40) assert(paid == debt && covered >= 5);
			else assert(paid >= 45'000 && covered >= 7);
			assert(depth() >= 32'000 && depth() < 65'000);
		}
		uwp_protected_park::audio_detail.recovery15(true);
		uwp_protected_park::audio_detail.recovery14(true);
	}
	{
		using namespace uwp_recovery;
		constexpr us tick = 5333;
		auto& detail = uwp_protected_park::audio_detail;
		const auto play = [&](event_gap& e, unsigned missing, unsigned sound,
			us depth = 56'000, bool owed = false, unsigned ahead = 0, bool wrap = false, us hazard = 0)
		{
			e.commit(3, missing, sound, ahead, false, wrap, depth, tick, hazard, 180'000, false, true, owed);
			return e.covered;
		};
		const auto train = [&](unsigned slots)
		{
			event_gap e;
			for (unsigned i = 0; i < 16; ++i) assert(!play(e, 0, 3));
			for (unsigned i = 0; i < slots; ++i) assert(!play(e, 3, 0));
			for (unsigned i = 0; i < 16; ++i) assert(!play(e, 0, 3));
			return e;
		};
		for (unsigned n : {1u, 7u, 9u, 16u})
		{
			auto e = train(n);
			assert(!play(e, 3, 0));
		}
		auto e = train(8);
		const auto learned = e;
		assert(play(e, 3, 0));
		assert(play(e, 3, 0, 50'666, true));
		assert(!play(e, 3, 0, 50'665, true));
		assert(!play(e, 3, 0, 90'000, true));
		assert(detail.recovery19(false)[0] == 0x20001u);
		assert(detail.recovery19(true)[0] == 0x20001u);
		assert(!detail.recovery19(false)[0]);
		assert(!play(e = learned, 3, 0, 80'000, true));
		assert(!play(e = learned, 3, 0, 80'000, false, 1));
		assert(!play(e = learned, 3, 0, 80'000, false, 0, true));
		assert(!play(e = learned, 3, 0, 80'000, false, 0, false, 50'000));
		assert(!play(e = learned, 0, 0));
		assert(!e.lease);
		assert(!play(e = learned, 1, 2));
		assert(!e.lease);
		e = learned;
		e.commit(7, 7, 0, 0, false, false, 90'000, tick, 0, 180'000, false, true);
		assert(!e.lease && !e.covered);
		e = learned;
		for (unsigned i = 0; i < 5625; ++i) assert(!play(e, 0, 1));
		assert(!play(e, 3, 0));
		e = learned;
		for (unsigned i = 0; i < 8; ++i) assert(play(e, 3, 0, 100'000, i != 0));
		assert(!play(e, 3, 0, 100'000, true));
		assert(!e.lease);
		detail.recovery14(true);
		detail.recovery19(true);
		uwp_protected_park::recovery_observations saturated;
		saturated.lead_gaps = saturated.lead_limits = saturated.ring_returns = saturated.ring_covered = UINT32_MAX;
		assert(saturated.recovery19(false)[0] == UINT32_MAX && saturated.recovery19(true)[1] == UINT32_MAX);
	}
	{
		// Reproduce LBP2's two-port, one-audible-writer pressure cycle.
		// A return at the same index after eight holes must follow a
		// full MIX queue and a new healthy ring before earning extra time.
		using namespace uwp_recovery;
		constexpr us tick = 5333, start = 100'000, depth = 55'000;
		const auto train = [&](unsigned gap, bool full, bool learn, unsigned healthy)
		{
			event_gap e;
			const auto commit = [&](bool hole, bool pressure)
			{
				e.commit(3, hole ? 3 : 0, hole ? 0 : 1, 0, pressure, false,
					depth, tick, 0, 100'000, false, learn, false, pressure);
			};
			for (unsigned i = 0; i < 16; ++i) commit(false, false);
			for (unsigned i = 0; i < gap; ++i) commit(true, full && i == 3);
			for (unsigned i = 0; i < healthy; ++i) commit(false, false);
			return e;
		};
		for (const auto& no : {train(8, false, true, 8), train(8, true, false, 8),
			train(8, true, true, 7), train(7, true, true, 8), train(9, true, true, 8)})
			assert(!no.retry_ring(3));
		auto e = train(8, true, true, 8);
		assert(e.retry_ring(3) && !e.retry_ring(7));
		group_guard g;
		uwp_continuity::writer_guard writer;
		uwp_continuity::counters stats;
		for (unsigned i = 8; i; --i)
		{
			g.finish(3, 0, 1, true, false);
			writer.finish(start - tick * i, 3, 0, 1, stats);
		}
		const auto ready = g;
		assert(g.limit(start, depth, tick, 3, 3, true, false, 0) == start + tick);
		g = ready;
		assert(g.limit(start, depth, tick, 3, 3, true, false, start + 800, true) == start + 800);
		g = ready;
		assert(g.limit(start, 47'000, tick, 3, 3, true, false, 0, true) == start + tick);
		g = ready;
		assert(!g.limit(start, depth, tick, 3, 3, true, true, 0, true));
		assert(!g.limit(start, depth, tick, 3, 1, true, false, 0, true));
		assert(g.limit(start, depth, tick, 3, 3, true, false, 0, true) == start + 2 * tick);
		assert(g.limit(start + 1000, 39'999, tick, 3, 3, true, false, 0, true) == start + tick);
		assert(g.limit(start + 2000, depth, tick, 3, 3, true, false, 0, true) == start + tick);
		g = ready;
		for (us elapsed = 0; elapsed < 8'000; elapsed += 500)
		{
			const auto queued = elapsed >= 4000 ? depth - 10'000 : depth;
			const auto until = g.limit(start + elapsed, queued, tick, 3, 3, true, false, 0, e.retry_ring(3));
			assert(until == start + 2 * tick);
			assert(writer.check(start + elapsed, queued, 3, 3, 0, false, false, stats, false, until));
		}
		assert(!writer.check(start + 8000, depth - 10'000, 3, 0, 0, false, false, stats));
		writer.finish(start + 8000, 3, 0, 1, stats);
		assert(stats.n[uwp_continuity::returned_sound] == 1);
		e.finish_probe(g);
		assert(g.finish(3, 0, 1, true, true) && !g.ordinary_until);
		e.commit(3, 0, 1, 0, false, false, depth, tick, 0, 100'000, true, true);
		assert(!e.retry_ring(3) && e.lease);
		assert(g.limit(start + 20'000, depth, tick, 3, 3, true, false, 0, e.retry_ring(3)) == start + 20'000 + tick);
		e.commit(3, 3, 0, 0, true, false, depth, tick, 0, 100'000, false, true);
		assert(!e.retry_ring(3));
		assert(!pace_consumer(false, true, true, false, depth));
		assert(!pace_consumer(true, true, true, false, depth, true));
		assert(!pace_consumer(false, true, true, true, depth, true));
		assert(!pace_consumer(false, true, true, false, 46'999, true));
		const bool paced = pace_consumer(false, true, true, false, depth, true);
		assert(paced);
		media_clock clock;
		clock.period(start, 256, 48'000, depth, 180'000, true, true);
		const auto now = start + tick + 8'000;
		const auto dt = clock.period(now, 256, 48'000, depth, 180'000, false, false, paced);
		assert(dt == tick && clock.refill.deferred == 8000);
		assert(clock.period(now + dt, 256, 48'000, depth, 180'000, true, true) >= tick);
		auto& detail = uwp_protected_park::audio_detail;
		detail.recovery14(true);
		detail.recovery16(true);
		detail.recovery19(true);
	}
	{
		using namespace uwp_protected_park;
		assert(regular_stream(true, 1, 4, false));
		assert(!regular_stream(false, 1, 4, false));
		assert(!regular_stream(true, 0, 4, false));
		assert(!regular_stream(true, 3, 4, false));
		assert(!regular_stream(true, 1, 3, false));
		assert(!regular_stream(true, 1, 4, true));

		recovery_observations detail{};
		detail.regular(1'999);
		detail.regular(2'000);
		detail.reserve_us = 42'665;
		detail.uncovered = 99;
		const auto expected = detail.recovery18(false);
		assert(expected[0] == 0x10002u && expected[1] == (4266u | 99u << 16));
		assert(detail.recovery18(true) == expected);
		assert(!detail.recovery18(false)[0] && !detail.recovery18(false)[1]);
		detail.regular_waits = UINT64_MAX;
		detail.reserve_us = detail.uncovered = UINT32_MAX;
		assert(detail.recovery18(false)[0] == UINT32_MAX && detail.recovery18(true)[1] == UINT32_MAX);
	}
	{
		// After losing a reserve, only a stable, audible MIX stream may
		// restore it. Never overlap ordinary repayment or a pressure run.
		using namespace uwp_recovery;
		constexpr us tick = 5333;
		mix_reserve r;
		const auto train = [&](us depth)
		{
			for (unsigned i = 0; i < 32; ++i)
				assert(!r.commit(3, true, false, false, depth, 100'000, tick));
		};
		train(49'000);
		assert(!r.commit(3, false, true, true, 49'000, 100'000, tick));
		assert(!r.remaining);
		train(100'000);
		assert(!r.commit(3, false, true, true, 39'000, 100'000, tick));
		assert(r.remaining && r.target == 100'000 - tick);
		assert(!r.commit(3, true, false, true, 49'000, 100'000, tick));
		for (unsigned i = 0; i < 15; ++i)
			assert(!r.commit(3, true, false, false, 49'000, 100'000, tick));
		assert(!r.commit(3, false, false, false, 49'000, 100'000, tick));
		for (unsigned i = 0; i < 15; ++i)
			assert(!r.commit(3, true, false, false, 49'000, 100'000, tick));
		const auto armed = r;
		assert(!r.commit(3, true, false, false, 95'000, 100'000, tick) && !r.remaining);
		r = armed;
		assert(!r.commit(3, true, false, false, 73'000, 75'000, tick) && !r.remaining);
		r = armed;
		assert(!r.commit(7, true, false, false, 49'000, 100'000, tick) && !r.remaining);
		r = armed;
		for (unsigned i = 0; i < 2000; ++i)
			assert(!r.commit(3, false, false, false, 49'000, 100'000, tick));
		assert(!r.remaining);
		// Reproduce the shallow .17 LBP2 plateau with 10 ms callback
		// phases and a 48 kHz fractional clock. No extra guest samples.
		for (us phase = 100; phase <= 10'000; phase += 100)
		{
			r = armed;
			media_clock clock;
			us now = 1'000'000, callback = now + phase, samples = 54 * 48, paid = 0;
			const auto depth = [&]{ return samples * 1000 / 48; };
			for (unsigned i = 0; i < 1000; ++i)
			{
				assert(clock.select(now, 2, 0, 0));
				const auto dt = clock.period(now, 256, 48'000, depth(), 180'000, true, true);
				assert(dt >= tick - tick / 96 && dt <= tick + 1);
				now += dt;
				while (callback <= now)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
				const auto step = r.commit(3, true, false, false, depth(), 100'000, tick);
				assert(step <= tick / 96);
				paid += step;
				clock.due -= step;
				clock.finish(0, true);
				samples += 256;
			}
			assert(paid <= 8 * tick && paid >= 37'000);
			assert(depth() >= 84'000 && depth() < 104'000);
		}
	}
	{
		using namespace uwp_recovery;
		auto& detail = uwp_protected_park::audio_detail;
		assert(detail.recovery16(true) == 0);
		constexpr us tick = 5333;
		group_guard g;
		for (unsigned i = 0; i < 7; ++i)
			g.finish(3, 0, 1, false, false);
		assert(!g.limit(1000, 60'000, tick, 3, 3, false, false, 0));
		g.finish(3, 0, 1, false, false);
		assert(g.protect(3, 42'666) && !g.protect(3, 65'000) && !g.protect(7, 23'000));
		// Do not shrink partial writer holds, decoder time, or a hold
		// for an unrelated port. Preserve any earlier producer deadline.
		assert(g.limit(1000, 60'000, tick, 3, 1, false, false, 9000) == 9000);
		assert(!g.limit(1000, 60'000, tick, 7, 7, false, false, 0));
		assert(!g.limit(1000, 60'000, tick, 3, 3, true, false, 0));
		assert(!g.limit(1000, 60'000, tick, 3, 3, false, true, 0));
		assert(g.limit(1000, 60'000, tick, 3, 3, false, false, 2500) == 2500);
		assert(g.limit(1000, 60'000, tick, 3, 3, false, false, 0) == 1000 + tick);
		assert(g.limit(3000, 60'000, tick, 3, 3, false, false, 0) == 1000 + tick);
		assert(g.limit(3000, 33'000, tick, 3, 3, false, false, 3500) == 3500);
		assert(g.finish(3, 0, 1, false, true));
		assert(detail.recovery16(false) == 257);
		assert(g.limit(2000, 100'000, tick, 3, 3, false, false, 0) == 2000 + tick * 2);
		assert(g.finish(3, 3, 0, false, true));
		for (unsigned i = 1; i < 16; ++i)
		{
			assert(g.protect(3, 42'666));
			g.finish(3, 3, 0, false, false);
		}
		assert(!g.protect(3, 42'666));
		assert(detail.recovery16(true) == 258 && !detail.recovery16(false));
		detail.single_probes = 300;
		detail.single_rescues = 27;
		detail.group_probes = 999;
		detail.group_rescues = 11;
		assert(detail.recovery16(true) == 0x1bff0bffu);
	}
	{
		// Sweep the 10 ms host callback phase with a whole-group miss.
		// Compare identical eight-slot holes, including the old hold time,
		// near the observed polling depth and with a deeper MIX queue.
		using namespace uwp_recovery;
		constexpr us tick = 5333;
		for (bool events : {false, true})
		for (us phase = 100; phase <= 10'000; phase += 100)
		for (bool capped : {false, true})
		{
			uwp_continuity::writer_guard writers;
			uwp_continuity::counters stats;
			polling_gap poll;
			event_gap event;
			group_guard group;
			us now = 1'000'000, callback = now + phase;
			us samples = (events ? 108 : 62) * 48;
			const auto depth = [&]{ return samples * 1000 / 48; };
			const auto advance = [&](us elapsed)
			{
				now += elapsed;
				while (callback <= now)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
			};
			for (unsigned i = 0; i < 16; ++i)
			{
				group.finish(3, 0, 1, events, false);
				writers.finish(now, 3, 0, 1, stats, 3);
				if (events) event.commit(3, 0, 1, 3, false, false, depth(), tick, 0);
				else poll.commit(3, 0, 1, 3, false, depth(), tick);
			}
			const auto start = now;
			unsigned covered = 0;
			for (unsigned i = 0; i < 8; ++i)
			{
				for (;;)
				{
					us until = events ? 0 : poll.deadline(now, depth(), tick, 3, 3, 0);
					if (capped) until = group.limit(now, depth(), tick, 3, 3, events, i != 0, until);
					if (!writers.check(now, depth(), 3, 3, 0, i != 0, false, stats, !events, until)) break;
					advance((std::min)(writers.until - now, us{500}));
				}
				if (!i && capped) assert(now - start <= 2 * tick);
				const bool held = group.finish(3, 3, 0, events, writers.held);
				if (events)
					event.commit(3, 3, 0, 0, false, i != 0, depth(), tick, 0, 100'000, capped && (held || event.span));
				else poll.commit(3, 3, 0, 0, false, depth(), tick, i != 0);
				if (poll.covered || event.covered)
				{
					assert(depth() >= 32'000 + tick);
					++covered;
				}
				else samples += 256;
				writers.finish(now, 3, 3, 0, stats);
				advance(tick);
			}
			if (!capped) assert(!covered);
			else if (events) assert(covered == 8);
			else assert(covered >= 3);
		}
		take_mixer_detail();
		auto& detail = uwp_protected_park::audio_detail;
		detail.recovery16(true);
		detail.recovery14(true);
		detail.read(true);
	}
	{
		using namespace uwp_recovery;
		auto& detail = uwp_protected_park::audio_detail;
		detail.recovery15(true);
		constexpr us tick = 5333;
		steady_refill slow;
		us owed = 42'664;
		for (unsigned i = 0; i < 15; ++i) assert(!slow.commit(3, false, true, 55'000, 90'000, tick, owed));
		const auto trained = slow;
		for (unsigned reason = 0; reason < 6; ++reason)
		{
			auto interrupted = trained;
			us balance = reason == 4 ? 0 : owed;
			const auto amount = interrupted.commit(reason == 0 ? 1 : reason == 1 ? 7 : 3, reason == 2,
				reason != 3, reason == 5 ? 90'000 : 55'000, 90'000, tick, balance);
			assert(!amount && balance == (reason >= 4 ? 0 : owed));
			assert(!interrupted.commit(3, false, true, 55'000, 90'000, tick, owed));
		}
		assert(slow.commit(3, false, true, 89'995, 90'000, tick, owed) == 5);
		assert(owed == 42'659);
		owed = 47;
		assert(slow.commit(3, false, true, 55'000, 90'000, tick, owed) == 47 && !owed);
		// A callback can leave the observed pre-gap depth higher than
		// the clock's own repayment limit. Still require a full stable
		// run, through that limit, before covering another MIX outage.
		event_gap event;
		for (unsigned i = 0; i < 8; ++i) event.commit(3, 0, 1, 0, false, false, 105'000, tick, 0, 100'000);
		event.commit(3, 3, 0, 0, true, false, 105'000, tick, 0, 100'000);
		assert(event.covered && event.restore == 100'000 - tick);
		for (unsigned i = 0; i < 8; ++i) event.commit(3, 0, 1, 0, false, false, 94'666, tick, 0, 100'000);
		assert(event.restore);
		event.commit(3, 0, 1, 0, false, false, 94'667, tick, 0, 100'000);
		assert(!event.restore);
		detail.recovery14(true);
		detail.phrase_matches = 3;
		assert(detail.recovery15(false) == 0x30005u);
		assert(detail.recovery15(true) == 0x30005u);
		assert(!detail.recovery15(false));
		detail.steady_us = UINT32_MAX;
		detail.phrase_matches = UINT32_MAX;
		assert(detail.recovery15(true) == UINT32_MAX);
	}
	{
		using namespace uwp_recovery;
		// A 100 ms output queue before and after two eight-slot holes.
		// The guest supplies each new block only after the prior index
		// or MIX notification. No lookahead, even on healthy intervals.
		constexpr us tick = 5333;
		for (bool driven : {false, true})
		for (bool enable : {false, true})
		for (us phase = 100; phase <= 10'000; phase += 100)
		{
			media_clock clock;
			steady_refill slow;
			polling_gap poll;
			event_gap event;
			us now = 1'000'000, callback = now + phase, samples = 100 * 48;
			unsigned bridged[2]{};
			us earned = 0, paid = 0;
			const auto depth = [&]{ return samples * 1000 / 48; };
			for (unsigned i = 0; i < 1800; ++i)
			{
				const bool hole = (i >= 32 && i < 40) || (i >= 920 && i < 928);
				assert(clock.select(now, 2, 0, 0));
				const auto paced = pace_consumer(!driven, hole, hole, false, depth());
				const auto step = clock.period(now, 256, 48000, depth(), 180'000, !hole, false, paced);
				assert(step >= tick - tick / 96 && (!hole || step >= tick));
				now += step;
				while (callback <= now)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
				if (driven)
				{
					event.commit(3, hole ? 3 : 0, hole ? 0 : 1, 0, hole, false, depth(), tick, 0, enable ? 100'000 : 0);
					if (event.covered) clock.refill.defer(tick);
					assert(!clock.refill.commit(false, depth(), 100'000, tick));
				}
				else assert(!poll.commit(3, hole ? 3 : 0, hole ? 0 : 1, 0, false, depth(), tick));
				if (enable)
				{
					auto& balance = driven ? clock.refill.deferred : poll.credit;
					const us refund = slow.commit(3, driven, !hole, depth(), driven ? 100'000 : (std::min<us>)(100'000, poll.horizon), tick, balance);
					assert(refund <= tick / 96 && (!hole || !refund));
					clock.due -= refund;
					paid += refund;
				}
				if (poll.covered || event.covered)
				{
					assert(hole);
					++bridged[i >= 920];
					earned += tick;
				}
				else samples += 256;
				assert(paid <= earned && depth() >= 40'000 && depth() < 112'000);
				clock.finish(hole ? 3 : 0, !hole);
			}
			assert(bridged[0] == (driven ? 4u : 8u));
			assert(bridged[1] == (enable ? bridged[0] : 0u));
			if (enable) assert(depth() >= 87'000);
		}
		uwp_protected_park::audio_detail.recovery15(true);
		uwp_protected_park::audio_detail.recovery14(true);
		uwp_protected_park::audio_detail.read(true);
		take_mixer_detail();
	}
	{
		using namespace uwp_recovery;
		auto& detail = uwp_protected_park::audio_detail;
		assert(!detail.recovery14(true));
		constexpr us tick = 5333;
		event_gap group;
		for (unsigned i = 0; i < 8; ++i)
			group.commit(3, 0, 1, 3, false, false, 80'000, tick, 0);
		const auto saved = group;
		auto refuses = [=](unsigned ports, unsigned holes, unsigned sound, unsigned ahead,
			bool blocked, bool wrapping, us depth, us hazard)
		{
			auto test = saved;
			test.commit(ports, holes, sound, ahead, blocked, wrapping, depth, tick, hazard);
			assert(!test.covered);
		};
		refuses(3, 3, 0, 0, false, false, 80'000, 0);
		refuses(3, 3, 0, 0, true, true, 80'000, 0);
		refuses(3, 3, 0, 1, true, false, 80'000, 0);
		refuses(3, 2, 1, 0, true, false, 80'000, 0);
		refuses(3, 0, 0, 0, true, false, 80'000, 0);
		refuses(1, 1, 0, 0, true, false, 80'000, 0);
		refuses(7, 7, 0, 0, true, false, 80'000, 0);
		refuses(3, 3, 0, 0, true, false, 50'665, 0);
		refuses(3, 3, 0, 0, true, false, 80'000, 50'000);
		// An eight-slot hole at 48 kHz. Keep every MIX notification,
		// cover at most its first four slots and recheck callback depth.
		for (unsigned i = 0; i < 8; ++i)
		{
			group.commit(3, 3, 0, 0, true, i > 0, 80'000 - i * tick, tick, 0);
			assert(group.covered == (i < 4));
		}
		for (unsigned i = 0; i < 8; ++i)
			group.commit(3, 0, 1, 3, false, false, 60'000, tick, 0);
		group.commit(3, 3, 0, 0, true, false, 60'000, tick, 0);
		assert(!group.covered);
		for (unsigned i = 0; i < 8; ++i)
			group.commit(3, 0, 1, 3, false, false, 80'000, tick, 0);
		group.commit(3, 3, 0, 0, true, false, 50'666, tick, 0);
		assert(group.covered);
		group.commit(3, 3, 0, 0, true, false, 40'666, tick, 0);
		assert(!group.covered);
		detail.softened.fetch_add(2);
		assert(detail.recovery14(false) == 0x00020005);
		assert(detail.recovery14(true) == 0x00020005);
		assert(!detail.recovery14(false));
	}
	{
		using namespace uwp_protected_park;
		using uwp_recovery::mixer_wake;
		assert(eligible(61'333, true, true, false, false));
		assert(eligible(59'303, true, true, false, false));
		assert(!eligible(100'000, true, true, false, false));
		assert(!eligible(50'000, false, true, true, false));
		assert(!eligible(50'000, true, true, false, true));
		assert(!eligible(50'000, true, false, false, false));
		assert(eligible(50'000, true, false, true, false));

		us now = 100'000;
		bool raised = false;
		unsigned promotions{}, restores{};
		const auto priority = [&](bool up)
		{
			assert(up != raised);
			raised = up;
			++(up ? promotions : restores);
			return true;
		};
		const auto clock = [&]{ return now; };
		const auto monitor = [&](us n){ assert(!raised); now += n; };
		const auto sleep = [&](us n){ assert(raised); now += n; };
		const auto normal = [&](us n){ assert(!raised); now += n; };
		mixer_wake w;
		// First vulnerable wait can be protected, before any overrun.
		assert(!w.scheduled_wait(now + 5333, 250, true, false, priority, clock, sleep, monitor, true));
		assert(now == 105'083 && promotions == 1 && restores == 1 && !raised && w.last_wait == path::preventive);
		assert(!w.scheduled_wait(now + 500, 0, true, true, priority, clock, normal, monitor, true));
		assert(w.last_wait == path::probe);
		assert(!w.scheduled_wait(now + 1900, 250, true, false, priority, clock, normal, monitor, true));
		assert(w.last_wait == path::ordinary && promotions == 1);
		// A signaled sleep cannot cause back-to-back priority changes.
		assert(!w.scheduled_wait(now + 5333, 250, true, false, priority, clock,
			[&](us){ assert(raised); }, monitor, true));
		assert(!w.scheduled_wait(now + 5333, 250, true, false, priority, clock, normal, monitor, true));
		assert(promotions == 2 && restores == 2 && !raised && w.last_wait == path::ordinary);
		assert(w.scheduled_wait(now + 5333, 250, false, false, priority, clock,
			[&](us n){ sleep(n); now += 87'306; }, monitor, true) == 87'056);
		assert(promotions == 3 && restores == 3 && !raised && w.last_wait == path::preventive);
		// Failure reverts to ordinary scheduling, including future sleeps.
		assert(!w.scheduled_wait(now + 5333, 250, true, false,
			[](bool){ return false; }, clock, normal, monitor, true));
		assert(w.priority_failed && w.last_wait == path::ordinary);
		assert(!w.scheduled_wait(now + 5333, 250, true, false, priority, clock, normal, monitor, true));
		assert(promotions == 3);
		assert(uwp_recovery::take_mixer_detail()[uwp_recovery::priority_errors] == 1);

		observations counters;
		counters.record(path::preventive, 1'999, 30'000);
		counters.record(path::preventive, 2'000, 41'000);
		counters.record(path::probe, 87'056, 59'303);
		counters.record(path::reactive, 5'000, 71'000);
		const auto snapshot = counters.read(false);
		assert(snapshot[0] == 0x10002 && snapshot[1] == ((8705u << 16) | (3u << 14) | 593u));
		assert(snapshot == counters.read(true));
		assert(!counters.read(false)[0] && !counters.read(false)[1]);
		for (unsigned i = 0; i < 65536; ++i) counters.record(path::preventive, UINT64_MAX, UINT64_MAX);
		const auto saturated = counters.read(true);
		assert(saturated[0] == UINT32_MAX && saturated[1] == 0xffffbfff);
	}
	{
		using namespace uwp_recovery;
		mixer_wake w;
		us now = 1'000'000, parked{}, monitored{}, promotions{}, restores{};
		bool raised{};
		const auto priority = [&](bool up)
		{
			assert(up != raised);
			raised = up;
			++(up ? promotions : restores);
			return true;
		};
		const auto clock = [&]{ return now; };
		const auto park = [&](us n){ assert(raised); parked += n; now += n; };
		const auto monitor = [&](us n){ monitored += n; now += n; };
		const auto test = [&] { return w.scheduled_wait(now + 5333, 250, true, true, priority, clock, park, monitor); };
		w.observe(now, 13'000);
		assert(!test() && !promotions && !parked && monitored == 5083);
		w.observe(now, 2'000);
		assert(!w.scheduled_wait(now + 500, 0, true, true, priority, clock, park, monitor));
		assert(!promotions);
		assert(!test() && promotions == 1 && restores == 1 && !raised);
		assert(parked == 4433 && monitored == 5083 + 500 + 650);
		// A late park never repeats the wait or leaks its priority.
		assert(w.scheduled_wait(now + 5333, 250, true, true, priority, clock,
			[&](us n){ park(n); now += 15'000; }, monitor) == 14'100);
		assert(promotions == 2 && restores == 2 && !raised);
		// A short signaled park restores before the next outer loop.
		assert(!w.scheduled_wait(now + 5333, 250, true, true, priority, clock, [](us){}, monitor));
		assert(promotions == 3 && restores == 3 && !raised);
		auto denied = w;
		assert(!denied.scheduled_wait(now + 5333, 250, true, true,
			[](bool){ return false; }, clock, park, monitor));
		assert(denied.priority_failed);
		assert(!denied.scheduled_wait(now + 5333, 250, true, true, priority, clock, park, monitor));
		assert(promotions == 3);
		now = w.park_until;
		assert(!test() && promotions == 3);
		auto counts = take_mixer_detail();
		assert(counts[priority_waits] == 3 && counts[priority_late] == 1 && counts[priority_errors] == 1);
		assert(!take_mixer_detail()[priority_waits]);
		assert(w.event_deadline(now, 100'000, 3, 3) == now + 61'000);
		assert(!w.event_deadline(now, 100'000, 3, 2));
		w.observe(now, 92'000);
		assert(w.event_deadline(now, 135'000, 3, 3) == now + 17'000);
		assert(w.event_deadline(now, 115'000, 3, 3) == now);
		assert(!w.event_deadline(now + 500'000, 115'000, 3, 3));
	}
	{
		using namespace uwp_recovery;
		using uwp_protected_park::audio_detail;
		constexpr us tick = 5333;
		audio_detail.read(true);
		// A normal media period never earns refill time, even with little
		// queued audio. A later queue-pressure rebase can earn it once.
		media_clock clock;
		assert(clock.select(100'000, 2, 0, 0));
		assert(clock.period(100'000, 256, 48000, 95'000, 180'000, true, true) == tick);
		assert(!clock.refill.commit(true, 54'000, 100'000, tick));
		assert(clock.period(135'333, 256, 48000, 65'000, 180'000, false, false, true) == tick);
		assert(clock.refill.deferred == 30'000);
		clock.period(135'333, 256, 48000, 65'000, 180'000, false, false, true);
		assert(clock.refill.deferred == 30'000);
		auto reserve = clock.refill;
		for (unsigned i = 0; i < 7; ++i) assert(!reserve.commit(true, 54'000, 100'000, tick));
		assert(!reserve.commit(false, 54'000, 100'000, tick));
		for (unsigned i = 0; i < 7; ++i) assert(!reserve.commit(true, 54'000, 100'000, tick));
		us recovered{};
		for (unsigned i = 0; i < 500; ++i)
		{
			const us step = reserve.commit(true, 54'000 + recovered, 100'000, tick);
			assert(step <= tick / 24);
			recovered += step;
		}
		assert(recovered == 30'000 && !reserve.deferred);
		assert(audio_detail.read(true)[1] == (3000u << 16));
		reserve.defer(240'000);
		assert(reserve.deferred == 48'000);
		assert(!reserve.commit(true, 95'000, 100'000, tick) && !reserve.deferred);
		assert(!clock.select(140'000, 1, 0, 0) && !clock.refill.deferred);

		polling_gap group;
		for (unsigned i = 0; i < 8; ++i) group.commit(3, 0, 1, 3, false, 90'000, tick);
		auto initial = group;
		initial.commit(3, 3, 0, 0, false, 90'000, tick, true);
		assert(!initial.covered);
		for (unsigned i = 0; i < 8; ++i)
		{
			// Complete a burst even if the old reader slot has been
			// refilled behind us. Never wait for it or borrow twice.
			group.commit(3, 3, 0, i == 7 ? 3 : 0, false, 90'000 - tick * i, tick, i != 0);
			assert(group.covered);
			auto limited = group;
			limited.commit(3, 3, 0, 0, false, 37'332, tick, true);
			assert(!limited.covered);
			auto blocked = group;
			blocked.commit(3, 3, 0, 0, true, 90'000, tick, true);
			assert(!blocked.covered);
		}
		group.commit(3, 3, 0, 0, false, 90'000, tick, true);
		assert(!group.covered && group.credit == 8 * tick);
		assert(!group.commit(3, 0, 1, 3, false, 65'000, tick, true));
		assert(take_mixer_detail()[covered_multi] == 8);
		audio_detail.limited(false);
		audio_detail.limited(true);
		const auto detail = audio_detail.read(false);
		assert(detail[0] == 0x10002u && detail[1] == 7);
		assert(detail == audio_detail.read(true));
		const std::array<std::uint32_t, 2> zero{};
		assert(audio_detail.read(false) == zero);
	}
	{
		using namespace uwp_recovery;
		// Model two mixer interruptions separated by steady, fully
		// supplied event-driven playback. The first coincides with a
		// full MIX queue. Sweep the 10 ms device callback phase.
		for (us phase = 100; phase <= 10'000; phase += 100)
		for (bool restore : {false, true})
		{
			media_clock clock;
			us last = 1'000'000, now = last, callback = last + phase;
			us samples = 100 * 48, missing = 0;
			const auto depth = [&]{ return samples * 1000 / 48; };
			for (unsigned i = 0; i < 500; ++i)
			{
				const bool full = i >= 80 && i < 88;
				assert(clock.select(now, 2, 0, 0));
				const bool paced = pace_consumer(false, full, false, true, depth());
				const us interval = clock.period(last, 256, 48000, depth(), 180'000, !full, true, paced);
				if (full) assert(interval >= 5333);
				if (i == 420) assert(depth() == (restore ? 100'000u : 70'000u));
				now = last + interval + (i == 79 ? 30'000 : i == 420 ? 80'000 : 0);
				while (callback <= now)
				{
					if (samples < 480) missing += 480 - samples;
					samples -= std::min(samples, us{480});
					callback += 10'000;
				}
				clock.finish(0, true);
				if (restore) clock.due -= clock.refill.commit(!full && now <= clock.due + 444, depth(), 100'000, 5333);
				samples += 256;
				last = now;
			}
			assert(restore ? !missing : missing != 0);
		}
		assert(uwp_protected_park::audio_detail.read(true)[1] == 0xffff0000u);
	}
	{
		using namespace uwp_recovery;
		// Sweep the 10 ms callback phase with a whole-ring MIX outage.
		// Every guest index still advances. Once complete pairs resume,
		// catch up by no more than the exact number of borrowed frames.
		constexpr us tick = 5333;
		for (us phase = 100; phase <= 10'000; phase += 100)
		for (us initial : {57u, 80u})
		{
			media_clock clock;
			event_gap gap;
			us now = 1'000'000, callback = now + phase, samples = initial * 48;
			us covered = 0, restored = 0;
			const auto depth = [&]{ return samples * 1000 / 48; };
			for (unsigned i = 0; i < 240; ++i)
			{
				const bool hole = i >= 32 && i < 40;
				assert(clock.select(now, 2, 0, 0));
				const bool paced = pace_consumer(false, hole, hole, !hole, depth());
				const auto interval = clock.period(now, 256, 48000, depth(), 180'000, !hole, !hole, paced);
				assert(!hole || interval >= tick);
				now += interval;
				while (callback <= now)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
				gap.commit(3, hole ? 3 : 0, hole ? 0 : 1, hole ? 0 : 3,
					hole, false, depth(), tick, 0);
				if (gap.covered)
				{
					assert(hole && depth() >= 40'000 + 2 * tick);
					clock.refill.defer(tick);
					++covered;
				}
				const auto refund = clock.refill.commit(!hole && now <= clock.due + 444, depth(), 100'000, tick);
				assert(refund <= tick / 24);
				clock.due -= refund;
				restored += refund;
				if (!gap.covered) samples += 256;
				assert(depth() >= 35'000);
			}
			assert(covered <= 4 && restored == covered * tick);
			assert(initial != 80 || covered == 4);
		}
		uwp_protected_park::audio_detail.read(true);
		uwp_protected_park::audio_detail.recovery14(true);
	}
	{
		using namespace uwp_recovery;
		constexpr us tick = 5333;
		polling_gap g;
		// A second open port alone is not evidence of previous audio.
		for (unsigned i = 0; i < 100; ++i) g.commit(3, 0, 0, 3, false, 87'000, tick);
		g.commit(3, 3, 0, 0, false, 87'000, tick);
		assert(!g.covered);
		for (unsigned i = 0; i < 8; ++i) g.commit(3, 0, 1, 3, false, 87'000, tick);
		assert(g.deadline(10'000, 87'000, tick, 3, 3, 0) == 17'336);
		assert(!g.deadline(10'000, 87'000, tick, 3, 2, 0));
		assert(!g.deadline(10'000, 64'999, tick, 3, 3, 0));
		for (unsigned reason = 0; reason < 7; ++reason)
		{
			auto guarded = g;
			guarded.commit(reason == 0 ? 1 : 3, reason == 1 ? 2 : reason == 2 ? 0 : 3,
				reason == 6, reason == 3 ? 1 : 0, reason == 4, reason == 5 ? 37'332 : 87'000, tick);
			assert(!guarded.covered && !guarded.credit);
		}
		// The read index still advances 8 times. At the observed LBP1
		// depth no silent PCM is appended and the callback floor holds.
		for (unsigned i = 0; i < 8; ++i)
		{
			g.commit(3, 3, 0, 0, false, 80'000 - i * tick, tick);
			assert(g.covered);
		}
		assert(g.credit == tick * 8);
		auto longer = g;
		for (unsigned i = 0; i < 100; ++i)
		{
			longer.commit(3, 3, 0, 0, false, 87'000, tick);
			assert(!longer.covered);
		}
		assert(!g.commit(3, 0, 1, 1, false, 40'000, tick));
		assert(!g.commit(3, 0, 1, 3, true, 40'000, tick));
		assert(!g.commit(3, 0, 0, 3, false, 40'000, tick));
		us refunded = 0;
		for (unsigned i = 0; i < 100; ++i)
		{
			const auto amount = g.commit(3, 0, 1, 3, false, 40'000 + refunded, tick);
			assert(amount <= tick / 12 && !g.covered);
			refunded += amount;
		}
		assert(refunded == 8 * tick && !g.credit);
		assert(take_mixer_detail()[covered_multi] == 8);
	}
	{
		using namespace uwp_recovery;
		// Sweep the phase of the 480-frame device drain across successive
		// 8-slot holes. The game publishes both successors between holes.
		// Model only queued frames, with no additional scheduler delay.
		for (us phase = 100; phase <= 10'000; phase += 100)
		{
			media_clock clock;
			polling_gap group;
			uwp_continuity::writer_guard guard;
			uwp_continuity::counters stats;
			us now = 1'000'000, last = now, callback = now + phase;
			us samples = 90 * 48;
			const auto depth = [&]{ return samples * 1000 / 48; };
			const auto advance = [&](us delay)
			{
				now += delay;
				while (callback <= now)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
				assert(depth() >= 32'000);
			};
			for (unsigned i = 0; i < 1500; ++i)
			{
				const bool empty = i % 200 >= 100 && i % 200 < 108;
				const unsigned holes = empty ? 3 : 0, ready = empty ? 0 : 3, sound = empty ? 0 : 1;
				assert(clock.select(now, 2, 0, 0));
				advance(clock.period(last, 256, 48'000, depth(), 180'000, !empty, !empty));
				while (guard.check(now, depth(), 3, holes, ready, false, true, stats, true,
					group.deadline(now, depth(), 5333, 3, holes, ready))) advance(500);
				clock.due -= group.commit(3, holes, sound, ready, false, depth(), 5333);
				guard.finish(now, 3, holes, sound, stats, ready);
				clock.finish(holes, !empty);
				last = now;
				assert(group.covered == empty);
				if (!group.covered) samples += 256;
			}
			assert(!group.credit && depth() <= 100'000);
			assert(take_mixer_detail()[covered_multi] == 7 * 8);
		}
	}
	{
		using namespace uwp_recovery;
		assert(polling_period(4445, 5333, 65'000, false) == 5333);
		assert(polling_period(4445, 5333, 12'000, false) == 4445);
		assert(polling_period(2666, 5333, 85'000, true) == 2666);
		assert(polling_period(6000, 5333, 95'000, false) == 6000);
		mixer_wake wake;
		mixer_wake low;
		low.observe(10'000, 12'000, true);
		assert(low.park_until == 260'000 && low.recent_hazard(10'000) == 12'000);
		assert(!low.recent_hazard(510'000) && !low.recent_hazard(9'999));
		mixer_wake minor;
		minor.observe(10'000, 9999, true);
		assert(!minor.park_until && !minor.recent_hazard(10'000));
		assert(!wake.urgent(0, 90'000) && wake.urgent(0, 11'140));
		wake.observe(1'000, 2'100);
		assert(wake.urgent(250'999, 90'000) && !wake.urgent(251'000, 90'000));
		us now = 0, parks = 0, monitors = 0;
		const auto clock = [&]{ return now; };
		const auto park = [&](us n){ now += n + 14'000; ++parks; };
		const auto monitor = [&](us n){ now += n; ++monitors; };
		assert(wake.wait(5'333, 250, true, true, clock, park, monitor) == 0);
		assert(now == 5'083 && !parks && monitors == 11);
		now = 0;
		assert(wake.wait(5'333, 250, false, true, clock, park, monitor) == 13'750);
		assert(parks == 1 && monitors == 11);
		now = parks = monitors = 0;
		wake.wait(5'333, 250, true, true, clock, park, [&](us){ ++monitors; });
		assert(parks == 1 && monitors == 1);
		assert(!pace_consumer(true, true, true, false, 80'000));
		assert(!pace_consumer(false, true, true, false, 20'000));
		assert(!pace_consumer(false, false, true, true, 80'000));
		assert(pace_consumer(false, true, false, true, 80'000));
		assert(pace_consumer(false, false, true, false, 80'000));
		media_clock m;
		m.period(100'000, 256, 48000, 90'000, 180'000, true, true);
		assert(m.period(130'000, 256, 48000, 90'000, 180'000, true, true, true) == 5'333);
		assert(m.period(135'333, 256, 48000, 90'000, 180'000, true, true) == 5'334);
	}
	{
		uwp_recovery::media_clock clock;
		assert(!clock.select(1, 1, 0, 0));
		assert(clock.select(2, 1, 1, 0));
		assert(clock.select(500'001, 1, 1, 0));
		assert(!clock.select(500'002, 1, 1, 0));
		assert(clock.select(500'003, 1, 1, 1));
		assert(!clock.select(500'004, 0, 1, 1));
		assert(clock.select(1'500'000, 2, 1, 1));
		uwp_recovery::us last = 1'500'000;
		for (unsigned i = 0; i < 5625; ++i)
		{
			const auto tick = clock.period(last, 256, 48000, 50'000, 180'000, true, true);
			assert(tick == (i % 3 == 2 ? 5334 : 5333));
			assert(clock.period(last, 256, 48000, 10'000, 180'000, false, false) == tick);
			last += tick;
		}
		assert(last == 31'500'000);
		assert(clock.period(last + 80'000, 256, 48000, 60'000, 180'000, false, true) == 5333);
		assert(clock.period(last + 80'000, 256, 48000, 60'000, 180'000, true, true) == 2666);
		assert(clock.period(last + 80'000, 256, 48000, 195'000, 180'000, true, true) > 5333);
		assert(clock.period(last + 500'000, 256, 48000, 10'000, 180'000, true, true) == 5333);
		assert(!clock.select(last + 500'000, 1, 1, 1));
		assert(!clock.due && !clock.fraction);
		for (unsigned i = 0; i < 9; ++i) clock.finish(2, true);
		assert(clock.dormant(2, 1, 1) && !clock.dormant(2, 1, 2) && !clock.dormant(1, 2, 2));
		assert(!clock.dormant(2, 1, 1, 2)); // still a protected late writer
		assert(clock.dormant(2, 1, 1, 1));  // protection on supplied port only
		for (unsigned i = 0; i < 8; ++i) clock.finish(2, true);
		assert(clock.dormant(2, 1, 0) && !clock.dormant(2, 0, 0) && !clock.dormant(1, 2, 0));
		clock.finish(0, true);
		assert(!clock.dormant(2, 1, 1));
	}
	using namespace uwp_recovery;
	static_assert(parse("") == mode::all && parse("bad") == mode::all && parse("LittleBigPlanet") == mode::all);
	static_assert(parse("Off") == mode::off && parse(label(mode::all)) == mode::all && parse(label(mode::lbp)) == mode::lbp);
	assert(enabled(mode::all, "BCUS98119", "inFamous", true, false, 100'000));
	assert(!enabled(mode::all, "BCUS98119", "inFamous", true, true, 100'000));
	assert(!enabled(mode::off, "BCUS98119", "inFamous", true, false, 100'000));
	for (const char* title : {"LittleBigPlanet™", "LittleBigPlanet 2", "LittleBigPlanet™3", "LittleBigPlanet Game of the Year Edition"})
		assert(enabled(mode::lbp, "BCUS98148", title, true, false, 100'000));
	assert(!enabled(mode::lbp, "BCUS98148", "LittleBigPlanet Karting", true, false, 100'000));
	assert(!enabled(mode::off, "BCUS98148", "LittleBigPlanet", true, false, 100'000));
	assert(!enabled(mode::all, "BCUS98148", "Other", false, false, 100'000));
	assert(!enabled(mode::all, "BCUS98148", "Other", true, true, 100'000));
	assert(!enabled(mode::all, "BCUS98148", "Other", true, false, 50'000));
	assert(enabled(mode::all, "BCUS98148", "Other", true, false, 75'000));
	assert(!enabled(mode::all, "", "XMB", true, false, 100'000));
	for (auto option : {mode::off, mode::lbp, mode::all})
	for (bool manual : {false, true})
	for (bool buffered : {false, true})
	for (us base : {34'000, 75'000, 100'000, 250'000})
	{
		const bool use = enabled(option, "BCUS98148", "LittleBigPlanet", buffered, manual, base);
		assert(use == (option != mode::off && buffered && base >= 75'000));
		assert(fixed_rate(use, "BCUS98148", "LittleBigPlanet"));
		assert(fixed_rate(use, "BCUS98245", "LittleBigPlanet 2"));
		assert(fixed_rate(use, "BCUS98362", "LittleBigPlanet 3"));
		assert(fixed_rate(use, "BCUS98148", "Other") == use);
	}
	static_assert(after_mix(1, 2) == 1 && after_mix(2, 2) == 1 && after_mix(1, 1) == 0 && after_mix(0, 0) == 0);
	stream_grace grace;
	assert(!grace.defer(2, 6'000, 5'333, 100'000));
	grace.finish(3);
	// A speech channel can be late even with the same number of quiet
	// ports as before. Never wait for the third, consistently unused port.
	assert(!grace.defer(4, 6'000, 5'333, 100'000));
	assert(!grace.defer(2, 5'333, 5'333, 49'999));
	assert(grace.defer(6, 5'333, 5'333, 50'000));
	assert(grace.defer(6, 6'000, 5'333, 80'000));
	auto arrived = grace.finish(3);
	assert(arrived.attempted && arrived.recovered);
	assert(grace.defer(3, 6'332, 5'333, 80'000));
	assert(!grace.defer(3, 6'333, 5'333, 80'000));
	auto missed = grace.finish(0);
	assert(missed.attempted && !missed.recovered);
	assert(!grace.defer(3, 6'000, 5'333, 80'000));
	assert(!grace.finish(3).attempted);
	for (unsigned i = 1; i < 32; ++i)
	{
		assert(!grace.defer(3, 5'333, 5'333, 80'000));
		grace.finish(3);
	}
	assert(grace.defer(3, 5'333, 5'333, 80'000));
	for (unsigned i = 0; i < 8; ++i)
	{
		grace.finish(0);
		assert(grace.bridge(80'000, 5'333));
	}
	grace.finish(1);
	assert(!grace.bridge(37'330, 5'333));
	assert(!grace.bridge(100'000, 5'333));
	grace.finish(1);
	assert(grace.bridge(37'331, 5'333));
	grace.finish(1);
	for (unsigned i = 0; i < 21; ++i)
	{
		grace.finish(0);
		assert(grace.bridge(150'000 - 5333 * i, 5333) == (i < 21));
	}
	assert(grace.cooldown > 32);
	for (us held : {75'000, 100'000, 150'000, 180'000, 250'000})
	{
		stream_grace silence;
		const us blocks = (std::min<us>(held, 180'000) - 31'998) / 5333;
		for (unsigned i = 0; i <= blocks; ++i)
			assert(silence.bridge(held - 5333 * i, 5333) == (i < blocks));
		assert(!silence.bridge(250'000, 5333));
		silence.finish(1);
		assert(silence.bridge(held, 5333));
	}
	grace.finish(3);
	assert(!grace.defer(4, 5333, 5333, 120'000, true));
	assert(!grace.defer(1, 5333, 5333, 70'332, true));
	// A long renderer wait cannot re-arm after a missed audio slot.
	assert(!grace.defer(1, 7998, 5333, 120'000, true));
	grace = {};
	grace.finish(3);
	assert(grace.defer(1, 7998, 5333, 120'000, true));
	assert(!grace.defer(1, 7999, 5333, 120'000, true));
	const auto voice = grace.finish(3);
	assert(voice.rescued && voice.extended && voice.returned && voice.extension == 2665);
	assert(!grace.defer(3, 8000, 5333, 120'000, true, true));
	for (unsigned i = 0; i < 16; ++i) grace.finish(3);
	assert(grace.defer(3, 9331, 5333, 120'000, true, true));
	assert(!grace.defer(3, 9332, 5333, 120'000, true, true));
	assert(!grace.finish(0).rescued);
	// The same stream earns additional time only after a real return.
	// Neither an unrelated port nor a completely empty mix may use it.
	stream_grace speech;
	speech.finish(3);
	for (unsigned hits = 0; hits < 5; ++hits)
	{
		const unsigned end = 5333 + (hits == 0 ? 2666 : hits == 1 ? 13'332 : 21'332);
		assert(!speech.defer(2, 7999, 5333, 130'000, true));
		assert(!speech.defer(1, 7999, 5333, 70'332, true));
		assert(!speech.defer(3, 9332, 5333, 130'000, true, true));
		assert(speech.defer(1, end - 1, 5333, 130'000, true));
		assert(!speech.defer(1, end, 5333, 130'000, true));
		assert(speech.finish(3).rescued);
		for (unsigned i = 0; i < 16; ++i) speech.finish(3);
	}
	auto expired = speech;
	auto low = speech;
	assert(low.defer(1, 5333, 5333, 80'000, true) && !low.guarded);
	assert(!low.defer(1, 6333, 5333, 79'000, true));
	low = speech;
	assert(low.defer(1, 5333, 5333, 90'000, true));
	assert(low.defer(1, 8333, 5333, 87'000, false));
	assert(!low.defer(1, 9333, 5333, 86'000, true));
	for (unsigned i = 0; i < 368; ++i) expired.finish(3);
	assert(!expired.successes && !expired.defer(1, 7999, 5333, 130'000, true));
	assert(speech.defer(1, 12'000, 5333, 130'000, true));
	assert(!speech.finish(2).rescued && !speech.successes && speech.cooldown);
	// One slot missing on an established port still advances on time.
	// If a MIX event was sufficient, never delay the following slot.
	stream_grace pair;
	pair.finish(3);
	pair.finish(3);
	assert(pair.defer(2, 5333, 5333, 150'000, false));
	assert(!pair.defer(2, 6333, 5333, 149'000, false));
	assert(!pair.finish(1).recovered && pair.partial.follow == 2);
	auto ready = pair;
	assert(!ready.finish(3).attempted && !ready.partial.follow && !ready.partial.learned);
	auto delayed = pair;
	auto two = pair;
	assert(two.defer(2, 5333, 5333, 150'000));
	two.finish(1);
	two.finish(3);
	assert(!two.partial.follow && two.partial.rest == 96 && !two.partial.misses && !two.partial.learned);
	auto interrupted = pair;
	interrupted.partial.observe(120'000, 90'000, 150'000);
	assert(interrupted.defer(2, 5333, 5333, 130'000));
	interrupted.partial.observe(5'120'000, 18'333, 150'000);
	assert(!interrupted.defer(2, 18'333, 5333, 117'000));
	interrupted.finish(1);
	interrupted.partial.observe(5'125'333, 5333, 150'000);
	assert(interrupted.defer(2, 20'333, 5333, 130'000));
	assert(!delayed.defer(4, 5333, 5333, 150'000));
	assert(delayed.defer(2, 5333, 5333, 150'000));
	assert(delayed.defer(2, 25'332, 5333, 130'000));
	assert(!delayed.defer(2, 25'333, 5333, 130'000));
	assert(delayed.finish(3).returned && delayed.partial.learned == 2);
	for (unsigned i = 0; i < 48; ++i) delayed.finish(3);
	auto expired_port = delayed;
	for (unsigned i = 48; i < 384; ++i) expired_port.finish(3);
	assert(!expired_port.partial.learned);
	assert(!delayed.defer(1, 12'333, 5333, 130'000));
	assert(delayed.defer(2, 12'333, 5333, 130'000));
	delayed.finish(1);
	assert(delayed.partial.slots == 2);
	for (unsigned i = 0; i < 3; ++i)
	{
		auto blocked = pair;
		assert(!blocked.defer(2, 5333, 5333, i == 0 ? 84'999 : 100'000, false, false,
			i == 1 ? 2 : 0, i == 2));
		blocked.finish(1);
		assert(!blocked.partial.follow);
	}
	for (unsigned i = 0; i < 3; ++i)
	{
		assert(pair.defer(2, 5333, 5333, 150'000));
		assert(!pair.defer(2, 25'333, 5333, 130'000));
		assert(!pair.finish(1).recovered);
	}
	assert(!pair.partial.follow && pair.partial.rest == 96);
	assert(!pair.defer(2, 5333, 5333, 150'000));
	pair.finish(3);
	pair.finish(3);
	pair.defer(2, 5333, 5333, 150'000);
	pair.finish(1);
	assert(!pair.partial.follow);
	for (bool pressure : {false, true})
	{
		stream_grace g;
		g.finish(3);
		assert(!g.defer(1, 5333, 5333, 150'000, true, false, pressure ? 0 : 1, pressure));
		assert(g.finish(2).advanced);
	}
	// No second sleep after an OS overshoot. An already late mixer
	// does not burn CPU trying to catch up to a past deadline.
	for (bool hardware : {false, true})
	for (us jitter : {0u, 249u, 500u, 1000u, 105'000u})
	{
		us current = 0;
		unsigned parks = 0, monitors = 0;
		const auto slip = wait_until(5333, 250, hardware, [&]{ return current; },
			[&](us interval) { current += interval + jitter; ++parks; },
			[&](us interval) { assert(interval <= 650); current += interval; ++monitors; });
		assert(parks == 1 && monitors <= 1 && current >= 5083);
		assert(slip == (jitter > (hardware ? 900u : 250u) ? jitter - (hardware ? 900u : 250u) : 0u));
		if (!hardware || jitter >= 650) assert(!monitors);
	}
	assert(wait_until(5, 1, true, []{ return 30; }, [](us){assert(false);}, [](us){assert(false);}) == 25);
	unsigned spurious = 0;
	wait_until(600, 250, true, []{return 0;}, [](us){assert(false);}, [&](us){++spurious;});
	assert(spurious == 4);
	us clock = 0;
	wait_until(5333, 250, true, [&]{return clock;}, [&](us v){clock += v;},
		[&](us v){clock += v == 650 ? 300 : v;});
	assert(clock == 5083);

	// A stalled producer needs a new MIX notification. Do not hold
	// another slot while both ports repeatedly miss their deadlines.
	stream_grace stall;
	stall.finish(3);
	stall.finish(0);
	assert(stall.bridge(100'000, 5333));
	stall.finish(0);
	assert(stall.starved == 188);
	stall.finish(3);
	for (unsigned i = 0; i < 187; ++i)
	{
		assert(!stall.defer(1, 5333, 5333, 130'000, true));
		assert(stall.finish(3).advanced);
	}
	assert(stall.defer(1, 5333, 5333, 130'000, true));
	assert(stall.finish(3).recovered);

	stall.finish(0);
	assert(stall.bridge(100'000, 5333));
	stall.finish(0);
	assert(stall.bridge(95'000, 5333));
	stall.finish(0);
	assert(stall.starved == 376);
	for (unsigned i = 0; i < 376; ++i) stall.finish(3);
	assert(!stall.starved);

	partial_gap gap;
	float pcm[2048]{};
	auto blank = [&] { return gap.bridge(true, true, false, 0, 110'000, pcm, 2048); };
	for (unsigned length : {16u, 25u, 28u})
	{
		gap.advance(3, 0);
		gap.advance(3, 0);
		for (unsigned i = 0; i < length; ++i)
		{
			gap.advance(3, 3);
			assert(!blank());
		}
		for (unsigned i = 1; i <= 12; ++i)
		{
			gap.advance(3, 2);
			assert(blank() == (i <= 9 && length + i <= 27));
			assert(!gap.bridge(true, false, false, 0, 110'000, pcm, 2048));
		}
		gap.advance(3, 0);
		assert(!blank());
	}
	gap = {};
	gap.advance(3, 2);
	assert(!blank());
	gap.advance(3, 0);
	gap.advance(3, 0);
	assert(!blank());
	gap.advance(3, 2);
	assert(blank());
	assert(!gap.bridge(false, true, false, 0, 110'000, pcm, 2048));
	assert(!gap.bridge(true, false, false, 0, 110'000, pcm, 2048));
	assert(!gap.bridge(true, true, false, 0, 64'999, pcm, 2048));
	assert(!gap.bridge(true, true, true, 0, 110'000, pcm, 2048));
	assert(!gap.bridge(true, true, false, 2, 110'000, pcm, 2048));
	for (float& sample : pcm)
	{
		sample = .0000001f;
		assert(!blank());
		sample = -0.f;
	}
	for (unsigned i = 1; i < 9; ++i) { gap.advance(3, 2); assert(blank()); }
	gap.advance(3,2);
	assert(!blank());
	gap.advance(3,0);
	gap.advance(3,0);
	gap.advance(3,2);
	gap.advance(3,1);
	assert(!blank());
	block_clock refill;
	assert(refill.period(1000, 5333, 80'000, 150'000, false) == 5333);
	assert(refill.ready_period(5333, 80'000, 150'000) == 2666);
	assert(refill.ready_period(5333, 80'000, 150'000, false) == 4445);
	assert(refill.ready_period(5333, 145'000, 150'000) == 5333);
	refill.accept(4445);
	assert(refill.due == 5445 && !refill.debt && refill.recovery_step == 888);

	block_clock mixer;
	assert(mixer.period(1, 5333, 100'000, 100'000) == 5333);
	assert(mixer.period(1, 5333, 0, 100'000) == 5333); // polling tags
	assert(mixer.period(5434, 5333, 100'000, 100'000) == 5233);
	assert(mixer.period(300'000, 5333, 0, 100'000) == 4445);
	assert(mixer.debt == 95'994 - 622);
	const auto debt = mixer.debt;
	assert(mixer.ready_period(5333, 75'000, 100'000) == 3134);
	assert(mixer.ready_period(5333, 30'000, 100'000) == 2666);
	assert(mixer.ready_period(5333, 31'000, 100'000) == 2666);
	assert(mixer.debt == debt && mixer.due == 304'445);
	mixer.accept(2666);
	assert(mixer.debt == debt - 1779 && mixer.due == 302'666);
	mixer.accept(2666);
	assert(mixer.debt == debt - 1779);
	assert(mixer.period(304'445, 5333, 10'000, 100'000) == 4445);
	assert(mixer.period(308'890, 5333, 10'000, 100'000, false) == 5333);
	assert(!mixer.debt && !mixer.recovery_step);
	assert(mixer.ready_period(5333, 0, 100'000) == 2666);
	assert(mixer.period(314'223, 5333, 200'000, 100'000) == 6399);
	static_assert(reserve::idle_silence(105'332, 100'000, 5333));
	static_assert(!reserve::idle_silence(105'333, 100'000, 5333));
	static_assert(!reserve::idle_silence(180'000, 100'000, 5333));
	static_assert(reserve::idle_silence(40'000, 100'000, 5333));
	for (const auto base : {100'000u, 120'000u})
	{
		for (const bool first : {false, true})
		{
			reserve queue;
			queue.restart(base, 0, true);
			queue.observe(1, 0, 90'000, 180'000, first);
			assert(queue.target == 180'000);
			for (us t = 5'334; t < 35'000'000; t += 5333)
				queue.observe(t, 82'000, 90'000, 5333, first);
			assert(queue.target == ((first && base == 100'000) ? base : 180'000));
			queue.observe(35'000'000, 0, 170'000, 110'000, first);
			assert(queue.target == 180'000);
			for (us t = 35'005'333; t < 50'000'000; t += 5333)
				queue.observe(t, 60'000, 170'000, 5333, first);
			assert(queue.target == 180'000);
		}
	}
	reserve resumed;
	resumed.floor = 100'000;
	resumed.target = 140'000;
	resumed.restart(100'000, 10'000, false, 30'000);
	assert(resumed.crest == 30'000);
	resumed.observe(300'000, 30'000, 10'000, 5333);
	assert(resumed.target == 140'000);
	resumed.observe(305'333, 0, 60'000, 5333);
	assert(resumed.target > 140'000);
	reserve r;
	r.restart(100'000, 91'000, true);
	r.observe(1, 90'000, 91'000, 0);
	assert(r.target == 100'000);
	r.observe(5001, 0, 99'000, 0);
	assert(r.target == 158'000);
	r.observe(5050, 0, 99'000, 0);
	assert(r.target == 158'000);
	r.restart(100'000, 110'000, false);
	assert(r.target == 158'000);
	r.restart(100'000, 110'000, true);
	assert(r.target == 100'000);
	for (unsigned i = 0; i < 80; ++i)
		r.observe(1 + 5333 * i, i % 2 ? 77'000 : 100'000, 110'000, 0);
	assert(r.target == 100'000);
	// A 65 ms draw and a second 20 ms drain before refilling.
	r.observe(500'000, 35'000, 110'000, 65'000);
	assert(r.target == 115'000);
	r.observe(520'000, 15'000, 110'000, 20'000);
	assert(r.target == 135'000);
	r.observe(525'000, 15'000, 110'000, 25'000);
	assert(r.target == 135'000);
	r.observe(700'000, 135'000, 110'000, 5'333);
	r.observe(5'524'999, 130'000, 110'000, 5'333);
	assert(r.target == 135'000);
	r.observe(5'525'000, 130'000, 110'000, 5'333);
	assert(r.target == 134'000);
	r.observe(5'530'000, 130'000, 110'000, 5'333);
	assert(r.target == 134'000);
	for (unsigned i = 1; i <= 60; ++i)
		r.observe(5'525'000 + 250'000 * i, r.target, 110'000, 5'333);
	assert(r.target == 100'000);
	r.observe(21'000'000, 70'000, 110'000, 108'300);
	assert(r.target == 159'000);
	r.observe(21'500'000, 0, 180'000, 450'000);
	assert(r.target == 180'000);
	r.restart(100'000, 180'000, false);
	assert(r.target == 180'000);
	r.restart(75'000, 180'000, false);
	assert(r.target == 75'000);
	r.restart(200'000, 0, true);
	r.observe(1, 0, 20'000, 0);
	assert(r.target == 200'000);

	r.restart(100'000, 0, true);
	r.observe(90'000, 80'000, 0, 80'000);
	for (unsigned i = 0; i < 10; ++i) r.track(100'000 + 5333*i, 5333, true);
	r.observe(160'000, 60'000, 0, 5333);
	assert(r.target == 180'000);
	r.restart(100'000, 0, true);
	assert(!r.run && !r.wake && !r.gap && r.target == 100'000);
}
