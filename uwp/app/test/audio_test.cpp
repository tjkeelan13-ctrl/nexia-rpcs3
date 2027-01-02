#include "uwp_audio.h"
#include "uwp_polling_audio.h"
#include "uwp_recovery.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <type_traits>

namespace
{
	// A deterministic model of a 48 kHz guest mixing 256-frame blocks.
	// Drain 480 samples every 10 ms. A stopped producer resumes without
	// replaying old blocks. This tests the reserve, not game performance.
	unsigned missing(unsigned target_ms, unsigned stop_us)
	{
		unsigned available = 48 * target_ms;
		unsigned missing_samples = 0;
		unsigned produced = 0;
		for (unsigned t = 10'000; t <= 300'000; t += 10'000)
		{
			const unsigned produced_now = t <= stop_us ? 0 :
				static_cast<unsigned>((t - stop_us) * 48ull / (1000 * 256)) * 256;
			available += produced_now - produced;
			produced = produced_now;
			const unsigned taken = std::min(available, 480u);
			available -= taken;
			missing_samples += 480 - taken;
		}
		return missing_samples;
	}

	template<class T>
	void test_edges(unsigned channels)
	{
		uwp_audio::edges ramp;
		std::array<T, 8 * 480> data{};
		std::array<T, 8> last{};
		const T sample = std::is_same_v<T, float> ? T(0.5) : T(12000);
		auto render = [&](unsigned valid)
		{
			data.fill(sample);
			ramp.finish<T>(reinterpret_cast<std::uint8_t*>(data.data()), reinterpret_cast<std::uint8_t*>(last.data()),
				channels, 48000, 480, valid);
		};
		render(480);
		for (auto v : data) assert(v == sample);
		render(160);
		assert(data[159 * channels] == sample && data[160 * channels] < sample);
		for (unsigned i = 207 * channels; i < 480 * channels; ++i) assert(data[i] == 0);
		render(0);
		for (unsigned i = 0; i < 480 * channels; ++i) assert(data[i] == 0);
		render(480);
		assert(data[0] > 0 && data[0] < sample && data[47 * channels] == sample);
		render(479);
		assert(data[479 * channels] == 0);
		render(1);
		assert(data[479 * channels] == 0);
	}
}

int main()
{
	{
		// .32 can spend all earned lead on the last two audible slots.
		// An independent late writer gets one chance on its current
		// index. Test the same guard and commit paths as the mixer.
		using namespace uwp_polling_audio;
		constexpr us tick = 5333, due = 500'000;
		auto& detail = uwp_protected_park::audio_detail;
		detail.recovery33(true);
		uwp_continuity::counters stats;
		uwp_continuity::writer_guard w;
		stream s;
		for (unsigned i = 8; i; --i)
		{
			const us now = due - i * tick;
			s.commit(1, false, true, i > 1, false, false, false, 0,
				{now, tick, false, false, false, true, false, i <= 2});
			w.finish(now, 1, 0, 1, stats);
		}
		assert(!s.credit && !s.lease && !s.recent_refills && s.next == due);
		assert(!s.deadline(1, due, tick, 45'000, 0) && !s.funded_deadline(1, due, tick, 45'000, 0));
		assert(!s.supply_deadline(1, due, tick, 35'999, 0));
		assert(!s.supply_deadline(1, due, tick, 65'000, 0));
		assert(!s.supply_deadline(1, due, tick, 45'000, 1));
		assert(!s.supply_deadline(2, due, tick, 45'000, 0));
		assert(!s.supply_deadline(1, due - 1001, tick, 45'000, 0));
		assert(!s.supply_deadline(1, due + tick, tick, 55'000, 0));
		assert(s.supply_deadline(1, due, tick, 36'000, 0) == due + 667);
		assert(s.supply_deadline(1, due, tick, 45'000, 0) == due + tick / 2);
		assert(s.supply_deadline(1, due + 500, tick, 55'000, 0) == due + tick);
		const auto guard = [&](uwp_continuity::writer_guard& writer, us t, us depth,
			word ahead = 0, bool pressure = false, bool signal = false)
		{
			return writer.check_single(t, depth, 1, 1, ahead, pressure, signal, stats, false, 0, tick,
				0, s.supply_deadline(1, t, tick, depth, 0));
		};
		assert(!guard(w, due, 45'000, 1));
		assert(!guard(w, due, 45'000, 0, true));
		assert(!guard(w, due, 45'000, 0, false, true));
		auto baseline = w;
		assert(guard(w, due, 55'000) && w.until == due + tick);
		assert(guard(w, due + 500, 45'000) && w.until == due + tick / 2);
		assert(guard(w, due + 1000, 55'000) && w.until == due + tick / 2);
		assert(!guard(w, due + 1500, 35'000));
		w.finish(due + 1500, 1, 1, 0, stats);
		assert(!w.supply_check && w.lanes[0].retry > due);
		for (unsigned i = 1; i <= 4; ++i) w.finish(due + i * tick, 1, 0, 1, stats);
		assert(!w.check_single(due + 5 * tick, 42'000, 1, 1, 0, false, false, stats,
			false, 0, tick, 0, due + 6 * tick));
		assert(guard(baseline, due, 45'000));
		baseline.finish(due + 500, 1, 0, 1, stats);
		assert(detail.recovery33(false)[0] == 0x10002u);
		assert(detail.recovery33(true)[0] == 0x10002u && !detail.recovery33(false)[0]);
		s.commit(1, false, false, false, false, false, false, 0, {due, tick, false, false, false, true});
		assert(!s.supply_watch && !s.supply_deadline(1, due + tick, tick, 45'000, 0));
	}
	{
		using namespace uwp_polling_audio;
		constexpr us tick = 5333;
		// A newly returning batch can have a late write at the back
		// of the ring. Count no slot beyond the first missing one.
		for (unsigned slots : {4u, 8u, 16u, 32u})
		for (unsigned mask = 1; mask < 16; mask += 2)
		for (bool wrap : {false, true})
		{
			uwp_audio::polling_lookahead scan{true};
			unsigned checked = 1;
			scan.scan(slots, wrap, [&](unsigned offset)
			{
				assert(offset == ++checked && offset < slots && offset <= 4);
				return mask & (1u << (offset - 1));
			});
			unsigned ready = 1;
			while (ready + 1 < slots && (mask & (1u << ready))) ++ready;
			assert(scan.successors == ready && scan.last_pair == (!wrap && ready == 1));
		}
		for (unsigned n = 0; n <= 4; ++n)
		{
			assert(supplied_period(2700, tick, 39'999, 0, n) == 2700);
			assert(supplied_period(2700, tick, 40'000, 8668, n) == 2700);
			assert(supplied_period(tick + 3, tick, 60'000, 0, n) == tick + 3);
			const auto duration = supplied_period(2700, tick, 40'000, 8667, n);
			assert(duration == (n < 2 ? tick : n == 2 ? tick - tick / 12 : n == 3 ? tick - tick / 6 : 2700));
		}
		// A lone polling writer returns three ready blocks. Sweep the
		// device callback phase and ask whether the next batch arrived
		// before slot four was due, independently of late writer holds.
		unsigned before = 0, after = 0;
		for (bool revised : {false, true})
		for (us phase = 100; phase <= 10'000; phase += 100)
		{
			stream s;
			uwp_recovery::block_clock c;
			us now = 1'000'000, callback = now + phase, samples = 45 * 48;
			s.commit(1, false, true, true, false, false, true, 0, {now, tick, false, false, false, true});
			for (unsigned left = 3; left; --left)
			{
				const auto depth = samples * 1000 / 48;
				const bool ahead = left > 1, pair = left == 2;
				c.period(now, tick, depth, 180'000);
				auto step = c.ready_period(tick, depth, 180'000, ahead);
				step = uwp_recovery::polling_period(step, tick, depth, ahead);
				step = s.period(1, step, tick, depth, false, ahead, 0);
				step = s.burst_period(1, step, tick, depth, false, ahead, 0);
				step = s.tail_period(1, step, tick, depth, false, ahead, pair, 0);
				step = s.lead_period(1, step, tick, depth, false, ahead, 0);
				step = s.batch_period(1, step, tick, depth, false, ahead, pair, 0);
				if (revised)
				{
					const auto next = supplied_period(step, tick, depth, 0, left - 1);
					if (next > step) c.paced(next);
					step = next;
				}
				c.accept(step);
				now += step;
				assert(c.due <= now);
				s.commit(1, false, true, ahead, false, false, step < tick, 0, {now, tick, false, false, false, true});
				while (callback <= now)
				{
					assert(samples >= 480);
					samples -= 480;
					callback += 10'000;
				}
				samples += 256;
			}
			const auto due = now - 1'000'000 + tick;
			for (unsigned arrival = 14'500; arrival <= 21'500; arrival += 100)
				(revised ? after : before) += arrival <= due;
		}
		assert(before == 3300 && after == 6384);
	}
	{
		using namespace uwp_protected_park;
		recovery_observations stats;
		source_transitions log;
		const auto commit = [&](word active, word missing, word sound, bool changed = false, word starts = 0)
		{
			log.commit(active, starts, missing, sound, changed, true, true, false, 39'000, stats);
		};
		commit(3, 0, 3, true);
		commit(3, 0, 3);
		commit(3, 1, 2);
		commit(3, 1, 2);
		commit(3, 0, 3);
		for (unsigned i = 0; i < 5; ++i) commit(3, 0, 1);
		for (unsigned i = 0; i < 5; ++i) commit(3, 0, 0);
		commit(3, 0, 3);
		commit(1, 0, 1);
		commit(1, 1, 0, false, 1);
		const std::array<word, 3> expected{0x10001u, 0x01010101u, 0x01000101u};
		assert(stats.recovery32(false) == expected);
		assert(stats.recovery32(true) == expected);
		assert((stats.recovery32(false) == std::array<word, 3>{}));
		stats.paced32 = stats.gaps32 = stats.tracks32[3] = stats.causes32[2] = UINT32_MAX;
		assert((stats.recovery32(true) == std::array<word, 3>{UINT32_MAX, 0xff000000u, 0x00ff0000u}));
	}
	{
		using namespace uwp_polling_audio;
		constexpr us tick = 5333;
		const auto cycle = [&](unsigned holes, bool infamous, unsigned refill)
		{
			stream s;
			us now = 100'000;
			const auto supply = [&](bool missing, bool sound)
			{
				now += tick;
				s.commit(1, missing, sound, false, false, false, false, 43'000,
					{now, tick, false, false, false, infamous});
			};
			supply(false, true);
			assert(!s.refill_wait(1, 43'000, false));
			for (unsigned i = 0; i < holes; ++i)
			{
				supply(true, false);
				assert(s.refill_wait(1, 43'000, false) == (infamous && i < 8));
			}
			for (unsigned i = 0; i < refill; ++i) supply(false, true);
			return s;
		};
		// No early commits and no elapsed-time credit. A single inFamous
		// writer comes back to the same index after missing a revolution.
		auto s = cycle(8, true, 4);
		const us due = s.next;
		assert(!s.credit && !s.recent_refills && s.ring_return);
		assert(!s.deadline(1, due, tick, 55'000, 10'000));
		assert(!s.funded_deadline(1, due, tick, 55'000, 10'000));
		const us until = s.ring_deadline(1, due, tick, 55'000, 10'000);
		assert(until == due + tick / 2);
		assert(s.ring_deadline(1, due + 500, tick, 55'000, 10'000) == until);
		assert(!s.ring_deadline(1, until, tick, 55'000, 10'000));
		assert(!s.ring_deadline(1, due, tick, 55'000, 24'000));
		assert(!s.ring_deadline(1, due, tick, 39'999, 0));
		assert(!s.ring_deadline(1, due, tick, 65'000, 0));
		assert(!s.ring_deadline(2, due, tick, 55'000, 0));
		assert(s.ring_deadline(1, due, tick, 40'000, 0) == due + tick / 2);
		assert(s.ring_deadline(1, due, tick, 47'000, 0) == due + 1667);
		assert(s.ring_deadline(1, due, tick, 55'000, 0) == due + tick);
		assert(!s.refill_wait(1, 43'000, true) && !s.refill_wait(2, 43'000, false));
		assert(!s.refill_wait(1, 65'000, false) && s.refill_wait(1, 43'000, false));
		assert(!cycle(8, true, 8).refill_wait(1, 43'000, false));
		for (const auto& no : {cycle(7, true, 4), cycle(9, true, 4), cycle(8, false, 4), cycle(8, true, 3)})
			assert(!no.ring_deadline(1, no.next, tick, 55'000, 0));
		// When a writer supplies just two slots after an eight-slot
		// gap, the first early slot has no time credit yet. A third
		// arriving 10 ms later would miss the old next check.
		const auto resumed = [&](unsigned holes, bool infamous, bool early)
		{
			auto state = cycle(holes, infamous, 0);
			state.commit(1, false, true, true, false, false, early, 43'000,
				{200'000, tick, false, false, false, infamous});
			return state;
		};
		auto pair = resumed(8, true, true);
		assert(pair.run == 1 && pair.ring_return && !pair.credit);
		const us fast = tick - tick / 6;
		const auto step = [&](const stream& state, us queued = 43'000)
		{
			return state.batch_period(1, fast, tick, queued, false, false, false, 0);
		};
		assert(step(pair) == tick && fast + tick < 10'000 && step(pair) + tick >= 10'000);
		assert(pair.batch_period(1, tick / 2, tick, 43'000, false, true, true, 0) == tick / 2 + tick / 6);
		assert(pair.batch_period(1, tick / 2, tick, 43'000, false, true, false, 0) == tick / 2);
		assert(pair.batch_period(1, fast, tick, 43'000, false, false, false, 10'000) == fast);
		assert(pair.batch_period(1, fast, tick, 43'000, true, false, false, 0) == fast);
		assert(pair.batch_period(2, fast, tick, 43'000, false, false, false, 0) == fast);
		assert(step(pair, 39'999) == fast && step(pair, 47'000) == fast);
		for (const auto& no : {resumed(7, true, true), resumed(9, true, true),
			resumed(8, false, true), resumed(8, true, false)})
			assert(step(no) == fast);
		pair.commit(1, false, true, false, false, false, false, 43'000,
			{200'000 + tick, tick, false, false, false, true});
		assert(step(pair) == fast);
		uwp_continuity::counters stats;
		uwp_continuity::writer_guard w;
		for (unsigned i = 4; i; --i) w.finish(due - i * tick, 1, 0, 1, stats);
		const auto check = [&](us now, us depth, bool ahead, bool wrap, bool pending)
		{
			return w.check_single(now, depth, 1, 1, ahead, wrap, pending, stats,
				s.protect(1), 0, tick, s.ring_deadline(1, now, tick, depth, 10'000));
		};
		assert(!check(due, 55'000, true, false, false));
		assert(!check(due, 55'000, false, true, false));
		assert(!check(due, 55'000, false, false, true));
		assert(check(due, 55'000, false, false, false) && w.until == until);
		assert(check(due + 500, 45'000, false, false, false) && w.until == until);
		assert(!check(due + 1000, 35'000, false, false, false));
		w.finish(due + 1000, 1, 0, 1, stats);
		assert(uwp_protected_park::audio_detail.recovery20(true)[0] == 0x10001);
		s.commit(1, false, false, false, false, false, false, 55'000, {due, tick, false, false, false, true});
		assert(!s.refill_wait(1, 43'000, false) && !s.ring_deadline(1, due, tick, 55'000, 0));
	}
	{
		using namespace uwp_polling_audio;
		auto& detail = uwp_protected_park::audio_detail;
		assert(!detail.recovery27(true));
		constexpr us tick = 5333, fast = tick / 2, queued = 43'000;
		stream s;
		// One writer supplies a pair after two quick commits. Its next
		// batch will be ready 14 ms after the previous commit.
		const auto step = [&](const stream& state, us duration, us depth, bool ahead, bool pair)
		{
			return state.batch_period(1, duration, tick, depth, false, ahead, pair, 0);
		};
		s.commit(1, false, true, true, false, false, false, 0, {100'000, tick, false, false, false, true});
		assert(step(s, fast, queued, true, true) == fast);
		s.commit(1, false, true, true, false, false, true, 0, {100'000 + fast, tick, false, false, false, true});
		const us first = step(s, fast, queued, true, true);
		assert(first == tick - tick / 6 && first > fast && first < tick);
		assert(step(s, fast, 39'999, true, true) == fast);
		assert(step(s, fast, 65'000, true, true) == fast);
		assert(step(s, fast, queued, true, false) == fast);
		assert(step(s, tick + 50, queued, true, true) == tick + 50);
		assert(s.batch_period(2, fast, tick, queued, false, true, true, 0) == fast);
		assert(s.batch_period(1, fast, tick, queued, true, true, true, 0) == fast);
		assert(s.batch_period(1, fast, tick, queued, false, true, true, 10'000) == fast);
		auto stale = s;
		stale.recent_refills = 4;
		assert(step(stale, fast, queued, true, true) == fast);
		stale = s;
		stale.credit = 123;
		assert(step(stale, fast, queued, true, true) == fast + 123);
		assert(!detail.recovery27(false));
		us now = 100'000 + fast + first;
		s.commit(1, false, true, true, false, false, true, 0, {now, tick, false, false, false, true, true});
		const us early_last = tick - tick / 6;
		const us last = step(s, early_last, queued, false, false);
		assert(last == tick && fast + early_last + tick < 14'000 && first + last + tick >= 14'000);
		now += last;
		s.commit(1, false, true, false, false, false, false, 0, {now, tick, false, false, false, true, true});
		assert(detail.recovery27(false) == 0xc7000002);
		auto returned = s;
		for (unsigned i = 1; i <= 3; ++i)
		{
			const timing when{now + tick * i, tick, false, false, false, true};
			s.commit(1, true, false, false, false, false, false, queued, when);
			returned.commit(1, i == 3, i != 3, false, false, false, false, queued, when);
		}
		assert(detail.recovery27(false) == 0xc7001002 && detail.recovery27(true) == 0xc7001002);
		assert(!detail.recovery27(true));
		for (unsigned i = 0; i < 5000; ++i) detail.batch(true, true);
		assert(detail.recovery27(true) == 0xc7ffffff);
	}
	{
		using namespace uwp_polling_audio;
		constexpr us tick = 5333;
		// A late writer reappears after one eight-slot ring. Four audible
		// commits follow, with just 1 ms earned during refill. A 4 ms late
		// write should be audible without a second trip around the ring.
		const auto model = [&](bool infamous, unsigned holes)
		{
			stream s;
			us now = 100'000;
			const auto commit = [&](bool missing, bool early)
			{
				now += tick - (early ? 1000 : 0);
				s.commit(1, missing, !missing, false, false, false, early, 55'000,
					{now, tick, false, false, false, infamous});
			};
			commit(false, false);
			for (unsigned i = 0; i < holes; ++i) commit(true, false);
			for (unsigned i = 0; i < 4; ++i) commit(false, i == 2);
			return s;
		};
		auto s = model(true, 8);
		assert(s.ring_return && s.credit == 1000);
		const us due = s.next - s.credit;
		assert(!model(true, 7).ring_return && !model(true, 9).ring_return);
		assert(model(false, 8).deadline(1, due, tick, 55'000, 0) == due + 1000);
		const auto until = s.deadline(1, due, tick, 55'000, 0);
		assert(until == due + tick);
		assert(s.deadline(1, due + 4000, tick, 55'000, 0) == until);
		assert(!s.deadline(1, until, tick, 55'000, 0));
		assert(s.deadline(1, due, tick, 47'000, 0) == due + 1667);
		assert(!s.deadline(1, due + 1500, tick, 46'999, 0));
		assert(!s.deadline(1, due + 1500, tick, 55'000, 10'000));
		assert(!s.deadline(1, due, tick, 65'000, 0) && !s.deadline(2, due, tick, 55'000, 0));
		uwp_continuity::counters stats;
		uwp_continuity::writer_guard w;
		for (unsigned i = 4; i; --i) w.finish(due - i * tick, 1, 0, 1, stats);
		auto backed_off = w;
		backed_off.lanes[0].retry = until;
		assert(!backed_off.check_single(due, 55'000, 1, 1, 0, false, false, stats, true, until, tick));
		assert(!w.check_single(due, 55'000, 1, 1, 0, false, true, stats, true, until, tick));
		assert(!w.check_single(due, 55'000, 1, 1, 1, false, false, stats, true, until, tick));
		assert(!w.check_single(due, 55'000, 1, 1, 0, true, false, stats, true, until, tick));
		assert(w.check_single(due, 55'000, 1, 1, 0, false, false, stats, true, until, tick));
		assert(w.check_single(due + 3500, 55'000, 1, 1, 0, false, false, stats, true, until, tick));
		assert(!w.check_single(due + 4000, 55'000, 1, 0, 0, false, false, stats, true, until, tick));
		w.finish(due + 4000, 1, 0, 1, stats);
		assert(stats.n[uwp_continuity::returned_sound] == 1);
		for (unsigned i = 0; i < 4; ++i)
		{
			auto ended = s;
			ended.commit(i == 3 ? 2 : 1, i == 0, i >= 2, false, i == 2, false, false, 55'000,
				{due + 4000, tick, false, false, false, true});
			assert(!ended.ring_return);
		}
	}
	{
		using namespace uwp_polling_audio;
		constexpr us tick = 5333, fast = tick / 2, depth = 55'000, slip = 12'000;
		const auto pair = [&](const stream& s)
		{
			return s.tail_period(1, fast, tick, depth, false, true, true, slip);
		};
		stream s;
		s.commit(1, false, true, false, false, false, false, 0);
		assert(pair(s) == fast);
		auto other = s;
		other.commit(1, true, false, false, false, false, false, depth);
		assert(pair(other) == fast);
		s.commit(1, true, false, false, false, false, false, depth, {100'000, tick, false, false, false, true});
		assert(pair(s) == tick - tick / 3);
		assert(s.tail_period(1, fast, tick, 65'000, false, true, true, slip) == tick - tick / 6);
		assert(s.tail_period(1, fast, tick, 46'999, false, true, true, slip) == fast);
		assert(s.tail_period(1, fast, tick, 100'000, false, true, true, slip) == fast);
		assert(s.tail_period(1, fast, tick, depth, false, true, false, slip) == fast);
		assert(s.tail_period(1, fast, tick, depth, true, true, true, slip) == fast);
		assert(s.tail_period(2, fast, tick, depth, false, true, true, slip) == fast);
		assert(s.tail_period(1, fast, tick, depth, false, true, true, depth - tick - 26'000) == pair(s));
		assert(s.tail_period(1, fast, tick, depth, false, true, true, depth - tick - 25'999) == fast);
		assert(s.tail_period(1, tick + 1, tick, depth, false, true, true, slip) == tick + 1);
		assert(s.tail_period(1, fast, tick, depth, false, false, false, slip) == tick);
		// The old two-block refill outruns a 14 ms writer after a late wake.
		// With just one successor, keep a shorter refill and wait no longer
		// than three normal periods for the next guest slot.
		const auto early_last = tick - tick / 6;
		const auto first = pair(s);
		const auto last = s.tail_period(1, early_last, tick, depth, false, false, false, slip);
		assert(fast + early_last + tick < 14'000 && first + last + tick >= 14'000 && first + last < 2 * tick);
		for (us queued = 47'000; queued < 100'000; queued += 500)
		for (us hazard = 0; hazard <= 80'000; hazard += 1000)
		{
			const auto step = s.tail_period(1, fast, tick, queued, false, true, true, hazard);
			assert(step >= fast && step < tick);
			if (step > fast) assert(queued >= 26'000 + tick + hazard);
		}
		// Rechecking markers cannot arm or spend recovery. A changed
		// port, written silence or prolonged absence invalidates it.
		assert(s.tail_blocks == 8);
		auto reset = s;
		reset.commit(2, false, true, false, false, false, false, 0);
		assert(!reset.tail_blocks);
		reset = s;
		reset.commit(1, false, false, false, false, false, false, 0);
		assert(!reset.tail_blocks);
		reset = s;
		for (int i = 0; i < 8; ++i)
			reset.commit(1, true, false, false, false, false, false, depth);
		assert(!reset.tail_blocks);
		for (int i = 0; i < 8; ++i)
			s.commit(1, false, true, true, false, false, false, 0);
		assert(!s.tail_blocks && pair(s) == fast);
		// A sustained burst can also earn protection without a prior gap.
		s.commit(1, false, true, true, false, false, false, 0, {200'000, tick});
		s.commit(1, false, true, true, false, false, true, 0, {200'000 + fast, tick});
		assert(pair(s) == fast);
		s.commit(1, false, true, true, false, false, true, 0, {200'000 + fast * 2, tick});
		assert(s.credit && pair(s) == first);
	}
	{
		using namespace uwp_polling_audio;
		using uwp_continuity::writer_guard;
		constexpr us tick = 5333;
		auto& detail = uwp_protected_park::audio_detail;
		assert(detail.recovery20(true) == (std::array<word, 2>{}));
		stream s;
		uwp_continuity::counters stats;
		writer_guard writer;
		us now = 100'000;
		// A clean first burst has no prior late-writer history.
		for (unsigned i = 0; i < 4; ++i)
		{
			now += tick / 2;
			s.commit(1, false, true, i != 3, false, false, true, 0, {now, tick});
			writer.finish(now, 1, 0, 1, stats);
			if (i < 3) assert(!s.funded_deadline(1, now + tick, tick, 60'000, 0));
		}
		now += tick;
		const auto due = s.funded_deadline(1, now, tick, 60'000, 0);
		assert(!s.protect(1) && due == now + tick && !s.deadline(1, now, tick, 60'000, 0));
		assert(!s.funded_deadline(2, now, tick, 60'000, 0));
		assert(!s.funded_deadline(1, now, tick, 39'999, 0));
		assert(!s.funded_deadline(1, now, tick, 65'000, 0));
		assert(!s.funded_deadline(1, now, tick, 60'000, 10'000));
		assert(!s.funded_deadline(1, due, tick, 60'000, 0));
		assert(s.funded_deadline(1, now, tick, 40'000, 0) == now + tick / 2);
		auto stale = s;
		stale.recent_refills = 1;
		assert(!stale.funded_deadline(1, now, tick, 60'000, 0));
		auto probe = writer;
		assert(!probe.check_single(now, 60'000, 1, 1, 0, false, false, stats, false, 0, tick));
		assert(!probe.check_single(now, 60'000, 1, 1, 1, false, false, stats, false, 0, tick, due));
		assert(!probe.check_single(now, 60'000, 1, 1, 0, true, false, stats, false, 0, tick, due));
		assert(!probe.check_single(now, 60'000, 1, 1, 0, false, true, stats, false, 0, tick, due));
		assert(probe.check_single(now, 60'000, 1, 1, 0, false, false, stats, false, 0, tick, due));
		assert(probe.funded && probe.until == due);
		assert(probe.check_single(now + 500, 50'000, 1, 1, 0, false, false, stats, false, 0, tick, due + 500));
		assert(probe.until == due);
		probe.finish(now + 1000, 1, 0, 1, stats);
		assert(!probe.funded && detail.recovery20(true)[0] == 0x10001);
		probe = writer;
		probe.lanes[0].retry = due;
		assert(!probe.check_single(now, 60'000, 1, 1, 0, false, false, stats, false, 0, tick, due));
		// An existing check can cross a callback boundary only
		// inside the original deadline and above the funded floor.
		s.lease = 100;
		for (unsigned i = 0; i < 4; ++i) writer.finish(now, 1, 0, 1, stats);
		probe = writer;
		assert(probe.check_single(now, 69'000, 1, 1, 0, false, false, stats, true, 0, tick));
		assert(probe.check_single(now + 500, 59'000, 1, 1, 0, false, false, stats, true, due, tick, due));
		assert(probe.funded && probe.until == due);
		assert(!probe.check_single(now + 1000, 39'900, 1, 1, 0, false, false, stats, true, due, tick, due));
		probe.finish(now + 1000, 1, 1, 0, stats);
		assert(detail.recovery20(true)[0] == 1);
		// Keep previously earned time through the last supplied
		// block. A late write still consumes the balance.
		for (unsigned i = 0; i < 4; ++i)
		{
			now += tick / 2;
			s.commit(1, false, true, true, false, false, true, 0, {now, tick});
		}
		assert(s.credit == 2 * tick);
		now += tick;
		auto plain = s;
		plain.commit(1, false, true, false, false, false, false, 0, {now, tick});
		assert(plain.credit == 2 * tick);
		plain = s;
		plain.commit(1, false, true, false, false, false, true, 0, {now - 500, tick});
		assert(plain.credit == tick);
		s.commit(1, false, true, false, false, false, true, 0, {now - 500, tick, false, false, false, true});
		assert(s.credit == 2 * tick);
		s.commit(1, true, false, false, false, false, false, 36'000, {now + tick, tick});
		assert(!s.credit && !s.cover_end(1, true, false, tick, 36'000, 0));
		s.commit(1, true, false, true, false, false, false, 36'000, {now + 2 * tick, tick});
		assert(!s.cover_end(1, false, false, tick, 36'000, 0));
		assert(!s.cover_end(2, true, false, tick, 36'000, 0));
		assert(!s.cover_end(1, true, false, tick, 36'000, 10'000));
		assert(!s.cover_end(1, true, true, tick, 36'000, 0));
		assert(!s.cover_end(1, true, false, tick, 31'332, 0));
		assert(s.cover_end(1, true, false, tick, 31'333, 0));
		assert(detail.recovery20(false)[1] == 0x10004 && detail.recovery20(true)[1] == 0x10004);
		assert(!detail.recovery20(false)[1]);
		detail.funded_waits = 70'000;
		detail.tagged_ends = 70'000;
		assert(detail.recovery20(true) == (std::array<word, 2>{65535, 65535}));
	}
	{
		using namespace uwp_polling_audio;
		constexpr us tick = 5333;
		stream s;
		auto& detail = uwp_protected_park::audio_detail;
		const auto limit = [&](us depth, bool ahead, us hazard = 0)
		{
			return s.lead_period(1, 3000, tick, depth, false, ahead, hazard);
		};
		// Two early releases after an observed same-index return. The
		// mixer can leave some of their lead with a late writer.
		s.commit(1, false, true, false, true, false, false, 0, {100'000, tick});
		assert(limit(43'000, false) == 3000);
		s.commit(1, false, true, true, false, false, true, 0, {103'000, tick});
		assert(limit(39'999, false) == 3000);
		assert(limit(43'000, false) == 3000 + tick / 6);
		assert(limit(43'000, true) == 3000);
		assert(limit(43'000, false, 10'000) == 3000);
		s.commit(1, false, true, true, false, false, true, 0, {106'000, tick});
		assert(limit(43'000, false, 10'000) == 3000 + tick / 6);
		assert(limit(43'000, true, 10'000) == 3000);
		assert(limit(43'000, false, 24'000) == 3000);
		assert(limit(47'000, false, 10'000) == 3000);
		assert(s.lead_period(2, 3000, tick, 43'000, false, false, 10'000) == 3000);
		assert(s.lead_period(1, 3000, tick, 43'000, true, false, 10'000) == 3000);
		s.credit = 199;
		assert(limit(43'000, false, 10'000) == 3199);
		assert(s.lead_period(1, tick - 100, tick, 43'000, false, false, 10'000) == tick);
		assert(!detail.recovery19(false)[1]);
		s.commit(1, false, true, false, false, false, true, 0, {109'199, tick, false, false, true});
		s.commit(1, true, false, false, false, false, false, 75'000);
		s.commit(1, true, false, false, false, false, false, 75'000);
		assert(detail.recovery19(true)[1] == 0x10001u);
		assert(!detail.recovery19(false)[1]);
	}
	{
		using namespace uwp_polling_audio;
		constexpr us tick = 5333;
		auto& detail = uwp_protected_park::audio_detail;
		assert(!detail.recovery17(true));
		stream s;
		const auto period = [&](us depth, bool ahead = true)
		{
			const auto proposed = s.period(1, tick / 2, tick, depth, false, ahead);
			return s.burst_period(1, proposed, tick, depth, false, ahead, 0);
		};
		// No training from ordinary playback. A return after one
		// missing revolution arms the short burst guard on that port.
		s.commit(1, false, true, false, false, false, false, 0);
		assert(period(70'000) == tick / 2);
		for (unsigned i = 0; i < 8; ++i)
			s.commit(1, true, false, false, false, false, false, 55'000);
		s.commit(1, false, true, false, false, false, false, 0);
		assert(period(46'999) == tick / 2);
		assert(period(47'000) == tick - tick / 3);
		assert(period(64'999) == tick - tick / 3);
		assert(period(65'000) == tick - tick / 6);
		assert(period(74'999) == tick - tick / 6);
		assert(period(75'000) == tick / 2);
		assert(period(99'999) == tick / 2);
		assert(period(100'000) == tick - tick / 6);
		assert(period(55'000, false) == tick);
		assert(s.burst_period(2, 2666, tick, 60'000, false, true, 0) == 2666);
		assert(s.burst_period(1, 2666, tick, 60'000, true, true, 0) == 2666);
		assert(s.burst_period(1, 2666, tick, 60'000, false, true, 10'000) == 2666);
		assert(s.burst_period(1, 5500, tick, 60'000, false, true, 0) == 5500);
		assert(s.burst_period(1, 4600, tick, 60'000, false, true, 0) == 4600);
		assert(s.burst_period(1, 2666, tick, 100'000, false, true, 0) == 2666);
		assert(!detail.recovery17(false)); // Pre-deadline tag scans
		// A two-block burst can miss a following write at 14 ms when
		// its first slot is taken twice as fast as nominal. Leave the
		// last slot at nominal. Both still finish before real time.
		const auto first = period(55'000);
		const auto last = period(55'000, false);
		assert(tick / 2 + last + tick < 14'000);
		assert(first + last + tick >= 14'000 && first + last < 2 * tick);
		for (unsigned i = 0; i < 4; ++i)
		{
			assert(period(55'000) == first);
			s.commit(1, false, true, true, false, false, true, 0, {100'000 + i * first, tick, false, true});
		}
		assert(period(55'000) == tick / 2);
		assert(detail.recovery17(true) == 4);
		for (unsigned i = 0; i < 5; ++i)
		{
			auto t = s;
			for (unsigned j = 0; j < i; ++j)
				t.commit(1, false, true, true, false, false, true, 0);
			t.commit(1, true, false, false, false, false, false, 55'000);
			t.commit(1, true, false, false, false, false, false, 55'000);
			assert(detail.recovery17(true) == (i < 4 ? 65536u : 0u));
		}
		s.commit(2, true, false, false, false, false, false, 55'000);
		assert(!detail.recovery17(false));
		detail.burst_gaps = 70'000;
		detail.burst_limits = 80'000;
		assert(detail.recovery17(true) == 0xffffffffu && !detail.recovery17(false));
	}
	{
		uwp_audio::phrase_probe probe;
		const auto feed = [&](unsigned key, float gain)
		{
			std::array<float, 512> pcm{};
			for (unsigned i = 0; i < 16; ++i)
				pcm[32 * i] = key & (1u << (15 - i)) ? gain : -gain;
			const auto original = pcm;
			const bool found = probe.observe(pcm.data(), 256, 2, 3);
			assert(pcm == original);
			return found;
		};
		// Changing gain and holes defeat the bit-exact mixed phrase
		// counter. This extra hint must leave every sample intact.
		for (unsigned i = 1; i <= 8; ++i) assert(!feed(i, .75f));
		for (unsigned i = 0; i < 8; ++i) assert(!probe.observe(nullptr, 256, 2, 3));
		for (unsigned i = 1; i <= 8; ++i) assert(feed(i, .25f) == (i == 8));
		probe.reset();
		for (unsigned i = 1; i <= 8; ++i) assert(!feed(i, .25f));
		assert(!probe.observe(nullptr, 256, 2, 1));
		for (unsigned i = 1; i <= 8; ++i) assert(!feed(i, .25f));
		for (unsigned i = 0; i < 1800; ++i) assert(!feed(9, .45f));
		for (unsigned i = 1; i <= 8; ++i) assert(!feed(i, .25f));
		probe.cursor = UINT32_MAX;
		assert(!feed(2, .35f));
	}
	// The callback can receive complete buffers despite a mixer gap.
	// Test both transitions in the private float mix and ensure real
	// silence, extra missing blocks and port resets add no samples.
	for (const unsigned channels : {2u, 6u, 8u})
	{
		uwp_audio::mixer_edges mix;
		std::array<float, 256 * 8> pcm{};
		const auto missing = [&]{ return mix.missing(pcm.data(), channels, 48000, 256); };
		const auto supply = [&]{ mix.supplied(pcm.data(), channels, 48000, 256); };
		assert(!missing());
		supply();
		assert(!missing());
		for (unsigned i = 0; i < pcm.size(); ++i) pcm[i] = i & 1 ? -0.5f : 0.75f;
		const auto clean = pcm;
		supply();
		assert(clean == pcm);
		pcm.fill(1.f);
		assert(missing());
		for (unsigned i = 0; i < 256 * channels; ++i)
		{
			const auto frame = i / channels;
			assert(pcm[i] == (frame < 48 ? clean[i] * (float(47 - frame) / 48) : 0.f));
		}
		for (unsigned i = 256 * channels; i < pcm.size(); ++i) assert(pcm[i] == 1.f);
		assert(!missing());
		pcm = clean;
		supply();
		for (unsigned i = 0; i < pcm.size(); ++i)
			assert(pcm[i] == clean[i] * (i / channels < 48 ? float(i / channels + 1) / 48 : 1.f));
		pcm = clean;
		supply();
		assert(pcm == clean && missing());
		mix = {};
		pcm = clean;
		supply();
		assert(pcm == clean);
		pcm.fill(0.f);
		supply();
		assert(!missing());
	}
	{
		using namespace uwp_continuity;
		writer_guard guard{};
		counters stats{};
		const auto prime = [&](us until)
		{
			for (unsigned i = 200; i; --i)
				guard.finish(until - i * 5333, 3, 0, 1, stats);
		};
		for (unsigned i = 1; i <= 3; ++i)
		{
			const us t = i * 9'000'000ull;
			prime(t);
			assert(guard.check(t, 81000, 3, 3, 0, false, false, stats, true));
			assert(guard.until - t == (i < 3 ? 61000u : 12000u));
			guard.finish(guard.until, 3, 3, 0, stats);
		}
		assert(stats.shortened == 1);
		prime(35'000'000);
		assert(guard.check(35'000'000, 81000, 3, 3, 0, false, false, stats, true));
		guard.finish(35'008'000, 3, 0, 1, stats);
		assert(!guard.failures && stats.shortened == 2);
		prime(40'000'000);
		assert(guard.check(40'000'000, 81000, 3, 3, 0, false, false, stats, true));
		assert(guard.until == 40'061'000);
		// An RSX dependency can appear after the first probe. Its
		// budget starts at the original probe and cannot reopen.
		assert(guard.check(40'010'000, 81000, 3, 3, 0, false, true, stats, true));
		assert(guard.until == 40'024'000);
		assert(!guard.check(40'024'000, 81000, 3, 3, 0, false, false, stats, true));
		guard.restart_ports(1);
		assert(!guard.failed_mask);
	}
	{
		uwp_audio::stats counts{};
		uwp_audio::port_history history;
		for (unsigned i = 1; i <= 8; ++i) history.observe(i, true, true, false, counts);
		for (unsigned i = 0; i < 500; ++i) history.observe(0, true, false, false, counts);
		for (unsigned i = 1; i <= 8; ++i) history.observe(i, true, true, false, counts);
		assert(counts.first_loops == 1 && counts.port_lag == 508 && !counts.other_loops);
		history.observe(0, false, false, true, counts);
		for (unsigned i = 1; i <= 8; ++i) history.observe(i, true, true, true, counts);
		assert(!counts.other_loops && counts.gap_loops == 1);
		for (unsigned i = 1; i <= 8; ++i) history.observe(i, true, true, true, counts);
		assert(counts.other_loops == 1);
		for (unsigned i = 0; i < 900; ++i) history.observe(42, true, true, true, counts);
		assert(counts.other_loops == 1);
	}
	{
		// A restored port has no recorded block times. Reused counters,
		// gaps and wrap must not recover stamps from another lifetime.
		uwp_audio::tag_history tags;
		assert(!tags.find(0));
		tags.commit(0, 0);
		assert(tags.find(0) && *tags.find(0) == 0);
		tags.commit(1, 5'333);
		assert(!tags.find(2) && tags.find(0));
		tags.commit(3, 9'111);
		assert(!tags.find(1) && !tags.find(2));
		tags.commit(UINT64_MAX, 100'400);
		tags.commit(0, 105'733);
		assert(!tags.find(UINT64_MAX) && *tags.find(0) == 105'733);
		tags.clear();
		assert(!tags.find(0));
	}
	{
		// A single changed rear sample breaks an otherwise identical
		// sequence. Never count through silence, a hole or a restart.
		uwp_audio::stats stats;
		uwp_audio::mix_comparison repeats;
		std::array<float, 2048> mix{};
		mix[0] = .25f;
		const auto original = mix;
		for (unsigned i = 0; i < 4; ++i)
			repeats.observe(mix.data(), mix.size(), 3, stats);
		assert(mix == original && stats.repeat_blocks == 3 && stats.repeat_peak == 3);
		mix.back() = .125f;
		repeats.observe(mix.data(), mix.size(), 3, stats);
		repeats.observe(nullptr, mix.size(), 3, stats);
		repeats.observe(mix.data(), mix.size(), 3, stats);
		repeats.observe(mix.data(), mix.size(), 0, stats);
		repeats.observe(mix.data(), mix.size(), 3, stats);
		repeats.reset();
		repeats.observe(mix.data(), mix.size(), 3, stats);
		repeats.observe(mix.data(), mix.size(), 1, stats);
		repeats.observe(mix.data(), 512, 1, stats);
		assert(stats.repeat_blocks == 3 && stats.repeat_peak == 3);
		repeats.observe(mix.data(), 512, 1, stats);
		assert(stats.repeat_blocks == 4 && stats.repeat_peak == 3);
	}
	{
		using meter = uwp_audio::mix_comparison;
		std::array<float, 2048> signal{};
		signal[0] = .125f;
		for (unsigned length : {1u, 2u, 7u, 8u, 9u, 96u, 375u, 376u})
		{
			meter detector;
			uwp_audio::stats stats;
			const bool eligible = length >= 8 && length <= 375;
			for (unsigned i = 0; i < 1200; ++i)
			{
				// Only the final rear-channel sample distinguishes blocks.
				signal.back() = static_cast<float>(i % length) / 512.f;
				detector.observe(signal.data(), signal.size(), 5, stats);
				const bool match = eligible && i >= length + 7;
				assert(stats.phrase_repeats == (match ? i - length - 6 : 0));
				assert(stats.phrase_lag.exchange(0) == (match ? length : 0));
			}
		}
		for (unsigned reason = 0; reason < 6; ++reason)
		{
			meter detector;
			uwp_audio::stats stats;
			auto phrase = [&](bool second)
			{
				for (unsigned i = 0; i < 8; ++i)
				{
					signal[1] = (i + 1) * .0625f;
					signal.back() = second && reason == 5 && i == 2 ? .125f : 0.f;
					detector.observe(signal.data(), second && reason == 4 ? 512 : signal.size(),
						second && reason == 3 ? 3 : 5, stats);
				}
			};
			phrase(false);
			if (reason == 0) detector.reset(); // pause or port restart
			if (reason == 1) detector.observe(nullptr, signal.size(), 5, stats); // quiet
			if (reason == 2) detector.observe(signal.data(), signal.size(), 0, stats); // partial
			phrase(true);
			assert(!stats.phrase_repeats && !stats.phrase_lag);
		}
	}
	{
		using namespace uwp_continuity;
		// At a single producer's first hole, an early advance loses a
		// late impact. Hold only with device reserve and a proven writer.
		counters stats;
		writer_guard source;
		for (unsigned i = 1; i <= 8; ++i)
			source.finish(i * 5333, 1, 0, 1, stats);
		auto recovered = source;
		assert(recovered.check_single(50'000, 140'000, 1, 1, 0, false, false, stats));
		assert(recovered.check_single(55'000, 135'000, 1, 1, 0, false, true, stats));
		assert(recovered.until == 60'000);
		assert(!recovered.check_single(56'000, 134'000, 1, 0, 0, false, false, stats));
		recovered.finish(56'000, 1, 0, 1, stats);
		assert(stats.read()[returned_sound] == 1 && stats.read()[filled_empty] == 1);
		auto late = source;
		assert(late.check_single(50'000, 140'000, 1, 1, 0, false, true, stats));
		assert(!late.check_single(60'000, 130'000, 1, 1, 0, false, true, stats));
		late.finish(60'000, 1, 1, 0, stats);
		for (unsigned i = 1; i <= 8; ++i)
			late.finish(60'000 + i * 5333, 1, 0, 1, stats);
		assert(!late.check_single(110'000, 140'000, 1, 1, 0, false, true, stats));
		assert(!source.check_single(50'000, 64'999, 1, 1, 0, false, true, stats));
		assert(!source.check_single(50'000, 140'000, 1, 1, 1, false, false, stats));
		assert(!source.check_single(50'000, 140'000, 1, 1, 0, true, false, stats));
		assert(!source.check_single(50'000, 140'000, 3, 1, 0, false, true, stats));
		assert(!source.check_single(50'000, 140'000, 1, 0, 0, false, true, stats));
		auto silent = writer_guard{};
		for (unsigned i = 1; i <= 20; ++i)
		{
			source.finish(45'000 + i * 5333, 1, 0, 0, stats);
			silent.finish(45'000 + i * 5333, 1, 0, 0, stats);
		}
		assert(!silent.check_single(160'000, 140'000, 1, 1, 0, false, false, stats));
		assert(source.check_single(160'000, 140'000, 1, 1, 0, false, false, stats));
		source.finish(161'000, 1, 0, 0, stats);
		assert(!source.check_single(170'000, 140'000, 1, 1, 0, false, false, stats));
	}
	{
		using namespace uwp_continuity;
		// A return after one whole ring should protect a late writer,
		// but only after it supplies four consecutive audible slots.
		uwp_polling_audio::stream stream;
		counters stats;
		writer_guard writer;
		const auto start = uwp_polling_audio::read();
		const auto commit = [&](bool hole, bool early = false)
		{
			stream.commit(1, hole, !hole, false, false, false, early, 55'000);
			writer.finish(0, 1, hole, !hole, stats);
		};
		commit(false, true);
		for (unsigned i = 0; i < 8; ++i) commit(true);
		assert(!stream.protect(1));
		for (unsigned i = 0; i < 4; ++i)
		{
			assert(!stream.protect(1));
			commit(false);
		}
		assert(stream.protect(1) && !stream.protect(2));
		assert(stream.period(1, 2666, 5333, 100'000, false) == 4445);
		assert(stream.period(1, 2666, 5333, 99'999, false) == 2666);
		assert(stream.period(1, 2666, 5333, 120'000, true) == 2666);
		assert(stream.period(2, 2666, 5333, 120'000, false) == 2666);
		assert(stream.period(1, 5500, 5333, 120'000, false) == 5500);
		const auto after = uwp_polling_audio::read();
		assert(after[2] == start[2] + 1 && after[3] == start[3] + 1);
		auto ordinary = writer;
		assert(!ordinary.check_single(100'000, 120'000, 1, 1, 0, false, false, stats));
		auto hold = writer;
		assert(hold.check_single(100'000, 120'000, 1, 1, 0, false, false, stats, stream.protect(1)));
		assert(hold.adaptive_single && hold.until == 116'000);
		auto pending = hold, drained = hold;
		assert(!pending.check_single(110'000, 110'000, 1, 1, 0, false, true, stats, true));
		assert(!drained.check_single(110'000, 64'999, 1, 1, 0, false, false, stats, true));
		assert(hold.check_single(115'999, 102'000, 1, 1, 0, false, false, stats, true));
		assert(!hold.check_single(116'000, 102'000, 1, 1, 0, false, false, stats, true));
		stream.commit(1, true, false, false, true, hold.adaptive_single, false, 102'000);
		hold.finish(116'000, 1, 1, 0, stats);
		assert(!stream.protect(1) && !hold.adaptive_single);
		for (unsigned i = 0; i < 4; ++i) hold.finish(120'000 + i * 5333, 1, 0, 1, stats);
		assert(!hold.check_single(150'000, 120'000, 1, 1, 0, false, false, stats, true));
		for (unsigned i = 0; i < 8; ++i) commit(false);
		assert(!stream.protect(1));
		stream.commit(1, false, true, false, true, false, false, 115'000);
		assert(stream.protect(1));
		for (unsigned i = 0; i < 4; ++i)
			stream.commit(1, false, true, true, false, false, true, 115'000);
		assert(stream.period(1, 2666, 5333, 120'000, false) == 2666);
		auto expired = stream, changed = stream, silent = stream;
		for (unsigned i = 0; i < 188; ++i)
			expired.commit(1, false, true, false, false, false, false, 115'000);
		changed.commit(0, false, false, false, false, false, false, 0);
		silent.commit(1, false, false, true, false, false, false, 100'000);
		assert(!expired.protect(1) && !changed.protect(1) && !silent.protect(1));
		for (unsigned i = 0; i < 16; ++i)
		{
			auto plain = writer;
			auto trained = writer;
			const us arrival = 110'100 + i * 380;
			assert(plain.check_single(100'000, 120'000, 1, 1, 0, false, false, stats));
			assert(!plain.check_single(110'000, 110'000, 1, 1, 0, false, false, stats));
			assert(trained.check_single(100'000, 120'000, 1, 1, 0, false, false, stats, stream.protect(1)));
			assert(trained.check_single(arrival - 1, 100'000, 1, 1, 0, false, false, stats, true));
			assert(!trained.check_single(arrival, 100'000, 1, 0, 0, false, false, stats, true));
			stream.commit(1, false, true, false, trained.held, trained.adaptive_single, false, 100'000);
			trained.finish(arrival, 1, 0, 1, stats);
		}
		const auto end = uwp_polling_audio::read();
		assert(end[0] - start[0] == 17 && end[1] - start[1] == 16);
	}
	{
		using namespace uwp_continuity;
		constexpr us tick = 5333;
		uwp_polling_audio::stream stream;
		writer_guard writer;
		counters stats;
		us now = 10'000;
		const auto initial = uwp_polling_audio::read_extra();
		const auto advance = [&](us elapsed, bool early, bool missing, bool audible, bool held, us depth)
		{
			now += elapsed;
			stream.commit(1, missing, audible, false, held, false, early, depth,
				{now, tick, held && writer.repaying});
			writer.finish(now, 1, missing, audible, stats);
		};
		// A new or silent port has no history to borrow against.
		for (unsigned i = 0; i < 8; ++i) advance(tick / 2, true, false, true, false, 53'000);
		assert(!stream.deadline(1, now + tick, tick, 53'000, 0));
		for (unsigned i = 0; i < 8; ++i) advance(tick, false, true, false, false, 44'000);
		auto burst = stream;
		for (unsigned i = 1; i < 4; ++i)
		{
			burst.commit(1, false, true, true, false, false, true, 53'000, {now + i * 2666, tick});
			assert(!burst.protect(1));
			assert(burst.period(1, 4445, tick, 53'000, false, false) == tick);
			assert(burst.period(1, 4445, tick, 46'999, false, false) == 4445);
			assert(burst.period(1, 4445, tick, 53'000, false, true) == 4445);
			assert(burst.period(1, 4445, tick, 53'000, true, false) == 4445);
			assert(!burst.deadline(1, now + i * 2666 + tick, tick, 53'000, 0));
		}
		for (unsigned i = 0; i < 4; ++i) advance(tick, false, false, true, false, 53'000);
		assert(stream.protect(1));
		assert(!stream.deadline(1, now + tick, tick, 53'000, 0));
		// Even the first proposed acceleration after a ring gap can
		// outrun a trained writer if this is its last ready block.
		assert(!stream.recent_refills);
		assert(stream.period(1, 4445, tick, 53'000, false, false) == tick);
		assert(stream.period(1, 4445, tick, 46'999, false, false) == 4445);
		assert(stream.period(1, 2666, tick, 53'000, false, true) == 2666);
		assert(stream.period(1, 4445, tick, 53'000, true, false) == 4445);
		// Two complete half-speed intervals fund at most one deadline.
		advance(tick / 2, true, false, true, false, 53'000);
		advance(tick / 2, true, false, true, false, 53'000);
		assert(stream.credit == tick);
		assert(stream.period(1, 4445, tick, 53'000, false, false) == tick);
		assert(stream.period(1, 4445, tick, 46'999, false, false) == tick);
		assert(stream.period(1, 4445, tick, 46'999, false, false, 10'000) == 4445);
		assert(stream.period(1, 4445, tick, 40'000, false, false) == tick);
		assert(stream.period(1, 4445, tick, 39'999, false, false) == 4445);
		assert(stream.period(1, 4445, tick, 40'000, true, false) == 4445);
		assert(stream.period(1, 2666, tick, 40'000, false, true) == 2666);
		auto small = stream;
		small.credit = 123;
		assert(small.period(1, 4445, tick, 40'000, false, false) == 4568);
		small.recent_refills = 2;
		assert(small.period(1, 4445, tick, 40'000, false, false) == 4445);
		assert(stream.period(1, 2666, tick, 53'000, false, true) == 2666);
		assert(stream.period(1, 2666, tick, 53'000, true, false) == 2666);
		const auto due = now + tick;
		const auto until = stream.deadline(1, due, tick, 53'000, 0);
		assert(until == due + tick);
		assert(!stream.deadline(1, due + tick, tick, 53'000, 0));
		assert(!stream.deadline(1, due, tick, 65'000, 0));
		assert(stream.deadline(1, due, tick, 46'999, 0) == due + tick / 2);
		assert(!stream.deadline(1, due, tick, 39'999, 0));
		assert(!stream.deadline(1, due, tick, 46'999, 10'000));
		assert(!stream.deadline(1, due, tick, 53'000, 30'000));
		assert(!stream.deadline(2, due, tick, 53'000, 0));
		assert(stream.deadline(1, due, tick, 47'000, 0) == due + 1667);
		assert(stream.deadline(1, due, tick, 53'000, 25'000) == due + 2000);
		auto silent = stream;
		silent.commit(1, false, false, false, false, false, false, 53'000, {due, tick});
		assert(!silent.deadline(1, due + tick, tick, 53'000, 0));
		// A short hold requires every dependency guard and cannot reopen
		// or extend an earlier hold. Device drainage cancels it immediately.
		assert(!writer.check_single(due, 53'000, 1, 1, 0, false, false, stats, true));
		assert(!writer.check_single(due, 53'000, 1, 1, 0, false, true, stats, true, until));
		assert(!writer.check_single(due, 53'000, 1, 1, 1, false, false, stats, true, until));
		assert(!writer.check_single(due, 53'000, 1, 1, 0, true, false, stats, true, until));
		assert(!writer.check_single(due, 53'000, 3, 3, 0, false, false, stats, true, until));
		assert(!writer.check_single(due, 53'000, 1, 1, 0, false, false, stats, false, until));
		auto ordinary = writer;
		assert(ordinary.check_single(due, 92'000, 1, 1, 0, false, false, stats, true));
		assert(!ordinary.check_single(due + 500, 64'000, 1, 1, 0, false, false, stats, true, until));
		assert(writer.check_single(due, 53'000, 1, 1, 0, false, false, stats, true, until));
		assert(writer.repaying && !writer.adaptive_single && writer.until == until);
		assert(writer.check_single(due + 500, 53'000, 1, 1, 0, false, false, stats, true, until + 500));
		assert(writer.until == until);
		assert(!writer.check_single(due + 600, 43'000, 1, 1, 0, false, false, stats, true, until));
		advance(tick + 600, false, false, true, writer.held, 43'000);
		assert(!writer.repaying && !stream.credit);
		const auto final = uwp_polling_audio::read_extra();
		for (unsigned i = 0; i < final.size(); ++i) assert(final[i] - initial[i] == 1);
	}
	{
		using namespace uwp_continuity;
		// Polling bursts earn time only on actual early commits. Model
		// the next 10 ms device callback at each 100 us phase, including
		// one just before a late write becomes visible. Never consume
		// more than the lead earned or wait through a depleted queue.
		auto& detail = uwp_protected_park::audio_detail;
		detail.recovery16(true);
		constexpr us tick = 5333;
		us now = 100'000;
		counters stats;
		uwp_polling_audio::stream stream;
		writer_guard ready;
		for (unsigned i = 0; i < 8; ++i)
		{
			const bool early = i >= 4;
			now += early ? tick / 2 : tick;
			stream.commit(1, false, true, true, !i, false, early, 60'000, {now, tick});
			ready.finish(now, 1, 0, 1, stats, 1);
		}
		assert(stream.credit == 2 * tick && stream.protect(1));
		const us due = now + tick;
		assert(stream.deadline(1, due, tick, 64'000, 0) == due + 2 * tick);
		assert(stream.deadline(1, due, tick, 64'000, 10'000) == due + tick);
		assert(stream.deadline(1, due, tick, 55'000, 0) == due + 9667);
		assert(stream.deadline(1, due, tick, 54'999, 0) == due + tick);
		auto stale = stream;
		stale.recent_refills = 4;
		assert(!stale.deadline(1, due, tick, 46'000, 0));
		stale.commit(1, false, true, true, false, false, true, 62'000, {now - 1, tick});
		assert(!stale.credit);
		unsigned probes = 0, rescues = 0;
		for (us depth : {44'000, 64'000})
		{
			const us end = stream.deadline(1, due, tick, depth, 0);
			const us arrival = due + (depth == 44'000 ? 1800 : 6300);
			assert(end > arrival && end <= stream.next);
			auto conflict = ready;
			assert(!conflict.check_single(due, depth, 1, 1, 0, false, true, stats, true, end, tick));
			assert(!conflict.check_single(due, depth, 1, 1, 0, true, false, stats, true, end, tick));
			assert(!conflict.check_single(due, depth, 1, 1, 1, false, false, stats, true, end, tick));
			assert(!conflict.check_single(due, depth, 3, 3, 0, false, false, stats, true, end, tick));
			assert(!conflict.check_single(due, depth, 1, 1, 0, false, false, stats, false, end, tick));
			for (us phase = 100; phase <= 10'000; phase += 100)
			{
				auto w = ready;
				us t = due;
				while (t < arrival)
				{
					const auto queued = depth - (t >= due + phase ? 10'000 : 0);
					const auto until = stream.deadline(1, t, tick, queued, 0);
					if (!w.check_single(t, queued, 1, 1, 0, false, false, stats, true, until, tick)) break;
					assert(w.until <= end && w.until > t && queued >= 40'000);
					t = std::min(w.until, t + 500);
				}
				const auto drained = ((t - due + 10'000 - phase) / 10'000) * 10'000;
				assert(t <= end && depth >= 30'000 + drained);
				const bool returned = t >= arrival;
				if (depth == 44'000 || t > due + tick)
				{
					++probes;
					rescues += returned;
				}
				w.finish(t, 1, !returned, returned, stats);
				assert(!w.repaying && !w.thin_single && !w.extra_after);
				auto resumed = stream;
				resumed.commit(1, !returned, returned, false, true, false, false, depth, {t, tick, true});
				assert(!resumed.credit);
			}
		}
		const auto packed = detail.recovery16(false);
		assert(probes > 100 && probes <= 200 && rescues > 100 && rescues < probes);
		assert(((packed >> 16) & 255u) == probes && (packed >> 24) == rescues);
		assert(detail.recovery16(true) == packed && !detail.recovery16(false));
		std::printf("Single polling rechecks recovered %u modeled late slots in %u extended probes.\n", rescues, probes);
	}
	{
		using namespace uwp_continuity;
		// A recovered independent producer can sustain a new late block
		// within the former retry window. Vary its arrival deterministically.
		for (unsigned j = 0; j < 256; ++j)
		{
			counters before_stats, after_stats, silence_stats;
			writer_guard original;
			for (unsigned i = 1; i <= 10; ++i)
				original.finish(i * 5333, 3, 0, 3, before_stats);
			original.lanes[1].retry = 500'000;
			original.lanes[1].misses = 2;
			auto resumed = original, silent = original, interrupted = original;
			for (unsigned i = 0; i < 4; ++i)
			{
				const auto t = 60'000 + i * 5333;
				original.finish(t, 3, 0, 3, before_stats);
				resumed.finish(t, 3, 0, 3, after_stats, 2);
				silent.finish(t, 3, 0, 1, silence_stats, 2);
				interrupted.finish(t, 3, i == 2 ? 2 : 0, i == 2 ? 1 : 3, silence_stats, 2);
				if (i < 3) assert(resumed.lanes[1].retry == 500'000);
			}
			assert(original.lanes[1].retry == 500'000);
			assert(silent.lanes[1].retry == 500'000 && interrupted.lanes[1].retry == 500'000);
			assert(!resumed.lanes[1].retry && !resumed.lanes[1].misses);
			const us delay = 1000 + (j * 997u) % 20'000u;
			assert(!original.check(90'000, 180'000, 3, 2, 0, false, false, before_stats));
			original.finish(90'000, 3, 2, 1, before_stats);
			assert(resumed.check(90'000, 180'000, 3, 2, 0, false, false, after_stats));
			assert(!resumed.check(90'000 + delay, 180'000 - delay, 3, 0, 0, false, false, after_stats));
			resumed.finish(90'000 + delay, 3, 0, 3, after_stats);
			assert(before_stats.read()[returned_sound] == 0 && after_stats.read()[returned_sound] == 1);
			assert(before_stats.read()[unsigned(ports) + unsigned(stride) + unsigned(uwp_continuity::missing)] == 1);
			assert(after_stats.read()[unsigned(ports) + unsigned(stride) + unsigned(uwp_continuity::missing)] == 0);
		}
		std::puts("Writer restart: recovered all 256 modeled late blocks; silent/interrupted lanes retain backoff");
	}

	{
		uwp_audio::output_admission gate;
		assert(!gate.wait(100, true, true));
		assert(gate.wait(200, false, true));
		assert(gate.wait(20'199, false, true));
		assert(!gate.wait(20'200, false, true));
		assert(!gate.wait(200'000, false, true)); // no unbounded rearm
		assert(!gate.wait(201'000, true, true));
		assert(gate.wait(202'000, false, true));
		assert(!gate.wait(203'000, false, false));
		assert(!gate.blocked);
		assert(gate.wait(204'000, false, true));
	}
	{
		using namespace uwp_continuity;
		constexpr us period = 5333;
		mix_dependency_budget budget;
		assert(!budget.observe(100'000, 90'000, period, false, true));
		assert(!budget.observe(100'000, 90'000, period, true, false));
		assert(budget.observe(100'000, 90'000, period, true, true) == 111'332);
		assert(budget.observe(110'000, 90'000, period, true, false) == 111'332);
		assert(budget.observe(115'000, 90'000, period, true, true) == 111'332);
		budget = {};
		assert(budget.observe(200'000, 90'000, period, true, true) == 205'333);

		// A pending frame can depend on the next MIX. Its producer may
		// deliver quickly or need the event first. One deadline covers
		// both changing tags and missing-writer retries, with no re-arm.
		counters stats;
		writer_guard writer;
		for (unsigned i = 1; i <= 10; ++i)
			writer.finish(i * period, 3, 0, 3, stats);
		const auto baseline = writer;
		assert(writer.check(200'000, 180'000, 3, 2, 0, false, true, stats, false, budget.until));
		assert(writer.until == 205'333);
		assert(writer.check(205'332, 175'000, 3, 2, 0, false, false, stats, false, budget.until));
		assert(!writer.check(205'333, 175'000, 3, 2, 0, false, false, stats, false, budget.until));
		assert(!writer.check(206'000, 180'000, 3, 2, 0, false, false, stats));
		auto quick = baseline;
		assert(quick.check(200'000, 180'000, 3, 2, 0, false, true, stats, false, budget.until));
		assert(!quick.check(202'000, 178'000, 3, 0, 0, false, true, stats, false, budget.until));
		quick.finish(202'000, 3, 0, 3, stats);
		assert(stats.read()[returned_sound] == 1);
		// A polling stream retains the original, proven late-packet path.
		auto independent = baseline;
		assert(independent.check(200'000, 180'000, 3, 2, 0, false, true, stats, true));
		assert(independent.until == 320'000);
		// If the dependency arises after a hold opened, shorten it too.
		auto mid = baseline;
		assert(mid.check(200'000, 180'000, 3, 2, 0, false, false, stats));
		assert(mid.check(203'000, 177'000, 3, 2, 0, false, true, stats, false, 205'333));
		assert(mid.until == 205'333);
		assert(!mid.check(205'333, 175'000, 3, 2, 0, false, false, stats));
	}
	{
		uwp_audio::partial_write_guard single;
		assert(single.wait(1'000, 0, 5333, 11'140, false, true));
		assert(!single.wait(1'500, 0, 5333, 11'140, false, true));
		assert(!single.wait(2'000, 0, 5333, 85'000, false, true));
		using uwp_audio::partial_write_guard;
		constexpr std::uint64_t period = 5333;
		partial_write_guard normal;
		assert(normal.wait(period, 0, period, 100'000, false));
		assert(normal.until == 4 * period);
		assert(normal.wait(normal.until - 1, 0, period, 85'000, false));
		assert(!normal.wait(normal.until, 0, period, 85'000, false));
		assert(!normal.wait(normal.until + 1, 0, period, 180'000, false));

		// The former timeout is already long past when the writer
		// first resumes after a frame stall. Give it a bounded chance.
		partial_write_guard late;
		assert(late.wait(110'000, 0, period, 90'000, false));
		assert(late.until == 110'000 + 2 * period);
		assert(late.wait(115'000, 0, period, 85'000, false));
		assert(!late.wait(120'666, 0, period, 80'000, false));

		// Only spend real reserve, and never reopen a stopped hold.
		partial_write_guard shallow;
		assert(shallow.wait(110'000, 0, period, 29'000, false));
		assert(shallow.until == 113'000);
		assert(!shallow.wait(111'000, 0, period, 26'500, false));
		assert(!shallow.wait(112'000, 0, period, 180'000, false));
		partial_write_guard pressure;
		assert(pressure.wait(110'000, 0, period, 180'000, false));
		assert(!pressure.wait(110'500, 0, period, 180'000, true));
		assert(!pressure.wait(111'000, 0, period, 180'000, false));
		partial_write_guard empty;
		assert(!empty.wait(110'000, 0, period, 0, false));
		assert(!empty.wait(111'000, 0, period, 180'000, false));
	}
	{
		using namespace uwp_continuity;
		counters stats;
		writer_guard guard;
		guard.finish(1, 7, 0, 5, stats);
		for (unsigned n = 1; n <= 20; ++n) guard.finish(n * 5333, 7, 0, 1, stats);
		assert(guard.at_risk(0) == 1 && guard.at_risk(6) == 5);
		// Never hold music for a permanently silent lane, a queued
		// successor, a full ring, or a device that needs a refill now.
		for (unsigned mode = 0; mode < 5; ++mode)
		{
			auto copy = guard;
			assert(!copy.check(120000, mode == 0 ? 28000 : 100000, 7,
				mode == 1 ? 2 : 4, mode == 2 ? 4 : 0, mode == 3, false, stats, mode != 4));
		}
		auto muted = guard;
		auto missed = guard;
		assert(missed.check(120000, 100000, 7, 4, 0, false, false, stats, true));
		assert(!missed.check(180000, 40000, 7, 4, 0, false, false, stats, true));
		missed.finish(180000, 7, 4, 1, stats);
		missed.finish(185333, 7, 0, 5, stats);
		assert(missed.check(190666, 40000, 7, 4, 0, false, false, stats, true));
		assert(muted.check(120000, 100000, 7, 4, 0, false, false, stats, true));
		assert(!muted.check(122000, 98000, 7, 0, 0, false, false, stats, true));
		muted.finish(122000, 7, 0, 1, stats);
		for (unsigned n = 1; n <= 200; ++n) muted.finish(122000 + n * 5333, 7, 0, 1, stats);
		assert(!muted.check(1200000, 180000, 7, 4, 0, false, true, stats, true));
		assert(!stats.read()[returned_sound]); // fresh zeros cannot rearm the probe
		for (unsigned mode = 0; mode < 4; ++mode)
		{
			auto copy = guard;
			assert(copy.check(120000, 100000, 7, 4, 0, false, false, stats, true));
			if (mode == 3) copy.restart_ports(4);
			assert(!copy.check(125000, mode == 0 ? 26000 : 95000, 7, 4,
				mode == 1 ? 4 : 0, mode == 2, false, stats, true));
		}
		// One writer may sometimes need an index change and at other
		// times be genuinely late. A past miss must not keep shortening
		// later recovery windows after a clean second.
		writer_guard polled;
		polled.finish(10, 7, 0, 1, stats);
		assert(polled.check(6000, 100000, 7, 1, 0, false, true, stats, true));
		assert(!polled.check(81000, 25000, 7, 1, 0, false, true, stats, true));
		polled.finish(81000, 7, 1, 0, stats);
		assert(polled.at_risk(1) == 1);
		for (unsigned n = 1; n <= 210; ++n) polled.finish(81000 + n * 5333, 7, 0, 1, stats);
		auto pair = polled;
		assert(polled.check(1210000, 180000, 7, 1, 0, false, true, stats, true));
		assert(!polled.short_probe && polled.until == 1330000);
		assert(polled.check(1294999, 95001, 7, 1, 0, false, true, stats, true));
		assert(!polled.check(1295000, 95000, 7, 0, 0, false, true, stats, true));
		polled.finish(1295000, 7, 0, 1, stats);
		assert(stats.read()[returned_sound] == 1);
		auto different = pair;
		assert(different.check(1210000, 180000, 7, 7, 0, false, true, stats, true));
		assert(different.until == 1234000); // all writers silent with a pending signal
		pair.finish(1210000, 7, 0, 5, stats);
		assert(pair.check(1215500, 100000, 7, 1, 0, false, true, stats, true));
		assert(!pair.short_probe && pair.until == 1295500);
	}
	{
		using namespace uwp_continuity;
		writer_guard guard;
		counters stats;
		// One audible writer, two quiet writers, no MIX subscriber.
		for (unsigned i = 1; i <= 10; ++i) guard.finish(5333 * i, 7, 0, 1, stats);
		assert(guard.last_sound() == 1);
		assert(!guard.check(59000, 180000, 7, 6, 0, false, true, stats, true));
		guard.finish(59000, 7, 6, 1, stats);
		assert(guard.check(64000, 180000, 7, 7, 0, false, true, stats, true));
		assert(!guard.short_probe && guard.protect == 1);
		assert(!guard.check(184000, 60000, 7, 7, 0, false, true, stats, true));
		guard.finish(184000, 7, 7, 0, stats);
		for (unsigned i = 1; i <= 55; ++i) guard.finish(184000 + 5333 * i, 7, 0, 1, stats);
		assert(guard.check(484000, 180000, 7, 7, 0, false, true, stats, true));
		assert(guard.short_probe && guard.protect == 1);
		assert(guard.check(485499, 180000, 7, 7, 0, false, true, stats, true));
		assert(!guard.check(485500, 180000, 7, 7, 0, false, true, stats, true));
		guard.finish(485500, 7, 7, 0, stats);
		assert(!guard.last_sound());
		assert(!guard.check(491000, 180000, 7, 1, 0, false, true, stats, true));
		guard.finish(491000, 7, 1, 0, stats);
		guard.finish(496000, 7, 0, 1, stats);
		auto a = stats.read();
		assert(a[spent_us] == 121500 && a[returned_sound] == 0 && a[unsigned(ports) + interrupted] == 2);
		// A genuinely independent stream still gets its whole deadline.
		for (unsigned i = 1; i <= 10; ++i) guard.finish(1040000 + 5333 * i, 7, 0, 3, stats);
		assert(guard.check(1100000, 180000, 7, 2, 0, false, true, stats, true));
		assert(!guard.short_probe && guard.check(1159999, 120001, 7, 2, 0, false, false, stats, true));
		assert(!guard.check(1160000, 120000, 7, 0, 0, false, false, stats, true));
		guard.finish(1160000, 7, 0, 3, stats);
		assert(stats.read()[returned_sound] == 1);
	}
	{
		using namespace uwp_continuity;
		counters stats;
		writer_guard guard;
		auto warm = [&](us t)
		{
			assert(!guard.check(t, 175'000, 7, 0, 0, false, false, stats));
			guard.finish(t, 7, 0, 3, stats);
		};
		warm(10);
		warm(5343);
		// Only a later port is missing. Keep music and a written quiet
		// port intact while watching that writer, even after signal release.
		assert(guard.check(11'000, 174'000, 7, 2, 1, false, true, stats));
		assert(guard.check(100'000, 84'000, 7, 2, 1, false, false, stats));
		assert(!guard.check(112'000, 73'000, 7, 0, 1, false, false, stats));
		guard.finish(112'000, 7, 0, 3, stats);
		assert(guard.check(118'000, 78'000, 7, 7, 0, false, true, stats));
		assert(!guard.check(150'000, 26'000, 7, 7, 0, false, true, stats));
		guard.finish(150'000, 7, 7, 0, stats);
		warm(155'333);
		assert(!guard.check(161'000, 170'000, 7, 2, 0, false, true, stats));
		guard.finish(161'000, 7, 2, 1, stats);
		warm(166'333);
		const auto r = stats.read();
		assert(r[due_partial] == 2 && r[due_empty] == 1 && r[waited] == 2 && r[filled_partial] == 1);
		assert(r[returned_sound] == 1 && r[peak_us] == 101'000 && r[unsigned(ports) + stride + recovered] == 1);
		assert(r[unsigned(ports) + stride + interrupted] == 2 && r[lost_over_music] == 1);
		assert(stats.read()[peak_us] == 0 && stats.read()[waited] == 2);
		guard = {}; warm(200'000);
		assert(!guard.check(205'333, 180'000, 7, 2, 2, false, true, stats));
		guard.finish(205'333, 7, 2, 1, stats);
		assert(!guard.check(210'666, 180'000, 7, 1, 0, true, true, stats));
		guard.finish(210'666, 7, 1, 2, stats);
		assert(!guard.check(216'000, 26'000, 7, 2, 0, false, true, stats));
		guard.finish(216'000, 7, 2, 1, stats);
		warm(222'000);
		assert(!guard.check(227'333, 180'000, 7, 4, 0, false, false, stats));
		guard.finish(227'333, 7, 4, 3, stats);
		assert(guard.check(240'000, 180'000, 7, 2, 0, false, false, stats));
		assert(!guard.check(272'000, 180'000, 7, 2, 0, false, true, stats));
		guard.finish(272'000, 7, 0, 1, stats);
		assert(stats.read()[returned_sound] == 1); // A silent late write is not a sound rescue.
		guard = {};
		for (unsigned i = 0; i < 9; ++i) warm(300'000 + 5333 * i);
		assert(guard.check(350'000, 173'000, 7, 2, 0, false, false, stats));
		assert(guard.check(469'999, 53'000, 7, 2, 0, false, true, stats));
		assert(!guard.check(470'000, 53'000, 7, 2, 0, false, true, stats));
		guard.finish(470'000, 7, 2, 1, stats);
		assert(stats.read()[peak_us] == 120'000);

		// A movie restarts on the same port number while its former writer
		// is late. Keep the music history and don't credit a false rescue.
		guard = {};
		for (unsigned i = 0; i < 10; ++i) warm(500'000 + i * 5333);
		assert(guard.check(560'000, 180'000, 7, 2, 0, false, true, stats, true));
		guard.restart_ports(2);
		assert(guard.last_sound() == 1 && !guard.protect && !guard.lanes[1].complete);
		assert(!guard.check(560'500, 180'000, 7, 2, 0, false, true, stats, true));
		guard.finish(560'500, 7, 0, 3, stats);
		assert(stats.read()[returned_sound] == 1 && guard.lanes[1].complete == 1);

		output_meter meter;
		float pcm[480 * 8]{};
		const auto* data = reinterpret_cast<const std::uint8_t*>(pcm);
		for (unsigned i = 0; i < 3; ++i) meter.submitted<float>(data, 480, 8, 48000).publish(stats);
		assert(stats.nonquiet_us.load() == 0);
		pcm[7] = 0.5f;
		meter.submitted<float>(data, 480, 8, 48000).publish(stats);
		const auto out = stats.read();
		assert(out[device_quiet_us] == 39'000 && out[device_peak_us] == 30'000 && out[device_gaps] == 1);
		assert(stats.nonquiet_us.load() == 1'000);
		std::int16_t mono[48]{};
		mono[47] = 4;
		const auto measured = meter.submitted<std::int16_t>(reinterpret_cast<const std::uint8_t*>(mono), 48, 1, 48000);
		assert(!measured.quiet && measured.nonquiet == 1'000 && stats.nonquiet_us.load() == 1'000);
		measured.publish(stats);
		assert(stats.nonquiet_us.load() == 2'000);
	}
	{
		using namespace uwp_audio;
		assert(finite_sample(NAN) == 0.f && finite_sample(INFINITY) == 0.f && finite_sample(-0.25f) == -0.25f);
		assert(stereo_fold(0.7f, 0, 0, 0) == 0.7f);
		assert(std::abs(stereo_fold(0, 1, 0, 0) - 0.70710678f) < 1e-6f);
		assert(stereo_fold(0, 0, 1, 0) == 0.5f && stereo_fold(0, 0, 0, -1) == -0.5f);
		assert(stereo_fold(0.9f, 1, 1, 0) == 1.f && stereo_fold(-0.9f, -1, 0, -1) == -1.f);
		assert(stereo_fold(0.3f, 0, 1, -1) == 0.3f);
		static_assert(speaker_mask(1) == 0 && speaker_mask(2) == 0 && speaker_mask(3) == 11 &&
			speaker_mask(4) == 51 && speaker_mask(5) == 59 && speaker_mask(6) == 0x60f && speaker_mask(8) == 0x63f);
		float quad[]{1, 2, 4, 5, 3, 6, 7, 9, 10, 8};
		order_quad_lfe(quad, 2);
		for (unsigned i = 0; i < 10; ++i) assert(quad[i] == i + 1.f);
	}
	float samples[512]{};
	assert(uwp_audio::quiet_mix(samples, 512));
	samples[511] = -0.25f;
	assert(!uwp_audio::quiet_mix(samples, 512));
	samples[511] = 0.00001f;
	assert(uwp_audio::quiet_mix(samples, 512));
	samples[0] = 0.001f;
	assert(!uwp_audio::quiet_mix(samples, 512));
	using namespace uwp_audio;
	float marks[16]{};
	assert(!slot_written(marks, 16, 8, false));
	assert(slot_written(marks, 16, 8, true));
	marks[15] = marks[9] = -0.f;
	assert(!slot_written(marks, 16, 8, true) && !slot_written(marks, 16, 2, true));
	marks[9] = 0.2f;
	assert(slot_written(marks, 16, 8, true) && !slot_written(marks, 16, 2, true));
	marks[15] = -0.1f;
	assert(slot_written(marks, 16, 2, false));
	assert(!slot_written(marks, 1, 8, true) && !slot_written(marks, 16, 0, true));
	run_length quiet;
	std::atomic<u32_t> peak{};
	for (int i = 0; i < 5; ++i) quiet.record(true, peak);
	assert(peak.exchange(0) == 5);
	quiet.record(true, peak);
	quiet.record(false, peak);
	quiet.record(true, peak);
	assert(peak == 6 && quiet.length == 1);
	// Only the left channel was written. The right channel markers are
	// still negative zero, even though there is real audio between them.
	std::array<float, 2048> guest{};
	for (unsigned i = 1; i < 512; i += 102) guest[i] = -0.f;
	assert(!unmarked_samples(guest.data(), 512));
	guest[300] = -0.125f;
	assert(unmarked_samples(guest.data(), 512));
	guest[300] = 0.f;
	guest[1026] = 0.25f;
	assert(!unmarked_samples(guest.data(), 512));
	assert(unmarked_samples(guest.data(), 2048));
	for (const float start : {0.f, 1.f})
	{
		float gain = start;
		const float target = 1.f - start;
		const float step = gain_step(gain, target);
		for (unsigned i = 0; i < 625; ++i)
		{
			const float next = next_gain(gain, target, step);
			assert(next >= 0.f && next <= 1.f && std::abs(next - gain) <= .00161f);
			if (i == 311) assert(std::abs(next - .5f) < .0001f);
			gain = next;
		}
		assert(gain == target);
	}
	assert(!front_written(6, false, [](unsigned) { return true; }));
	assert(front_written(6, true, [](unsigned i) { return i == 5; }));
	assert(!front_written(6, true, [](unsigned) { return false; }));
	constexpr unsigned block = 5333;
	static_assert(partial_deadline(block, 50'000) == 7999);
	static_assert(partial_deadline(block, 9000) == block);
	std::printf("Partial port deadline %u -> %llu us\n", block * 4, (unsigned long long) partial_deadline(block, 50'000));
	for (unsigned us : {0u, 50'000u, 75'000u, 95'000u, 121'200u, 200'000u})
	{
		const auto a = missing(34, us), b = missing(default_ms, us);
		assert(b <= a);
		if (us <= 95'000) assert(!b);
		if (us == 121'200) assert(b > 0 && b * 3 < a);
		std::printf("Producer stopped for %.1f ms: %.2f -> %.2f ms of missing output\n", us / 1000., a / 48., b / 48.);
	}
	slot_pool pool;
	for (unsigned i = 0; i < slot_pool::count; ++i) assert(pool.claim() == i);
	assert(pool.claim() == slot_pool::count);
	slot_pool::release(&pool.taken[2]);
	assert(pool.claim() == 2);
	pool.reset();
	assert(pool.claim() == 0);
	stats monitor;
	monitor.output(480, 480, 48000);
	monitor.output(480, 120, 48000);
	assert(monitor.short_callbacks == 1 && monitor.requested_us == 20000 && monitor.missing_us == 7500);
	for (unsigned n : {2u, 6u, 8u})
	{
		test_edges<float>(n);
		test_edges<std::int16_t>(n);
	}
}
