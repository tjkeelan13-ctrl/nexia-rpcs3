#pragma once
#include "uwp_lbp_online.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cmath>

namespace uwp_recovery
{
	enum class mode { lbp, all, off };
	inline std::atomic<mode> selected{mode::lbp};
	inline constexpr const char* label(mode value)
	{
		return value == mode::all ? "All games" : value == mode::off ? "Off" : "LittleBigPlanet";
	}
	inline constexpr mode parse(std::string_view text)
	{
		return text == label(mode::off) ? mode::off : text == label(mode::all) ? mode::all : mode::lbp;
	}
	inline bool enabled(mode value, std::string_view id, std::string_view title,
		bool buffered, bool manual_stretch, std::uint64_t base_us)
	{
		if (!buffered || manual_stretch || base_us < 75'000 || id.empty()) return false;
		return value == mode::all || (value == mode::lbp && uwp_lbp::supported(id, title));
	}

	using us = std::uint64_t;
	constexpr us capacity(us base) { return std::max<us>(base, 150'000); }
	// Only use the extra 30 ms after a real device shortage at the
	// ordinary high target. Reserve the space before opening the stream.
	constexpr us emergency_capacity(us base) { return std::max<us>(base, 180'000); }

	// The Windows scheduler rounds a short sleep up to a tick. Leave
	// part of the last tick for a timed hardware wait, and always use
	// the original deadline on spurious wakes. The callback never waits.
	struct mixer_wait
	{
		us park{}, tail{};
	};

	inline constexpr mixer_wait plan_wait(us left, us margin, bool hardware)
	{
		if (left <= margin) return {};
		if (!hardware) return {left - margin, 0};
		const us tail = std::min<us>(left - margin, 650);
		return {left - margin - tail, tail};
	}

	// Re-read time after the OS wait. Keep hardware residency bounded
	// even if the CPU keeps returning from its monitor immediately.
	template<typename Clock, typename Park, typename Monitor>
	inline us wait_until(us deadline, us margin, bool hardware, Clock now, Park park, Monitor monitor)
	{
		us current = now();
		if (current >= deadline) return current - deadline;
		const auto plan = plan_wait(deadline - current, margin, hardware);
		if (plan.park)
		{
			park(plan.park);
			current = now();
		}
		const us start = current;
		for (unsigned n = 0; n < 4 && current - start < plan.tail && current < deadline && deadline - current > margin; ++n)
		{
			monitor(std::min(plan.tail - (current - start), deadline - current));
			current = now();
		}
		return current > deadline ? current - deadline : 0;
	}

	// Per mixer, with no additional work on XAudio callbacks. The reserve
	// grows after an underrun or a long interruption. Restore the base on boot.
	struct reserve
	{
		us target = 0, baseline = 0, last_change = 0;
		float smoothed = 1.f;
		bool cold = true, recovering = false;

		void restart(us base, us missing, bool fresh)
		{
			if (fresh || !target) target = base;
			baseline = missing;
			last_change = 0;
			cold = true;
			recovering = false;
		}

		float update(us timestamp, us queued, us missing, float current, us elapsed = 0)
		{
			if (missing >= baseline && missing - baseline >= 8'000)
			{
				target = target >= 150'000 ? emergency_capacity(target) : capacity(target);
				baseline = missing;
			}
			else if (elapsed >= 30'000 && target < capacity(target))
			{
				target = capacity(target);
				baseline = missing;
			}
			if (!target || (last_change && timestamp - last_change < 5'000)) return current;

			// Respond before the next long frame can drain the reserve.
			// Ignore the normal 18 ms SoundTouch batch ripple. Restore
			// tempo more gently than we slow down after a stall.
			last_change = timestamp;
			const float fill = static_cast<float>(queued) / static_cast<float>(target);
			// Filter normal SoundTouch batch boundaries. React immediately to
			// a drained queue, and use separate entry and exit thresholds.
			smoothed = cold || fill < 0.50f ? fill : smoothed + (fill - smoothed) * 0.25f;
			cold = false;
			if (smoothed < 0.80f) recovering = true;
			if (smoothed >= 0.94f) recovering = false;
			const float goal = recovering ? std::clamp(1.f + (smoothed - 0.94f) * 0.28f, 0.88f, 1.f) : 1.f;
			if (goal != 1.f && std::abs(goal - current) < 0.009f) return current;
			if (current == goal) return current;
			return std::clamp(goal, current - 0.02f, current + 0.01f);
		}
	};

	// Recover missed mixer time gradually, only as long as real blocks
	// arrive and the output queue has space. Each advance still corresponds
	// to one guest period. Repeated tag polls must not change the deadline.
	struct block_clock
	{
		us due{}, previous{}, interval{}, debt{}, recovery_step{}, skipped{};

		// Repay only time actually borrowed from the output queue. Never
		// build up a backlog through a sustained gap that fed silence.
		void borrowed(us nominal, bool covered)
		{
			skipped = covered ? std::min(skipped + nominal, 18 * nominal) : 0;
		}

		us period(us last, us nominal, us queued, us target, bool supplied = true)
		{
			if (interval && last == previous) return interval;
			const us shortfall = queued < target ? target - queued : 0;
			const us excess = queued > target ? queued - target : 0;
			const us late = due && last > due ? last - due : 0;
			const us early = due > last ? std::min(due - last, nominal / 12) : 0;
			if (shortfall <= nominal * 2) skipped = 0;
			// Do not accumulate time from an empty stream or a full queue.
			const bool refill = supplied && shortfall > nominal * 2;
			debt = refill ? std::min(nominal * 18, debt + std::min(late, nominal * 18)) : 0;
			const us trim = supplied ? std::min(nominal / 20, shortfall / 100) : 0;
			const us adjust = refill ? std::min(debt, nominal / 6 - trim) :
				(supplied ? std::min(late, nominal / 12) : 0);
			recovery_step = refill ? adjust : 0;
			debt -= recovery_step;
			interval = nominal + std::min(nominal / 5, excess / 25) + early - trim - adjust;
			previous = last;
			due = last + interval;
			return interval;
		}

		// A second stall can drain the reserve while repaying the first one.
		// Only shorten fully written blocks, at most one extra sixth of a
		// period, and stop well before reaching the target. Polls are pure.
		us ready_period(us nominal, us queued, us target) const
		{
			if (queued >= target * 3 / 4) return interval;
			return interval - std::min(debt + skipped, nominal / 6);
		}

		void accept(us scheduled)
		{
			if (scheduled >= interval) return;
			const us extra = std::min(debt + skipped, interval - scheduled);
			const us from_late = std::min(debt, extra);
			debt -= from_late;
			skipped -= extra - from_late;
			due -= extra;
			recovery_step += extra;
			interval -= extra;
		}
	};

	// A previously silent port may stay silent. Once *any* audio is back,
	// a completely empty block gets its normal grace period again.
	inline constexpr unsigned after_mix(unsigned expected, unsigned active)
	{
		return active ? std::min(expected, active - 1) : 0;
	}

	// A count of silent ports cannot distinguish a quiet effects channel
	// from a newly late voice channel. Only protect ports written in the
	// preceding period, and only when the usual policy would give up.
	struct stream_grace
	{
		unsigned last_written{}, waiting{};
		unsigned empty_run{}, cooldown{}, consecutive_misses{};
		unsigned guarded{}, guard_cooldown{};
		unsigned responsive{}, successes{}, lifetime{};
		bool exhausted{}, advanced{};
		us extension{};
		unsigned extended{};

		bool defer(unsigned missing, us age, us period, us queued, bool signal_pending = false,
			bool all_missing = false, unsigned ahead = 0, bool pressure = false)
		{
			const unsigned late = missing & last_written;
			if (!late || queued < 50'000) return false;
			// If the writer is already ahead of the reader, the current
			// hole may be intentional. Never delay a nearly full ring.
			if (pressure || (late & ahead))
			{
				advanced = true;
				return false;
			}
			// A graphics stall is not evidence that audio will arrive. In
			// particular, a producer can need the *next* MIX event. Allow
			// more time only for the same returning stream, with another
			// stream active and enough reserve. Misses revoke that credit.
			if (cooldown) return false;
			const bool repeat = !all_missing && late == responsive && queued >= 100'000;
			const us extra = all_missing ? period * 3 / 4 : period / 2 + (repeat ? successes * period : 0);
			if (signal_pending && !guard_cooldown && queued >= 65'000 + period && age < period + extra)
			{
				guarded |= late;
				if (age > period) extension = age - period;
				if (extension >= 1'000) extended |= late;
			}
			else if (age >= period + 1'000) return false;
			waiting |= late;
			return true;
		}

		struct result
		{
			bool attempted, recovered, guarded, rescued;
			bool extended, returned, advanced;
			us extension;
		};
		result finish(unsigned written)
		{
			const result r{waiting != 0, (waiting & written) != 0, guarded != 0, (guarded & written) != 0,
				extended != 0, (extended & written) != 0, advanced, extension};
			advanced = false;
			extension = 0;
			extended = 0;
			// Require an observed late return, not a timely slot or an
			// unrelated channel. A new port starts with one success.
			if (r.rescued && !r.advanced && (guarded & written) == guarded)
			{
				successes = responsive == guarded ? std::min(successes + 1, 3u) : 1u;
				responsive = guarded;
				lifetime = 256;
			}
			else if (lifetime)
			{
				--lifetime;
				if (!lifetime || (written & responsive) != responsive || r.advanced || (waiting & responsive))
					responsive = successes = lifetime = 0;
			}
			if (guarded) guard_cooldown = 16;
			else if (guard_cooldown) --guard_cooldown;
			guarded = 0;
			if (cooldown) --cooldown;
			if (r.recovered) consecutive_misses = 0;
			else if (r.attempted)
			{
				cooldown = 32u << consecutive_misses;
				consecutive_misses = std::min(3u, consecutive_misses + 1);
			}
			if (written)
			{
				empty_run = 0;
				exhausted = false;
			}
			last_written = written;
			waiting = 0;
			return r;
		}

		// Advance the game and notify its producers even when a block is
		// missing. Use more of an already full reserve in a burst, but
		// never bridge sustained silence or a low queue indefinitely.
		// Explicitly written silence always goes through the normal mix.
		bool bridge(us queued, us period)
		{
			// At 48 kHz, 18 blocks cover 96 ms. Preserve 50 ms for the
			// device and SoundTouch. Once exhausted, keep real-time output
			// until data returns, even if the queue happens to rise again.
			if (empty_run < 18) ++empty_run;
			else exhausted = true;
			if (queued < 50'000 + period) exhausted = true;
			return !exhausted;
		}
	};
}
