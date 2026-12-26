#pragma once

#include "uwp_protected_park.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_polling_audio
{
	using word = std::uint32_t;
	using us = std::uint64_t;
	using sample = std::array<word, 4>;
	enum metric : unsigned { adaptive_holds, audible_returns, low_onsets, refill_onsets };
	inline std::array<std::atomic<word>, 4> totals{};

	inline sample read()
	{
		sample result{};
		for (unsigned i = 0; i < result.size(); ++i)
			result[i] = totals[i].load(std::memory_order_relaxed);
		return result;
	}

	enum extra_metric : unsigned { short_holds, short_returns, very_low_onsets, immediate_onsets };
	inline std::array<std::atomic<word>, 4> extra{};
	inline sample read_extra()
	{
		sample result{};
		for (unsigned i = 0; i < result.size(); ++i)
			result[i] = extra[i].load(std::memory_order_relaxed);
		return result;
	}

	struct timing
	{
		us now{}, tick{};
		bool repaid{}, burst_limited{}, lead_limited{}, infamous{}, batch_paced{}, supply_limited{};
	};

	// One readable successor used to grant a 2x refill until a gap
	// had already occurred. With a single independent inFamous writer,
	// reserve the final pair for playback at normal cadence. Restore
	// progressively faster refill as actual contiguous supply grows.
	// This never postpones a normal deadline or a low-buffer refill.
	inline us supplied_period(us proposed, us tick, us depth, us hazard, unsigned successors)
	{
		if (!tick || proposed >= tick || successors >= 4 || depth < 40'000 ||
			hazard > depth - 26'000 || tick > depth - 26'000 - hazard) return proposed;
		const us step = successors < 2 ? 0 : successors == 2 ? tick / 12 : tick / 6;
		return (std::max)(proposed, tick - step);
	}

	// A late write to a slot just cleared by the mixer can cost a whole
	// ring. Learn from a return on the held index or after exactly eight
	// empty slots. Only a single independent polling writer qualifies.
	struct stream
	{
		word port{}, lease{}, run{}, holes{}, thin{}, recent_refills{}, recent_limits{}, tail_blocks{};
		us next{}, credit{};
		bool limited_last{}, ring_return{};
		word batch_watch{}, supply_watch{};

		bool protect(word active) const
		{
			return lease && port == active && run >= 4;
		}

		// After a gap, the four-block steady-stream guard can take
		// longer to arm than the whole returning batch. Cover only the
		// first revolution and its short refill. The caller still limits
		// this to ordinary mixer sleeps, never individual tag polls.
		bool refill_wait(word active, us queued, bool blocked) const
		{
			return active && port == active && !(active & (active - 1)) && tail_blocks &&
				(holes || run) && queued < 65'000 && !blocked;
		}

		// A thin stream with a deep device queue does not need to catch
		// up at double speed the moment its first two blocks arrive.
		// Restore ordinary refill after four supplied successors. Keep
		// full refill for a shallow device, a full ring or a new stream.
		us period(word active, us proposed, us tick, us queued, bool wrap, bool ahead = true, us hazard = 0) const
		{
			if (!lease || port != active || wrap) return proposed;
			// A returning writer may only deliver two or three slots at
			// once. Protect the last ready slot even when it would be
			// the first accelerated commit in a burst. A separate extra hold
			// still requires four consecutive audible slots.
			if (!ahead && run && queued >= 47'000 && queued < 65'000)
				return (std::max)(proposed, tick);
			// Even below the extra-hold floor, avoid taking two early
			// steps in a row through the end of a proven writer's burst.
			// Spend only the immediately available lead. Never postpone
			// the normal deadline, slow a ready pair or risk a recent
			// scheduling interruption. Preserve emergency refill.
			if (!ahead && !hazard && protect(active) && (recent_refills & 1u) && credit &&
				queued >= 40'000 && queued < 47'000 && proposed < tick)
				return proposed + (std::min)({tick - proposed, tick / 6, credit});
			if (!thin || queued < 100'000) return proposed;
			return (std::max)(proposed, tick - tick / 6);
		}

		// inFamous can deliver only two or three blocks after a stall.
		// A ready successor alone does not mean the whole ring is ready.
		// Ease back into refill for up to four supplied successors.
		// Keep a faster refill below 65 ms. Above it, cover just one
		// more 10 ms callback, so larger queues can still reach the
		// 90 ms threshold for the longer adaptive writer check.
		us burst_period(word active, us proposed, us tick, us queued, bool wrap, bool ahead, us hazard) const
		{
			if (!lease || port != active || !thin || wrap || hazard ||
				queued < 47'000 || queued >= 75'000 || proposed >= tick) return proposed;
			if (!ahead) return tick;
			return (std::max)(proposed, tick - tick / (queued < 65'000 ? 3 : 6));
		}

		// A lone inFamous writer may deliver just two blocks between
		// gaps. A single ready successor can otherwise trigger half-period
		// consumption even after a recent late wake. Keep the usual fast
		// refill when two successors are ready. For a short recovery or
		// two consecutive early commits, spend at most the normal period
		// on the last block, with room for the observed wake to recur.
		us tail_period(word active, us proposed, us tick, us queued, bool wrap,
			bool ahead, bool last_pair, us hazard) const
		{
			if (!active || port != active || wrap || (ahead && !last_pair) || !tick || proposed >= tick ||
				queued < 47'000 || queued >= 100'000 || tick > queued - 26'000 ||
				hazard > queued - 26'000 - tick) return proposed;
			if (!tail_blocks && !(run >= 2 && credit && (recent_refills & 3u) == 3u)) return proposed;
			if (!ahead) return tick;
			return (std::max)(proposed, tick - tick / (queued < 65'000 ? 3 : 6));
		}

		// inFamous can run out after just two or three supplied blocks.
		// Protect the last one below the ordinary 47 ms cutoff, using
		// only earned lead. Keep full speed for ready pairs. A recent
		// wake requires two consecutive early commits and room for a
		// repeat of that wake above two callbacks and a guest block.
		us lead_period(word active, us proposed, us tick, us queued, bool wrap, bool ahead, us hazard) const
		{
			if (!lease || port != active || wrap || ahead || !credit || run < 2 || proposed >= tick ||
				queued < 40'000 || queued >= 47'000 || !(recent_refills & 1u)) return proposed;
			if (hazard)
			{
				if (!thin || (recent_refills & 3u) != 3 || queued < 26'000 + tick ||
					hazard > queued - 26'000 - tick) return proposed;
			}
			else if (run >= 4) return proposed; // Already protected by period().
			return proposed + (std::min)({tick - proposed, tick / 6, credit});
		}

		// A polling writer can have two ready slots but no third. During
		// a refill that first slot could be consumed in half a period,
		// leaving the writer behind before the next tag scan. Keep
		// refilling on the first. Never wait beyond ordinary cadence.
		us batch_period(word active, us proposed, us tick, us queued, bool blocked,
			bool ahead, bool last_pair, us hazard) const
		{
			if (!active || port != active || !(recent_refills & 3u) ||
				blocked || hazard || (ahead && !last_pair) || queued < 40'000 || queued >= 65'000 ||
				!tick || tick >= queued - 30'000) return proposed;
			const us limit = ahead ? tick - tick / 6 : tick;
			if (proposed >= limit) return proposed;
			// The first audible slot after eight holes cannot carry a
			// balance across the gap. If it was already early, ease off
			// once on the second slot by at most one sixth of a period.
			// The normal tail guard covers queues of 47 ms or more.
			const bool returning = run == 1 && ring_return && (recent_refills & 1u) && queued < 47'000;
			if (!returning && (run < 2 || !credit)) return proposed;
			return proposed + (std::min)({limit - proposed, returning ? tick / 6 : credit, queued - 30'000 - tick});
		}

		// One polling writer, no event listener. Use the time already
		// gained by consuming its previous blocks early. Most
		// gaps use one period. Two full periods require a measured lead
		// from a sustained burst and four callbacks plus a block left.
		// A thinner queue permits only a half-period recheck and only
		// directly after acceleration. A recent long wake disables both.
		us deadline(word active, us now, us tick, us queued, us hazard) const
		{
			if (!protect(active) || !recent_refills || !tick || queued < 40'000 || queued >= 65'000) return 0;
			const bool thin_queue = queued < 47'000;
			if (thin_queue && (hazard || !(recent_refills & 3u))) return 0;
			const us floor = (std::max)((thin_queue ? 30'000 : 40'000) + tick, 26'000 + hazard);
			if (queued <= floor) return 0;
			const us limit = thin_queue ? tick / 2 : !hazard && queued >= 55'000 ? 2 * tick : tick;
			us available = next > now ? (std::min)(next - now, credit) : 0;
			// An inFamous writer that returned after eight empty slots can
			// miss the same index again just after its earned lead expires.
			// For its first subsequent hole allow one block from the nominal
			// due time, even if acceleration earned only a fraction of it.
			// This never stacks with earned time or moves with each poll.
			if (ring_return && !thin_queue && !hazard && next >= credit)
			{
				const us due = next - credit;
				const us late = now > due ? now - due : 0;
				if (late < tick) available = (std::max)(available, tick - late);
			}
			const us left = (std::min)({available, limit, queued - floor});
			return left >= 500 ? now + left : 0;
		}

		// An independent inFamous writer can fall one ring behind during
		// accelerated refill. A first interruption need not have a previous
		// successful hold. Require four consecutive audible blocks and at
		// least two recent early commits for that first check. The same
		// absolute deadline also bounds a hold crossing a callback boundary.
		us funded_deadline(word active, us now, us tick, us queued, us hazard) const
		{
			if (!active || port != active || run < 4 || hazard || !credit || !tick || next <= now ||
				queued < 40'000 || queued >= 65'000) return 0;
			const auto early = recent_refills & 15u;
			if (!early || (!lease && !(early & (early - 1)))) return 0;
			const bool low = queued < 47'000;
			const us floor = (low ? 30'000 : 40'000) + tick;
			if (queued <= floor) return 0;
			const us limit = low ? tick / 2 : (lease && queued >= 55'000 ? 2 * tick : tick);
			const us left = (std::min)({next - now, credit, limit, queued - floor});
			return left >= 500 ? now + left : 0;
		}

		// A full-ring miss followed by four audible blocks is evidence
		// that this writer can return to the same index. After a late
		// wake, the earned refill lead may already be zero. Give the
		// first hole one bounded recheck, anchored to the *original*
		// block deadline. Leave enough for another measured wake on
		// top of two callbacks and one block. Never stack with a hold.
		us ring_deadline(word active, us now, us tick, us queued, us hazard) const
		{
			if (!ring_return || !protect(active) || !tick || next <= credit ||
				queued < 40'000 || queued >= 65'000 || hazard >= queued) return 0;
			const bool thin_queue = queued < 47'000;
			const us reserve = (std::max)(thin_queue ? us{30'000} : us{40'000}, us{26'000} + hazard);
			if (reserve >= queued || tick >= queued - reserve) return 0;
			const us due = next - credit;
			const us elapsed = now > due ? now - due : 0;
			const us limit = thin_queue || hazard ? tick / 2 : tick;
			if (elapsed >= limit) return 0;
			const us left = (std::min)(limit - elapsed, queued - reserve - tick);
			return left >= 500 ? now + left : 0;
		}

		// Pacing the last pair can spend the entire earned lead. A
		// polling producer which misses this index may then be inaudible
		// until it wraps through all eight slots. Check this slot once
		// after four audible writes, on the same nominal deadline even
		// across repeated polls. A recent long wake rules this out.
		us supply_deadline(word active, us now, us tick, us queued, us hazard) const
		{
			if (!active || active != port || (active & (active - 1)) || run < 4 ||
				(!supply_watch && !recent_refills && !lease) || !tick || hazard ||
				queued < 36'000 || queued >= 65'000 || next <= credit) return 0;
			const us due = next - credit;
			// The previous commit stamp follows its tag scan and mix.
			// Allow the mixer's comparison margin, never an extra hold.
			if (now < due && due - now > 1'000) return 0;
			const us late = now > due ? now - due : 0;
			const us limit = queued < 47'000 ? tick / 2 : tick;
			if (late >= limit || tick >= queued - 30'000) return 0;
			const us left = (std::min)(limit - late, queued - 30'000 - tick);
			return left >= 500 ? now + left : 0;
		}

		// The ordinary bridge stops with ~32 ms in the device queue.
		// For the final hole of an audible run, an already tagged next
		// slot can safely use one more queued block above two callbacks
		// and a guest block. Do not alter any guest index or timestamp.
		bool cover_end(word active, bool ahead, bool blocked, us tick, us queued, us hazard) const
		{
			if (!active || port != active || !ahead || holes < 2 || holes > 8 || !tick ||
				queued >= 40'000) return false;
			auto& detail = uwp_protected_park::audio_detail;
			detail.tagged_ends.fetch_add(1, std::memory_order_relaxed);
			if (blocked || hazard || queued < 26'000 + tick) return false;
			detail.covered_ends.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		void commit(word active, bool missing, bool audible, bool ahead, bool held,
			bool adaptive, bool early, us queued, timing time = {})
		{
			if (!active || (active & (active - 1)) || port != active)
			{
				*this = {};
				if (!active || (active & (active - 1))) return;
				port = active;
			}
			if (adaptive)
			{
				totals[adaptive_holds].fetch_add(1, std::memory_order_relaxed);
				if (audible) totals[audible_returns].fetch_add(1, std::memory_order_relaxed);
			}
			if (time.repaid)
			{
				extra[short_holds].fetch_add(1, std::memory_order_relaxed);
				if (audible) extra[short_returns].fetch_add(1, std::memory_order_relaxed);
			}
			if (lease) --lease;
			if (!lease || held || missing || !audible || !time.infamous) ring_return = false;
			if (!time.infamous || missing || !audible || held) supply_watch = 0;
			else if (time.supply_limited) supply_watch = 2;
			else if (supply_watch) --supply_watch;
			if (time.infamous)
			{
				const bool paced = time.batch_paced && !missing && audible;
				uwp_protected_park::audio_detail.batch(paced, batch_watch && run && missing);
				if (paced) batch_watch = 2;
				else if (batch_watch) batch_watch = audible && !missing ? batch_watch - 1 : 0;
			}
			else batch_watch = 0;
			if (limited_last && missing)
				uwp_protected_park::audio_detail.lead_gaps.fetch_add(1, std::memory_order_relaxed);
			limited_last = time.lead_limited && !missing && audible;
			if (limited_last)
				uwp_protected_park::audio_detail.lead_limits.fetch_add(1, std::memory_order_relaxed);
			if (time.burst_limited && !missing)
			{
				uwp_protected_park::audio_detail.burst_limits.fetch_add(1, std::memory_order_relaxed);
				recent_limits = 4;
			}
			else if (recent_limits)
			{
				if (missing && run)
					uwp_protected_park::audio_detail.burst_gaps.fetch_add(1, std::memory_order_relaxed);
				if (missing || !audible) recent_limits = 0;
				else --recent_limits;
			}
			if (missing)
			{
				if (run)
				{
					// Guard only the next few supplied blocks after a real
					// interruption. Long outages and written silence reset it.
					if (time.infamous) tail_blocks = 8;
					if (queued < 65'000) totals[low_onsets].fetch_add(1, std::memory_order_relaxed);
					if (recent_refills) totals[refill_onsets].fetch_add(1, std::memory_order_relaxed);
					if (queued < 47'000) extra[very_low_onsets].fetch_add(1, std::memory_order_relaxed);
					if (recent_refills & 1u) extra[immediate_onsets].fetch_add(1, std::memory_order_relaxed);
				}
				if (run || holes) holes = (std::min)(holes + 1, 9u);
				run = 0;
				if (holes > 8) tail_blocks = 0;
				if (held || holes > 8) lease = 0;
			}
			else if (audible)
			{
				if (time.infamous && holes == 8) ring_return = true;
				if (held || holes == 8) lease = 188; // About one second of audio
				if (tail_blocks) --tail_blocks;
				holes = 0;
				run = (std::min)(run + 1, 4u);
			}
			else
			{
				// Written silence breaks an episode even when a prior
				// phrase demonstrated a useful same-index return.
				lease = holes = run = tail_blocks = 0;
			}
			if (!ahead || missing) thin = 4;
			else if (thin) --thin;
			recent_refills = ((recent_refills << 1) | word{early}) & 255u;
			// A late commit spends accumulated lead. Nominal periods and
			// early tag polls can never earn new credit on their own.
			// Only accumulate beyond one block when a trained writer
			// supplied another complete successor after earning the first.
			// The last ready slot used to throw away up to a block of
			// existing credit when its successor was missing. Preserve
			// that time without granting any new second-block credit.
			const us cap = ahead && protect(active) && credit >= time.tick ? 2 * time.tick :
				time.infamous && protect(active) ? (std::max)(time.tick, credit) : time.tick;
			credit = run > 1 && recent_refills && !held && time.tick && next > time.now &&
				next - time.now <= time.tick + credit ?
				(std::min)(next - time.now, early ? cap : credit) : 0;
			next = run && time.tick ? time.now + time.tick + credit : 0;
		}
	};
}
