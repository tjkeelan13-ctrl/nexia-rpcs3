#pragma once
#include "uwp_lbp_online.h"
#include "uwp_protected_park.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cmath>

namespace uwp_recovery
{
	enum class mode { lbp, all, off };
	inline std::atomic<mode> selected{mode::all};
	inline constexpr const char* label(mode value)
	{
		return value == mode::all ? "All games" : value == mode::off ? "Off" : "LBP only";
	}
	inline constexpr mode parse(std::string_view text)
	{
		// Migrate the previous default (including its saved label) to all games.
		// Keep a separately named compatibility fallback and honor explicit Off.
		return text == label(mode::off) ? mode::off : text == label(mode::lbp) ? mode::lbp : mode::all;
	}
	inline bool enabled(mode value, std::string_view id, std::string_view title,
		bool buffered, bool manual_stretch, std::uint64_t base_us)
	{
		if (!buffered || base_us < 75'000 || id.empty()) return false;
		if (uwp_lbp::supported(id, title)) return value != mode::off;
		return value == mode::all && !manual_stretch;
	}

	// A saved per-game stretch setting must not defeat a fixed-rate launch.
	// Other titles keep their manual settings outside the recovery path.
	inline bool fixed_rate(bool recovery, std::string_view id, std::string_view title)
	{
		return recovery || uwp_lbp::supported(id, title);
	}

	using us = std::uint64_t;
	enum mixer_metric : unsigned { priority_waits, priority_late, priority_errors, covered_multi };
	inline std::array<std::atomic<std::uint32_t>, 4> mixer_detail{};
	inline std::array<std::uint32_t, 4> take_mixer_detail()
	{
		std::array<std::uint32_t, 4> out{};
		for (unsigned i = 0; i < out.size(); ++i)
			if (mixer_detail[i].load(std::memory_order_relaxed))
				out[i] = mixer_detail[i].exchange(0, std::memory_order_relaxed);
		return out;
	}

	// Allocate once. Adjust the *playable* target without resizing a
	// live device buffer or discarding samples when latency comes down.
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


	// A late OS wake can drain a short output queue faster than the game
	// can refill it. Use timed CPU waits for a short recovery window only.
	// Never poll the device callback, spin indefinitely, or move a deadline
	// after a spurious wake. The normal park remains the fallback.
	struct mixer_wake
	{
		us protect_until{}, park_until{};
		us hazard{}, hazard_until{};
		us next_preventive{};

		// After a late wake, a single ordinary sleep used to drop straight
		// back into up to 250 ms of whole-period CPU monitoring. In MK9
		// the slowest wakes still occurred on unprotected sleeps even
		// with 150 ms buffered. Recognize that cycle on this port group
		// only. The extra protection ends on time even if a protected
		// wake is late. No hold, notification or sample deadline moves.
		struct regular_guard
		{
			unsigned ports{};
			us previous{}, until{};
			static constexpr us duration = 1'500'000;

			void observe(us now, us slip, unsigned active, uwp_protected_park::path path)
			{
				if (!active || path != uwp_protected_park::path::ordinary || slip < 2'000) return;
				if (ports == active && now < until && until - now <= duration) return;
				if (ports == active && previous && now >= previous && now - previous < 1'000'000)
				{
					until = now + duration;
					previous = 0;
				}
				else
				{
					ports = active;
					previous = now;
					until = 0;
				}
			}

			bool use(us deadline, us depth, unsigned active) const
			{
				return active && active == ports && depth >= 65'000 && deadline < until &&
					until - deadline <= duration;
			}
		} regular{};
		uwp_protected_park::path last_wait{};
		bool priority_failed{};
		bool urgent(us now, us queued) const
		{
			return queued < 35'000 || (now < protect_until && protect_until - now <= 250'000);
		}
		void observe(us now, us slip, bool low_reserve = false)
		{
			if (slip < 2'000) return;
			if (slip >= 10'000)
			{
				hazard = std::min<us>(100'000, now < hazard_until ? std::max(hazard, slip) : slip);
				hazard_until = now + 500'000;
			}
			// Repeated misses despite monitor protection can mean runnable
			// workers are competing for the same time slice as the mixer.
			if ((now < protect_until && protect_until - now <= 250'000) || (slip >= 10'000 && low_reserve))
				park_until = now + 250'000;
			protect_until = now + 250'000;
		}

		us recent_hazard(us now) const
		{
			return now < hazard_until && hazard_until - now <= 500'000 ? hazard : 0;
		}

		// An event-driven writer may need the next MIX. For half a
		// second after a long wake, leave room for one more such delay
		// above the writer guard's two callbacks and a block. A changing
		// tag or another supplied port retains its full opportunity.
		us event_deadline(us now, us queued, unsigned active, unsigned missing) const
		{
			const auto delay = recent_hazard(now);
			if (!active || active != missing || !delay) return 0;
			const auto reserve = delay + 26'000;
			return queued > reserve ? now + queued - reserve : now;
		}

		// A protected monitor can keep a logical CPU occupied for the
		// entire period. On repeated overruns relinquish it for the bulk
		// of the wait, at one higher scheduler priority on return. Leave
		// writer probes and short waits alone. Always restore before the
		// next tag read, MIX, callback, pause or abort check.
		template<typename Priority, typename Clock, typename Park, typename Monitor>
		us scheduled_wait(us deadline, us margin, bool hardware, bool protect,
			Priority priority, Clock now, Park park, Monitor monitor, bool preventive = false)
		{
			using uwp_protected_park::path;
			last_wait = margin ? path::ordinary : path::probe;
			if (margin && !priority_failed && (preventive || (protect && park_until)))
			{
				const us current = now();
				const bool reactive = protect && current < park_until && park_until - current <= 250'000;
				if ((reactive || (preventive && current >= next_preventive)) &&
					deadline > current && deadline - current > margin + 1'650)
				{
					struct restore
					{
						Priority& set;
						bool& failed;
						~restore()
						{
							if (!set(false))
							{
								failed = true;
								mixer_detail[priority_errors].fetch_add(1, std::memory_order_relaxed);
							}
						}
					};
					const auto raise = [&]
					{
						if (priority(true)) return true;
						priority_failed = true;
						mixer_detail[priority_errors].fetch_add(1, std::memory_order_relaxed);
						return false;
					};
					if (!reactive)
					{
						// Protect only the blocking sleep. Return to normal
						// before the hardware tail, even on an early signal.
						// Bound repeated promotions on spurious wakes.
						return wait_until(deadline, margin, hardware, now, [&](us delay)
						{
							if (delay < 1'000 || !raise()) return park(delay);
							restore guard{priority, priority_failed};
							next_preventive = current + 2'500;
							last_wait = path::preventive;
							park(delay);
						}, monitor);
					}
					if (raise())
					{
						restore guard{priority, priority_failed};
						last_wait = path::reactive;
						const us slip = wait_until(deadline, margin, hardware, now, park, monitor);
						mixer_detail[priority_waits].fetch_add(1, std::memory_order_relaxed);
						if (slip >= 2'000) mixer_detail[priority_late].fetch_add(1, std::memory_order_relaxed);
						return slip;
					}
				}
			}
			return wait(deadline, margin, hardware, protect, now, park, monitor);
		}

		template<typename Clock, typename Park, typename Monitor>
		static us wait(us deadline, us margin, bool hardware, bool protect, Clock now, Park park, Monitor monitor)
		{
			if (hardware && protect)
			{
				us current = now();
				for (unsigned i = 0; i < 12 && current < deadline && deadline - current > margin; ++i)
				{
					const us part = std::min<us>(500, deadline - current - margin);
					monitor(part);
					const us next = now();
					// Disabled or ineffective hardware monitor. Fall back
					// rather than scheduling repeated zero-duration waits.
					if (next <= current || next - current < part / 8) break;
					current = next;
				}
			}
			return wait_until(deadline, margin, hardware, now, park, monitor);
		}
	};

	// A consumed, unfilled slot or rejected notification cannot be
	// recovered by issuing the following MIX notifications in a burst.
	// Forgive that debt only while there is enough audio to coast. Keep
	// the fractional clock and retain normal recovery on a shallow ring.
	inline bool pace_consumer(bool polling, bool full, bool missing, bool ahead, us queued,
		bool lbp2_outage = false)
	{
		// During a confirmed LBP2 queue stall, turn lateness into
		// bounded refill debt even below 65 ms. Otherwise the instant
		// the pressure flag clears the old clock can issue half-period
		// MIX notifications to the consumer that just fell behind.
		if (!polling && full && lbp2_outage && !ahead && queued >= 47'000) return true;
		return !polling && (full || (missing && !ahead)) && queued >= 65'000;
	}

	// Measure the actual drained queue, including successive stalls that
	// arrive before it refills. Timely audio on a quiet port still counts.
	struct reserve
	{
		// With no open ports, leave real PCM intact and let excess depth
		// drain. Preserve the base reserve and continue guest notifications.
		static constexpr bool idle_silence(us depth, us base, us period)
		{
			return !base || !period || depth <= base || depth - base < period;
		}

		us target = 0, baseline = 0;
		us floor{}, crest{}, shortfall{}, relax_at{};
		us gap{}, gap_until{}, wake{}, wake_until{}, run{};

		// Device scheduling and a stopped guest writer are independent.
		// Remember both peaks for five seconds so that a mixer interruption
		// immediately followed by empty slots has room for both. Only charge
		// once per advance, even when the mixer polls the same slot.
		void track(us now, us block, bool empty)
		{
			if (!empty) { run = 0; return; }
			run = std::min(emergency_capacity(floor), run + block);
			if (run < 2 * block) return;
			gap = now < gap_until ? std::max(gap, run) : run;
			gap_until = relax_at = now + 5'000'000;
		}

		void restart(us base, us missing, bool fresh, us preserved = UINT64_MAX)
		{
			if (fresh || !target || floor != base) target = base;
			floor = base;
			// Resuming an existing stream skips priming. The unfilled
			// part of its target was never played and is not an outage.
			crest = (std::min)(target, preserved);
			shortfall = relax_at = run = 0;
			gap = gap_until = wake = wake_until = 0;
			baseline = missing;
		}

		void observe(us timestamp, us queued, us missing, us elapsed, bool first_game = false)
		{
			const us loss = missing >= baseline ? missing - baseline : 0;
			baseline = missing;
			const us ceiling = emergency_capacity(floor);
			// One outage may span several device callbacks and tag polls.
			// Charge each missed sample only once. Discard the old deficit
			// as soon as the device has a usable reserve again.
			if (loss) shortfall = std::min(ceiling, shortfall + std::min(ceiling, loss));
			else if (queued >= 50'000) shortfall = 0;
			crest = std::min(target, std::max(crest, queued));
			const us drained = crest - std::min(queued, crest) + shortfall;
			if (elapsed >= 30'000)
			{
				wake = std::min(ceiling, timestamp < wake_until ? std::max(wake, elapsed) : elapsed);
				wake_until = timestamp + 5'000'000;
			}
			const us combined = timestamp < wake_until && timestamp < gap_until ? wake + gap : 0;
			// A run longer than four blocks eats into the user's normal
			// reserve. Recover that depth plus the measured run and half
			// a run for an overlapping interruption (bounded below).
			const us buffer = timestamp < gap_until && gap >= 20'000 ? floor + gap + gap / 2 : 0;
			const us interruption = std::max({combined, drained, std::min(ceiling, elapsed), loss ? floor + shortfall : us{}});
			// Keep 50 ms scheduling margin. Round the target to whole ms.
			const us need = std::min(ceiling, (std::max(buffer, interruption + 50'000) + 999) / 1000 * 1000);
			// Don't shed reserve while repeated dips are still using the
			// faster refill path. The next one may overlap a second stall.
			// LBP1 can sustain a healthy 80-95 ms queue after a loading
			// stall but never reach 75% of a 180 ms emergency target.
			// After a clean interval, measure recovery against the user's
			// normal depth. Any new loss or writer gap still re-arms it.
			const bool steady = first_game && floor == 100'000 && target > floor &&
				!loss && !shortfall && !run && timestamp >= wake_until && timestamp >= gap_until;
			const us threshold = steady ? 65'000 : target * 3 / 4;
			if (!relax_at || need + 5'000 >= target || queued < threshold || elapsed >= 10'000)
				relax_at = timestamp + 5'000'000;
			if (need > target)
			{
				target = need;
			}
			else if (target > floor && timestamp >= relax_at)
			{
				// Ease back toward the user's setting by 4 ms per second.
				target = std::max(floor, target - 1000);
				relax_at = timestamp + 250'000;
			}
		}


	};

	// A full MIX queue deliberately drops catch-up time. That can turn
	// one stalled consumer into a permanently shallow output ring. Retain
	// only actual time shed by that path. After a full run of supplied
	// successors, recover at most 1/24 of a period per *commit*.
	struct event_refill
	{
		us deferred{};
		unsigned stable{};

		static constexpr us limit = 48'000;
		bool fits(us tick, unsigned blocks = 1) const
		{
			return tick && blocks && deferred < limit && tick <= (limit - deferred) / blocks;
		}

		void defer(us lost)
		{
			deferred = std::min(limit, deferred + std::min(lost, limit));
			stable = 0;
		}

		us commit(bool ready, us queued, us base, us tick)
		{
			if (!deferred) return 0;
			if (!tick || base <= tick || queued >= base - tick)
			{
				*this = {};
				return 0;
			}
			stable = ready ? std::min(stable + 1, 8u) : 0;
			if (stable < 8) return 0;
			const auto refund = std::min({deferred, tick / 24, base - tick - queued});
			deferred -= refund;
			uwp_protected_park::audio_detail.refund_us.fetch_add(static_cast<std::uint32_t>(refund), std::memory_order_relaxed);
			return refund;
		}
	};

	// Some LBP writers supply one slot per notification. Even when
	// every current slot is complete they may never have *all* next
	// slots ready. An unpaid gap would otherwise leave the output
	// shallow and disable protection for the next load indefinitely.
	struct steady_refill
	{
		unsigned consecutive{}, mask{}, supplied_run{};
		bool event{};
		us wrapped_step{};

		// BCUS98372 can fill the back of the ring on every MIX. Do not
		// hold such a writer, but distinguish a fully supplied group
		// from a writer wrapping past a hole. The fast refund still
		// refuses either case. Only existing debt can use the slow path.
		static bool supplied_wrap(bool lbp2, bool wrapping, unsigned active, unsigned ahead, us hazard)
		{
			return lbp2 && wrapping && active && (active & (active - 1)) &&
				(ahead & active) == active && !hazard;
		}

		// The media clock normally forbids any catch-up at wrap. Pass
		// through only the previous commit's small correction, never
		// unrelated lateness. Repeated scans of the same slot are pure.
		us period(us proposed, us last, us due, us tick, unsigned active, bool supplied) const
		{
			if (!wrapped_step || !supplied || active != mask || proposed != tick || due <= last)
				return proposed;
			return (std::min)(proposed, (std::max)(due - last, tick - (std::min)(tick / 24, wrapped_step)));
		}

		us commit(unsigned active, bool driven, bool ready, us queued, us ceiling, us tick, us& owed,
			bool supplied = false, bool accelerate = false)
		{
			wrapped_step = 0;
			if (event != driven || mask != active)
			{
				mask = active;
				event = driven;
				supplied_run = 0;
				consecutive = 0;
			}
			if (!active || !(active & (active - 1)) || !ready || !owed || !tick || ceiling <= tick)
			{
				consecutive = 0;
				supplied_run = 0;
				return 0;
			}
			// Match the MIX refill's pre-commit limit. Polling's
			// horizon already refers to pre-commit depth. Once back at
			// the limit, retire any residual credit from callback phase.
			const auto target = driven ? ceiling - tick : ceiling;
			if (queued >= target)
			{
				owed = 0;
				consecutive = 0;
				supplied_run = 0;
				return 0;
			}
			// A full eight-slot ring can keep the normal 1/24 recovery
			// permanently disabled. After two rings with every successor
			// present and no pressure, use its rate below 85 ms. Limit
			// the step at the threshold and repay actual borrowed time.
			supplied_run = driven && supplied && accelerate ?
				(std::min)(16u, supplied_run + 1) : 0;
			consecutive = (std::min)(consecutive + 1, 16u);
			if (consecutive < 16) return 0;
			const us limit = supplied_run == 16 && queued < 85'000 ?
				(std::min)(tick / 24, 85'000 - queued) : tick / 96;
			const us step = (std::min)({owed, limit, target - queued});
			owed -= step;
			if (driven && supplied) wrapped_step = step;
			uwp_protected_park::audio_detail.steady_us.fetch_add(static_cast<std::uint32_t>(step), std::memory_order_relaxed);
			return step;
		}
	};

	// A long MIX stall can lose more queue time than the ordinary
	// 48 ms refill budget. LBP2 stayed near 49 ms for minutes after a
	// 90 ms wake. Remember the actual healthy depth before the loss.
	// Never raise a shallow stream that has not demonstrated that depth.
	struct mix_reserve
	{
		unsigned ports{}, stable{}, remaining{};
		us crest{}, target{}, budget{};

		us commit(unsigned active, bool ready, bool outage, bool ordinary, us depth, us base, us tick)
		{
			if (ports != active || !active || !(active & (active - 1)) || !tick || base <= tick)
			{
				*this = {};
				ports = active;
				return 0;
			}

			// The normal refill and notification clock have priority. Do
			// not pay for the same missing time twice. A new shortfall
			// requires a fresh run of observed healthy pre-commit depths.
			const us ceiling = (std::min)(base - tick, us{95'000});
			if (outage && crest >= 65'000 && !remaining)
			{
				target = (std::min)(crest, ceiling);
				crest = 0;
				budget = 8 * tick;
				remaining = 1880; // Ten seconds at 48 kHz.
			}
			if (outage || ordinary || !ready)
			{
				stable = 0;
				if (remaining) --remaining;
				return 0;
			}
			stable = (std::min)(stable + 1, 16u);
			if (!remaining)
			{
				if (stable == 16) crest = (std::min)(ceiling, (std::max)(crest, depth));
				return 0;
			}
			--remaining;
			if (stable < 16) return 0;
			target = (std::min)(target, ceiling);
			if (depth >= target || !budget)
			{
				remaining = 0;
				crest = 0;
				return 0;
			}
			const us step = (std::min)({tick / 96, budget, target - depth});
			budget -= step;
			return step;
		}
	};

	struct pressure_results
	{
		// Keep each probe and its outcome in the same telemetry window.
		std::atomic<us> pair{};
		void record(bool returned)
		{
			pair.fetch_add(1 + (us{returned} << 32), std::memory_order_relaxed);
		}
		unsigned snapshot(bool consume)
		{
			const auto both = consume ? pair.exchange(0, std::memory_order_relaxed) : pair.load(std::memory_order_relaxed);
			return (std::min)(65535u, static_cast<unsigned>(both)) |
				((std::min)(65535u, static_cast<unsigned>(both >> 32)) << 16);
		}
	};
	inline pressure_results pressure34;

	// Waiting on the first missing slot can itself stall an index-driven
	// group or delay its next MIX. A typical ~62 ms queue is just under
	// the old 65 ms polling threshold. A 40 ms wait there spends almost
	// all of the audio that could have covered a late ring of writes.
	struct group_guard
	{
		unsigned ports{}, stable{}, recent{};
		us until{}, ordinary_until{};
		bool driven{};
		unsigned watched{}, cooldown{};
		us pressure_end{};
		unsigned failed_holds{}, fail_window{};

		// After a rejected MIX the queue remains marked busy for eight
		// commits. A subsequent accepted event can already be producing
		// sound. Allow 2 ms from the first check or scheduled deadline,
		// whichever is earlier. A retry cannot extend it or switch writers.
		us pressure_limit(us now, us due, us queued, unsigned active, unsigned missing, unsigned audible,
			unsigned ahead, unsigned pressure, bool delivered, bool unsafe)
		{
			const auto late = missing & audible & active;
			if (!pressure || pressure >= 8 || !delivered || unsafe || cooldown || !driven ||
				active != ports || stable < 8 || !late || (ahead & missing) || queued < 65'000 ||
				(now >= due && now - due >= 2'000) || until)
				return 0;
			if (!pressure_end)
			{
				watched = late;
				pressure_end = (std::min)(now, due) + 2'000;
			}
			return (watched & late) && now < pressure_end ? pressure_end : 0;
		}

		// Reserve three callbacks and up to eight periods. Give a late
		// writer one period to finish if the full reserve is unavailable,
		// two at most. A tighter deadline always wins, including on retry.
		us limit(us now, us queued, us tick, unsigned active, unsigned missing,
			bool events, bool unsafe, us existing, bool ring_retry = false)
		{
			if (ordinary_until && (!ring_retry || unsafe || missing != active || queued < 40'000))
				until = (std::min)(until, ordinary_until);
			if (active != ports || missing != active || driven != events || stable < 8 ||
				unsafe || !tick || queued <= 32'000)
				return ordinary_until && (!existing || until < existing) ? until : existing;
			const us reserve = 32'000 + 8 * tick;
			const us budget = queued > reserve ? (std::clamp)(queued - reserve, tick, 2 * tick) : tick;
			us end = now + (std::min)(queued - 32'000, budget);
			// On the first empty slot after a confirmed LBP2 ring loss
			// and a healthy recovery, give the writer up to two periods.
			// Never stack with a pending dependency or another deadline.
			if (!until && !existing && events && ring_retry && queued >= 40'000 + 2 * tick)
			{
				// After two failed whole-group holds and an exact
				// eight-slot return through a rejected MIX, the writer
				// may need the next notification. Keep the pressure
				// probe's 2 ms recheck instead of spending two ticks.
				if (failed_holds == 2 || budget < 2 * tick)
				{
					ordinary_until = end;
					end = now + (failed_holds == 2 ? (std::min)(tick, us{2'000}) : 2 * tick);
				}
			}
			if (!until && (!existing || existing > end)) until = end;
			if (until && existing && existing < until) until = existing;
			return until ? until : existing;
		}

		bool finish(unsigned active, unsigned missing, unsigned sound, bool events, bool held)
		{
			if (!active || !(active & (active - 1))) { *this = {}; return false; }
			if (ports != active || driven != events)
			{
				*this = {};
				ports = active;
				driven = events;
			}
			if (cooldown) --cooldown;
			if (watched)
			{
				const bool returned = (watched & sound & ~missing) != 0;
				pressure34.record(returned);
				cooldown = returned ? 8 : 32;
				watched = 0;
				pressure_end = 0;
			}
			const bool capped = until && held;
			if (fail_window && !--fail_window) failed_holds = 0;
			if (capped)
			{
				if (events && missing == active && !sound)
				{
					failed_holds = (std::min)(2u, failed_holds + 1);
					fail_window = 5625; // Same 30 s horizon as the ring return.
				}
				else failed_holds = fail_window = 0;
				uwp_protected_park::audio_detail.group_probes.fetch_add(1, std::memory_order_relaxed);
				if (sound & active)
					uwp_protected_park::audio_detail.group_rescues.fetch_add(1, std::memory_order_relaxed);
			}
			until = ordinary_until = 0;
			stable = !missing && (sound & active) ? (std::min)(stable + 1, 8u) : 0;
			if (stable == 8) recent = 16;
			else if (recent) --recent;
			return capped;
		}

		// A newly empty slot used to disable the elevated wake even when
		// the previous eight slots had carried sound. Protect at most two
		// rings of scheduled sleeps, never the actual mixing or a probe.
		bool protect(unsigned active, us queued) const
		{
			return active == ports && recent && queued < 65'000;
		}
	};

	// A stalled MIX consumer can miss an entire ring before its writes
	// become visible again. Keep issuing every event. Cover only the
	// leading part of a confirmed whole-group stall with queued PCM.
	// No further borrowing before reaching the rearm depth below.
	struct event_gap
	{
		unsigned ports{}, stable{}, span{};
		us restore{};
		bool covered{};
		unsigned holes{}, lease{};
		bool learned_span{}, full_in_gap{}, pressured_return{};
		unsigned supplied{}, early_pressure{};
		bool pressure_span{};

		bool retry_ring(unsigned active) const
		{
			return ports == active && lease && pressured_return && stable >= 8;
		}

		// Keep the allowance through repeated scans of the same slot.
		// Even a rescued slot spends it. The refill lease is independent.
		void finish_probe(const group_guard& group)
		{
			if (group.ordinary_until) pressured_return = false;
		}

		// A silent companion can keep supplying complete zero blocks
		// while the audible producer is late. Require an actual hole
		// on that previously audible port. Its successor matters, not
		// the quiet companion's. Never drop even a subthreshold sample.
		static bool blank_partial(unsigned active, unsigned missing, unsigned audible, unsigned ahead,
			const float* samples, unsigned count)
		{
			if (!missing || !(active & ~missing) || !(audible & missing) ||
				(missing & ahead) || !samples || !count) return false;
			for (unsigned i = 0; i < count; ++i)
				if (samples[i] != 0.f) return false;
			return true;
		}

		void commit(unsigned active, unsigned missing, unsigned sound, unsigned ahead,
			bool blocked, bool wrapping, us depth, us tick, us hazard, us base = 0, bool loading = false,
			bool learn = false, bool repaying = false, bool mix_full = false, bool story = false, bool room_for_block = false,
			bool blank = false)
		{
			if (active != ports) { *this = {}; ports = active; }
			covered = false;
			if (!active || !(active & (active - 1)) || !tick) { *this = {}; return; }
			// A rejected MIX can precede the first hole by up to a
			// ring of *already written* audio. That rejection resets the
			// healthy counter below even when every port still has data.
			// Keep an independent history of complete audible groups.
			// Charge each confirmed hole separately. A second rejection
			// can arrive when the clock can repay a few blocks but not
			// another entire ring. Recheck the balance on every commit.
			const bool silent_peer = blank && missing && missing != active && !(missing & ahead);
			const bool pressured_hole = !wrapping && !sound && (silent_peer || (missing == active && !ahead));
			const bool funded = !repaying || room_for_block;
			const bool pressure_open = learn && story && !span && supplied >= 8 && pressured_hole &&
				((early_pressure && stable < 8) || (silent_peer && mix_full)) &&
				funded && !restore && depth >= 65'000;
			if (learn && story && !missing && (sound & active))
			{
				supplied = (std::min)(supplied + 1, 16u);
				if (mix_full) early_pressure = 8;
				else if (early_pressure) --early_pressure;
				// A busy queue resets stable even across fully supplied
				// audio. Require two such rings and the actual pre-gap
				// depth before rearming under continued MIX pressure.
				if (supplied == 16 && early_pressure && funded && depth >= 65'000 && depth >= restore)
					restore = 0;
			}
			else supplied = early_pressure = 0;
			// LBP2 can miss a whole ring without a pending graphics signal.
			// Learn only from eight empty commits between complete audible
			// mixes. An exact return buys one opportunity on these ports.
			if (learn)
			{
				if (lease) --lease;
				if (missing == active && !sound)
				{
					if (holes || stable >= 8) holes = (std::min)(9u, holes + 1);
					pressured_return = false;
					if (holes && mix_full) full_in_gap = true;
					if (holes > 8) lease = 0;
				}
				else
				{
					if (!missing && (sound & active) && holes == 8)
					{
						pressured_return = full_in_gap;
						lease = 5625; // 30 seconds at 48 kHz
						uwp_protected_park::audio_detail.ring_returns.fetch_add(1, std::memory_order_relaxed);
					}
					if (missing || !(sound & active)) lease = 0;
					full_in_gap = false;
					holes = 0;
				}
			}
			else
			{
				holes = lease = 0;
				full_in_gap = pressured_return = false;
			}
			// A previous callback crest can remain unreachable after an
			// unrelated long wake. A fully paid debt and two healthy rings
			// can rearm a trained group. Still check the live floor below.
			if (lease && stable >= 16 && !repaying) restore = 0;
			// The callback drains 10 ms at once. An exact pre-callback
			// crest can be unreachable after a prior bridge, even after
			// the clock has repaid it. Only rearm after two complete
			// rings, with no outstanding debt and a live reserve.
			if (story && restore && stable >= 16 && !repaying && depth >= 65'000 &&
				depth >= restore - (std::min)(restore, us{10'000})) restore = 0;
			if (!span) learned_span = !pressure_open && lease && !repaying && !blocked && !loading;
			// An expired LBP group hold also confirms a stall without a
			// pending graphics signal. Use at most one full ring on LBP,
			// rechecking the callback floor and late-wake margin each time.
			const bool open = stable >= 8 && !restore && (blocked || loading || learned_span) && !wrapping && !ahead;
			if (!span) pressure_span = pressure_open;
			// A late write behind the read index can set wrapping after
			// the first loss. Keep publishing MIX without holding or
			// replaying anything. Only continue over wholly empty slots
			// with no successor, never start or skip a peer on that hint.
			const bool behind = span && wrapping && missing == active && !sound && !ahead;
			const bool absent = pressure_span ? learn && story && funded && (pressured_hole || behind) :
				missing == active && !sound;
			if (absent && (span || open || pressure_open) &&
				(!learned_span || (learn && !wrapping && !ahead)) &&
				span < (loading || learned_span || pressure_span ? 8u : 4u) &&
				depth >= std::max(40'000 + tick, 26'000 + hazard) + tick)
			{
				// A depth sampled just before a callback can exceed the
				// refill ceiling. Cap the rearm point to the configured
				// pre-commit target instead of waiting for an overshoot.
				if (!span) restore = base > tick ? (std::min)(depth, base - tick) : depth;
				if (pressure_span)
				{
					auto& stats = uwp_protected_park::audio_detail;
					if (!span) stats.pressure_gaps.fetch_add(1, std::memory_order_relaxed);
					stats.pressure_blocks.fetch_add(1, std::memory_order_relaxed);
				}
				if (learned_span)
				{
					lease = 0;
					uwp_protected_park::audio_detail.ring_covered.fetch_add(1, std::memory_order_relaxed);
				}
				++span;
				covered = true;
				stable = 0;
				uwp_protected_park::audio_detail.event_covered.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			span = 0;
			stable = !missing && (sound & active) && !blocked ? std::min(stable + 1, learn || story ? 16u : 8u) : 0;
			if (stable >= 8 && depth >= restore) restore = 0;
		}
	};

	// During a movie or a multi-port mix the guest must see the same
	// 256-sample clock as the decoder. Refilling a host queue is not a
	// reason to consume another guest slot. Carry the fractional part
	// (5333, 5333, 5334 us at 48 kHz) and charge each index exactly once.
	struct media_clock
	{
		event_refill refill{};
		us previous{}, due{}, fraction{}, through{};
		unsigned pictures{}, audio{}, missing{}, repeats{};
		bool active{};

		bool select(us now, unsigned ports, unsigned frames, unsigned pcm)
		{
			if (frames != pictures || pcm != audio)
				through = now + 500'000;
			pictures = frames;
			audio = pcm;
			const bool use = ports > 1 || (ports && now < through);
			if (!use && active)
			{
				refill = {};
				previous = due = fraction = 0;
				missing = repeats = 0;
			}
			active = use;
			return use;
		}

		void finish(unsigned absent, bool written)
		{
			repeats = written && absent && absent == missing ? std::min(repeats + 1, 16u) : 0;
			missing = absent;
		}

		// A continuously dormant port must not leave the active port
		// behind forever after a scheduling interruption. Use the slow
		// catch-up rate for event-driven writers without a successor.
		bool dormant(unsigned absent, unsigned supplied, unsigned ahead, unsigned protected_writers = 0) const
		{
			// Do not accelerate through a hole in a recently audible
			// producer that still has a chance to deliver its current block.
			return !(absent & protected_writers) && missing == absent && supplied &&
				repeats >= ((ahead & supplied) == supplied ? 8u : 16u);
		}

		us period(us last, us samples, us rate, us queued, us ceiling, bool complete, bool ahead, bool backpressured = false,
			bool supplied_wrap = false)
		{
			const us numerator = samples * 1'000'000;
			const us tick = numerator / rate;
			if (!due || last != previous)
			{
				// Rebase across suspension or a stopped device. Retire no
				// more than one queue of backlog, even after a long pause.
				if (!due || last < previous || (last > due && last - due > ceiling))
				{
					refill = {};
					due = last;
					fraction = 0;
				}
				// At wrap we always wait a full tick. A single late wake
				// can then keep every subsequent commit outside the refill
				// window. Convert that lateness to bounded debt once, only
				// on a confirmed full LBP2 group. Never burst through it.
				if (last > due && (backpressured ||
					(supplied_wrap && ahead && !complete && last - due > tick / 12)))
				{
					refill.defer(last - due);
					due = last;
				}
				previous = last;
				fraction += numerator;
				due += fraction / rate;
				fraction %= rate;
			}
			const us left = due > last ? due - last : 0;
			// Catch up genuine lateness using only completed slots. A
			// partial mix still gets a full period for its other writer.
			const us minimum = !complete || backpressured ? tick : ahead ? tick / 2 : tick - tick / 6;
			if (queued > ceiling + 10'000)
				return std::max(left, tick + std::min(tick / 5, (queued - ceiling) / 10));
			return std::max(left, minimum);
		}
	};

	// A polling writer can deliver several slots at once and then run
	// dry. Once the callback reserve is safe, consume its last available
	// slot at the normal rate. A real successor can still fill the ring.
	inline us polling_period(us proposed, us tick, us queued, bool ahead)
	{
		return !ahead && queued >= 65'000 ? std::max(tick, proposed) : proposed;
	}

	// LBP1's polling producers can refill a just-cleared slot. A late
	// mark at the back alone is not proof of a full playback queue.
	template<class Written>
	unsigned contiguous_lead(unsigned blocks, Written written)
	{
		unsigned n = 0;
		while (n + 1 < blocks && written(n + 1)) ++n;
		return n;
	}

	struct polling_report
	{
		using word = std::uint32_t;
		std::atomic<us> groups{};
		std::atomic<word> wraps{}, learned{}, probes{}, returned{};

		// Sample only committed, audible, complete groups. A single atomic
		// keeps the numerator and denominator together across a checkpoint.
		void observe(unsigned lead)
		{
			groups.fetch_add((us{1} << 32) + lead, std::memory_order_relaxed);
		}

		std::array<word, 2> snapshot(bool consume)
		{
			const auto read = [consume](auto& item)
			{
				return consume ? item.exchange(0, std::memory_order_relaxed) : item.load(std::memory_order_relaxed);
			};
			const us pair = read(groups);
			const us count = pair >> 32;
			const word average = count ? static_cast<word>((pair & 0xffffffffu) * 256 / count) : 0;
			const auto byte = [&](auto& counter) { return (std::min)(255u, read(counter)); };
			const word events = byte(wraps) | (byte(learned) << 8) | (byte(probes) << 16) | (byte(returned) << 24);
			return {average | (static_cast<word>((std::min)(us{65535}, count)) << 16), events};
		}
	};
	inline polling_report lbp1_poll;

	// A 5.5 ms unsuccessful wait followed by a late wrap and a return
	// after a whole ring suggests dependency on the read index. A 30 ms
	// failed-wait threshold cannot learn this pattern at 52 ms of PCM.
	// Earn just one shorter check, never change the sample clock or
	// advance a guest index before its scheduled period.
	struct polling_handoff
	{
		unsigned ports{}, holes{};
		bool wrapped{};
		us expires{}, until{};

		us limit(us now, us queued, unsigned active, unsigned missing, bool unsafe, us existing)
		{
			if (ports != active || !active || active != missing || unsafe || now >= expires ||
				queued < 40'000 || queued >= 65'000 || !existing) return existing;
			if (!until && existing > now + 1'500) until = now + 1'500;
			return until ? (std::min)(until, existing) : existing;
		}

		void commit(us now, unsigned active, unsigned missing, unsigned sound, bool held,
			bool wrapping, unsigned lead, polling_report& report)
		{
			if (!active || !(active & (active - 1)) || ports != active)
			{
				*this = {};
				ports = active;
				return;
			}
			if (until)
			{
				if (held)
				{
					report.probes.fetch_add(1, std::memory_order_relaxed);
					if (!missing && sound) report.returned.fetch_add(1, std::memory_order_relaxed);
				}
				until = expires = 0;
			}
			if (missing == active && !sound)
			{
				if (!holes && held) holes = 1;
				else if (holes) holes = (std::min)(17u, holes + 1);
				if (wrapping)
				{
					report.wraps.fetch_add(1, std::memory_order_relaxed);
					if (holes) wrapped = true;
				}
				return;
			}
			if (!missing && sound)
			{
				report.observe(lead);
				if (wrapped && (holes == 8 || holes == 16))
				{
					expires = now + 60'000'000;
					report.learned.fetch_add(1, std::memory_order_relaxed);
				}
			}
			holes = 0;
			wrapped = false;
		}
	};

	// A game can poll multiple read indices in lockstep without a media
	// decoder or MIX listener. When all those writers stop simultaneously
	// the old media path appended a fresh silent block for every empty
	// slot. Borrow at most one short burst from *already queued* sound.
	// Continue to consume and publish every guest index at normal cadence.
	struct polling_gap
	{
		static constexpr us floor = 32'000, slots = 8;
		unsigned ports{}, stable{}, span{};
		us credit{}, horizon{};
		bool covered{};

		// Preserve room for the burst when an established group goes
		// missing. Do not extend any existing deadline, even after a
		// spurious wake. With a shallow queue keep the usual writer policy.
		us deadline(us now, us queued, us tick, unsigned active, unsigned missing, unsigned ahead) const
		{
			if (active != ports || stable < slots || active != missing || ahead || credit || queued < 65'000) return 0;
			const us reserve = floor + slots * tick + 5'000;
			return now + (queued > reserve + 1'500 ? queued - reserve : 1'500);
		}

		// Called exactly once per commit, after reading or rechecking the
		// guest samples. A supplied zero, partial mix, changed set of
		// writers or movie cannot open or continue a bridge. Fast refill
		// requires complete lookahead, at most 1/12 of a period at a
		// time. LBP's slower fallback shares this same credit.
		us commit(unsigned active, unsigned missing, unsigned sound, unsigned ahead,
			bool pressure, us queued, us tick, bool wrapping = false)
		{
			if (ports != active) { *this = {}; ports = active; }
			covered = false;
			if (!active || !(active & (active - 1)) || !tick) return 0;
			// A late writer often fills the slot just cleared. Keep advancing
			// every index immediately. An existing bridge can still use its
			// remaining reserve, but never open one or refill at a wrap.
			if (missing == active && !sound && !pressure && (span || (stable >= slots && !ahead && !wrapping)) &&
				span < slots && credit + tick <= slots * tick && queued >= floor + tick)
			{
				covered = true;
				++span;
				credit += tick;
				stable = 0;
				mixer_detail[covered_multi].fetch_add(1, std::memory_order_relaxed);
				if (wrapping) uwp_protected_park::audio_detail.wrapped.fetch_add(1, std::memory_order_relaxed);
				return 0;
			}
			span = 0;
			stable = !missing && (sound & active) ? std::min(stable + 1, unsigned(slots)) : 0;
			// The pre-gap reading can be just after a 10 ms drain while
			// the return is just before one. Comparing those raw depths
			// loses up to a whole callback per successive interruption.
			if (!credit) { horizon = queued + 10'000; return 0; }
			if (queued >= horizon) { credit = 0; return 0; }
			if (!stable || pressure || wrapping || (ahead & active) != active) return 0;
			const auto refund = std::min({credit, tick / 12, horizon - queued});
			credit -= refund;
			return refund;
		}
	};

	// Recover missed mixer time gradually, only as long as real blocks
	// arrive and the output queue has space. Each advance still corresponds
	// to one guest period. Repeated tag polls must not change the deadline.
	struct block_clock
	{
		us due{}, previous{}, interval{}, debt{}, recovery_step{};

		us period(us last, us nominal, us queued, us target, bool supplied = true)
		{
			if (interval && last == previous) return interval;
			const us shortfall = queued < target ? target - queued : 0;
			const us excess = queued > target ? queued - target : 0;
			const us late = due && last > due ? last - due : 0;
			const us early = due > last ? std::min(due - last, nominal / 12) : 0;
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

		// At unity tempo there is no stretch to pay back an empty slot.
		// Refill only from complete blocks. Bound the rate and back
		// off as the real queue approaches its target.
		us ready_period(us nominal, us queued, us target, bool ahead = true) const
		{
			// A producer which writes one slot per notification may never
			// have the next slot ready. Use up to a sixth of a period for
			// that case. Never make an early empty/partial slot eligible.
			const us minimum = ahead ? nominal / 2 : nominal - nominal / 6;
			if (queued + nominal >= target || interval <= minimum) return interval;
			const us refill = (target - queued - nominal) / 15;
			return interval - std::min(interval - minimum, refill);
		}

		void accept(us scheduled)
		{
			if (scheduled >= interval) return;
			debt -= std::min(debt, interval - scheduled);
			due -= interval - scheduled;
			recovery_step += interval - scheduled;
			interval = scheduled;
		}

		// A longer producer-aware interval is intentional. Do not add
		// that time to the next slot's scheduler debt. Restore only
		// recovery time this slot did not actually get to use.
		void paced(us scheduled)
		{
			if (scheduled <= interval) return;
			const auto returned = (std::min)(scheduled - interval, recovery_step);
			debt += returned;
			recovery_step -= returned;
			due += scheduled - interval;
			interval = scheduled;
		}
	};

	// Some games keep a silent port open while an established audible
	// stream stops writing. An output queue full of these blank partial
	// mixes still sounds like a dropout. Bridge only a short, confirmed
	// outage without touching complete mixes or a single nonzero sample.
	struct partial_gap
	{
		unsigned previous{}, established{}, absent{}, span{}, partials{};

		void advance(unsigned started, unsigned missing)
		{
			const unsigned supplied = started & ~missing;
			if (!missing)
			{
				established = previous & supplied;
				absent = span = partials = 0;
			}
			else
			{
				absent = (span ? absent : established) & missing;
				// A run can begin with a completely empty mix. Those
				// slots count against the whole outage, not the much
				// smaller allowance for a partly supplied mix.
				span = std::min(span + 1, 28u);
				if (supplied) partials = std::min(partials + 1, 10u);
			}
			previous = supplied;
		}

		bool bridge(bool starved, bool pending, bool pressure, unsigned ahead, us queued,
			const float* samples, unsigned count) const
		{
			if (!absent || !previous || span > 27 || partials > 9 || !starved || !pending || pressure ||
				(absent & ahead) || queued < 65'000 || !count) return false;
			for (unsigned i = 0; i < count; ++i)
				if (samples[i] != 0.f) return false;
			return true;
		}
	};

	// A previously silent port may stay silent. Once *any* audio is back,
	// a completely empty block gets its normal grace period again.
	inline constexpr unsigned after_mix(unsigned expected, unsigned active)
	{
		return active ? std::min(expected, active - 1) : 0;
	}

	// A short first check preserves the next MIX notification. If the
	// same port still has no data after that notification, recheck up
	// to three subsequent slots. Each slot still advances and sends its
	// ordinary event. A return during a check earns earlier protection
	// on the next gap. A return already present at MIX time does not.
	struct late_port
	{
		unsigned prior{}, candidate{}, follow{}, slots{}, checked{};
		unsigned learned{}, lease{}, rest{}, misses{};
		bool spent{};
		us protect_until{}, extra = 20'000;
		static constexpr us margin = 65'000;

		void observe(us now, us elapsed, us target)
		{
			// A schedule interruption can overlap a late port. Protect
			// refill for five seconds if half the target was at risk.
			// Never lengthen an ongoing check when protection expires.
			if (target && elapsed >= target / 2) protect_until = now + 5'000'000;
			if (!checked) extra = now < protect_until ? 13'000 : 20'000;
		}

		bool check(unsigned late, unsigned missing, us age, us period, us queued)
		{
			unsigned port = follow & missing;
			if (!follow && !rest && (late & prior) && !(late & (late - 1)))
			{
				if (queued >= margin + extra) candidate = late;
				if (late == learned) port = late;
			}
			if (!port || age >= period + extra || queued < margin + (period + extra - age))
				return false;
			checked = port;
			return true;
		}

		void finish(unsigned previous, unsigned written, bool bypass, bool held)
		{
			prior = previous;
			if (rest) --rest;
			if (lease && --lease == 0) learned = 0;
			if (checked) spent = true;
			if (checked && !bypass && (checked & written))
			{
				learned = checked;
				lease = 384;
				misses = 0;
				rest = 48;
				follow = slots = 0;
			}
			else if (follow)
			{
				if (!checked || !written || bypass || --slots == 0)
				{
					// Even when this slot was ready at its first check,
					// charge a failed hold on a preceding slot in this gap.
					if (spent && !checked && (written & follow))
					{
						// The next event delivered the port. Leave it alone
						// for half a second without treating it as a lost
						// stream that exhausted every retry.
						rest = 96;
						misses = 0;
					}
					else if (spent)
					{
						rest = 96u << misses;
						misses = std::min(2u, misses + 1);
					}
					learned = lease = follow = slots = 0;
				}
			}
			else if (candidate && !bypass && written && !(written & candidate))
			{
				follow = candidate;
				slots = checked || held ? 2 : 3;
			}
			else if (bypass || !(written & learned))
			{
				learned = lease = 0;
			}
			if (!follow) spent = false;
			checked = candidate = 0;
		}
	};

	// A count of silent ports cannot distinguish a quiet effects channel
	// from a newly late voice channel. Only protect ports written in the
	// preceding period or tracked across a bounded partial gap.
	struct stream_grace
	{
		late_port partial{};
		unsigned last_written{}, waiting{};
		unsigned empty_run{}, cooldown{}, consecutive_misses{};
		unsigned guarded{}, guard_cooldown{};
		// A missing whole mix means the producer itself fell behind.
		// Do not withhold the next event it needs to resume. Lift this
		// restriction after about a second of regular advances, or
		// two after a longer or recurring stall. Count guest slots
		// so a paused device cannot expire the guard.
		unsigned starved{};
		unsigned responsive{}, successes{}, lifetime{};
		bool exhausted{}, advanced{};
		us extension{}, release_end{};
		unsigned extended{};

		bool defer(unsigned missing, us age, us period, us queued, bool signal_pending = false,
			bool all_missing = false, unsigned ahead = 0, bool pressure = false)
		{
			const unsigned late = missing & last_written;
			const unsigned affected = late | (missing & partial.follow);
			if (!affected || queued < 50'000) return false;
			if (starved)
			{
				advanced = true;
				return false;
			}
			// If the writer is already ahead of the reader, the current
			// hole may be intentional. Never delay a nearly full ring.
			if (pressure || (affected & ahead))
			{
				advanced = true;
				return false;
			}
			if (!all_missing && !advanced && partial.check(late, missing, age, period, queued))
			{
				waiting |= partial.checked;
				if (age > period) extension = age - period;
				if (extension >= 1'000) extended |= partial.checked;
				return true;
			}
			// A graphics stall is not evidence that audio will arrive. In
			// particular, a producer can need the *next* MIX event. Allow
			// more time only for the same returning stream, with another
			// stream active and enough reserve. Misses revoke that credit.
			if (!late || cooldown || partial.checked) return false;
			const bool repeat = !all_missing && late == responsive;
			// Two actual returns can earn the full partial-stream window.
			// A single miss takes it back. Never extend a fully empty mix.
			const us extra = all_missing ? period * 3 / 4 :
				!repeat ? period / 2 : successes == 1 ? period * 5 / 2 : period * 4;
			// Protect the device for the remaining wait, even if the user
			// starts with a smaller buffer or the target recently fell.
			const us remaining = period + extra - std::min(age, period + extra);
			// An SPU can publish the graphics signal just before it writes
			// the audio. Keep at most one more millisecond of the original
			// window. A new signal cannot restart this deadline.
			if (guarded && !signal_pending && !release_end) release_end = age + 1000;
			if ((release_end ? age < release_end : signal_pending) && !guard_cooldown &&
				queued >= 65'000 + std::max(period, remaining) && remaining)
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
			if (!written && empty_run) starved = (starved || empty_run > 1) ? 376 : 188;
			else if (starved) --starved;
			partial.finish(last_written, written, advanced, extension >= 5'000);
			advanced = false;
			extension = release_end = 0;
			extended = 0;
			// Require an observed late return, not a timely slot or an
			// unrelated channel. A new port starts with one success.
			if (r.rescued && !r.advanced && (guarded & written) == guarded)
			{
				successes = responsive == guarded ? 2u : 1u;
				responsive = guarded;
				lifetime = 384;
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
			// Direct PCM has no SoundTouch batching delay. Leave six
			// blocks (about 32 ms at 48 kHz) or three device callbacks,
			// whichever is larger. Keep a finite cap if output stops.
			const us margin = std::max<us>(30'000, 6 * period);
			if (period && margin < emergency_capacity(0) &&
				empty_run < (emergency_capacity(0) - margin) / period) ++empty_run;
			else exhausted = true;
			if (queued < margin + period) exhausted = true;
			return !exhausted;
		}
	};
}
