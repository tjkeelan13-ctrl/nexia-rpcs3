#pragma once

#include "uwp_protected_park.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace uwp_continuity
{
	using us = std::uint64_t;
	using word = std::uint32_t;
	inline constexpr unsigned port_count = 8;

	// The audio thread is the only writer of the port data. The callback
	// publishes counts in separate fields. No samples or guest addresses
	// are retained. The render thread reads lifetime counter differences.
	enum field : unsigned
	{
		due_empty, due_partial, filled_empty, filled_partial, returned_sound, waited,
		backoff, pressure, low, spent_us, peak_us, device_quiet_us, device_peak_us,
		device_gaps, lost_over_music, empty_with_signal, ports
	};
	enum lane : unsigned { running, missing, audible, recovered, interrupted, longest, stride };
	inline constexpr unsigned size = ports + port_count * stride;
	using readings = std::array<word, size>;
	inline constexpr bool is_peak(unsigned i)
	{
		return i == peak_us || i == device_peak_us || (i >= ports && (i - ports) % stride == longest);
	}
	struct counters
	{
		std::atomic<word> shortened{}, nonquiet_us{};
		std::array<std::atomic<word>, size> n{};
		void add(unsigned index, word amount = 1)
		{
			n[index].fetch_add(amount, std::memory_order_relaxed);
		}
		void peak(unsigned index, word amount)
		{
			auto old = n[index].load(std::memory_order_relaxed);
			while (amount > old && !n[index].compare_exchange_weak(old, amount, std::memory_order_relaxed)) {}
		}
		readings read()
		{
			readings out{};
			for (unsigned i = 0; i < size; ++i)
			{
				out[i] = is_peak(i) ? n[i].exchange(0, std::memory_order_relaxed) : n[i].load(std::memory_order_relaxed);
			}
			return out;
		}
	};
	inline counters totals;

	// Local manual-test display only. One mixer writer, one game-frame
	// reader. A frame can span many 256-sample periods. Keep the masks in
	// order so two unrelated partial periods cannot look like one dropout.
	// No PCM, channel contents, or addresses enter the history.
	struct port_history
	{
		static constexpr word capacity = 512;
		std::array<std::atomic<us>, capacity> states{};
		std::atomic<word> end{};

		void push(word active, word missing_mask, word sound, word starts)
		{
			const word n = end.load(std::memory_order_relaxed);
			states[n % capacity].store((us{n} << 32) | (starts << 24) | (sound << 16) |
				(missing_mask << 8) | active, std::memory_order_relaxed);
			end.store(n + 1, std::memory_order_release);
		}
	};
	inline port_history local_ports;

	struct port_gaps
	{
		struct run { word length{}, missing_blocks{}, port{}; };
		std::array<run, port_count> live{};
		run longest{};
		word cursor{}, heard{};
		bool incomplete{};

		void resume(const port_history& source)
		{
			cursor = source.end.load(std::memory_order_acquire);
			live = {};
			heard = 0;
		}
		void collect(const port_history& source)
		{
			const word end = source.end.load(std::memory_order_acquire);
			if (end - cursor > source.capacity)
			{
				incomplete = true;
				cursor = end - source.capacity;
				heard = 0;
				live = {};
			}
			for (; cursor != end; ++cursor)
			{
				const us value = source.states[cursor % source.capacity].load(std::memory_order_relaxed);
				if ((value >> 32) != cursor)
				{
					incomplete = true;
					resume(source);
					break;
				}
				const word active = value & 255;
				const word holes = (value >> 8) & 255;
				const word sound = (value >> 16) & 255;
				const word starts = (value >> 24) & 255;
				heard = (heard & active & ~starts) | sound;
				for (word i = 0; i < port_count; ++i)
				{
					auto& r = live[i];
					const word bit = 1u << i;
					// Do not count an always-silent companion, a closed
					// port or a period with no other audible source.
					if (!sound || !(heard & bit) || (sound & bit)) { r = {}; continue; }
					++r.length;
					r.port = i;
					r.missing_blocks += (holes & bit) != 0;
					if (r.length > longest.length) longest = r;
				}
			}
		}
	};

	// Process only the bytes actually accepted by the device. Quiet is
	// measured in approximately 1 ms slices, independent of buffer size.
	// A silent slice may be intentional. This is not a speech detector.
	struct output_meter
	{
		word run{}, fraction{}, nonquiet_fraction{};
		struct result
		{
			word quiet{}, peak{}, gaps{}, nonquiet{};
			void publish(counters& stats) const
			{
				if (quiet) stats.add(device_quiet_us, quiet);
				if (nonquiet) stats.nonquiet_us.fetch_add(nonquiet, std::memory_order_relaxed);
				if (peak) stats.peak(device_peak_us, peak);
				if (gaps) stats.add(device_gaps, gaps);
			}
		};
		template<class Sample>
		result submitted(const std::uint8_t* buf, unsigned frames, unsigned channels, unsigned rate)
		{
			if (!channels || !rate) return {};
			const unsigned slice = std::max(1u, rate / 1000);
			unsigned quiet = 0, peak = 0, gaps = 0, nonquiet_frames = 0;
			while (frames)
			{
				const unsigned count = std::min(slice, frames);
				bool silent = true;
				constexpr float threshold = sizeof(Sample) == 2 ? 3.f : 0.0001f;
				for (unsigned i = 0; i < count * channels; ++i)
				{
					Sample value;
					std::memcpy(&value, buf + i * sizeof(Sample), sizeof(Sample));
					if (value > threshold || value < -threshold) { silent = false; break; }
				}
				if (silent)
				{
					const us scaled = us{count} * 1'000'000 + fraction;
					const auto duration = static_cast<word>(scaled / rate);
					fraction = static_cast<word>(scaled % rate);
					quiet += duration;
					const word before = run;
					run = std::min(run, 60'000'000u) + duration;
					peak = std::max(peak, run);
					gaps += before < 20'000 && run >= 20'000;
				}
				else
				{
					run = 0;
					nonquiet_frames += count;
				}
				buf += count * channels * sizeof(Sample);
				frames -= count;
			}
			// Count nonquiet slices in the same scan. The callback
			// publishes both durations only if submission succeeded.
			const us scaled = us{nonquiet_frames} * 1'000'000 + nonquiet_fraction;
			nonquiet_fraction = static_cast<word>(scaled % rate);
			return {quiet, peak, gaps, static_cast<word>(scaled / rate)};
		}
	};

	// A guest waiting on a graphics dependency may need the next MIX event
	// before its audio producer can finish. Bound the *combined* partial and
	// absent-writer holds in that case, not each hold separately. An
	// index-driven stream without a MIX subscriber keeps its prior policy.
	struct mix_dependency_budget
	{
		us until{};
		us observe(us now, us last_mix, us period, bool event_driven, bool frame_pending)
		{
			if (!until && event_driven && frame_pending && period)
			{
				const us age = now >= last_mix ? now - last_mix : 0;
				const us normal = std::min<us>(24'000, 4 * period);
				const us remaining = age < normal ? normal - age : 0;
				until = now + std::min<us>(24'000, std::max(std::min(period, us{6'000}), remaining));
			}
			return until;
		}
	};

	// A single decision for each guest block, rechecked without holding the
	// port mutex. The original due-time verdict is kept for comparison
	// with the result at MIX. Never wait on an intentionally written zero.
	struct writer_guard
	{
		struct history
		{
			word recent{}, complete{}, absent{}, misses{}, ahead_streak{};
			bool was_audible{}, onset_armed{};
			us retry{};
		};
		std::array<history, port_count> lanes{};
		word first_active{}, first_missing{}, protect{}, watched{};
		// The game can poll the shared read index instead of subscribing
		// to MIX events. A missed writer may be waiting for that index.
		bool short_probe{};
		// Port buffers carry 256 frames at 48 kHz. A returning stream can
		// have written zeros for seconds before its next nonzero block.
		word at_risk(word holes) const
		{
			word mask = holes & protect;
			for (unsigned i = 0; i < port_count; ++i)
			{
				const auto& h = lanes[i];
				if ((h.was_audible && h.absent < 16) || ((holes & (1u << i)) && h.onset_armed && h.complete >= 8))
					mask |= 1u << i;
			}
			return mask;
		}
		word last_sound() const
		{
			word sound = 0;
			for (unsigned i = 0; i < port_count; ++i)
				if (lanes[i].was_audible && !lanes[i].absent) sound |= 1u << i;
			return sound;
		}
		us opened{}, until{};
		bool probed{}, held{}, adaptive_single{}, repaying{}, thin_single{};
		us extra_after{};
		bool funded{}, supply_check{};
		// Whole-port holes can be waiting for the next index, even if
		// the preceding run had supplied hundreds of blocks. Learn only
		// from repeated long, completely fruitless polling waits. Never
		// shorten a partial mix, a new port's grace or a first miss.
		word failed_mask{}, failures{};
		us last_failure{};
		bool whole_poll{}, shortened{};

		void forget_failures()
		{
			failed_mask = failures = 0;
			last_failure = 0;
			whole_poll = shortened = false;
		}

		// Port numbers are reused across movie segments. Never attribute
		// another clip's sound or backoff to this writer.
		void restart_ports(word started)
		{
			for (unsigned i = 0; i < port_count; ++i)
				if (started & (1u << i)) lanes[i] = {};
			if (started) forget_failures();
			first_active &= ~started;
			first_missing &= ~started;
			protect &= ~started;
			watched &= ~started;
		}

		// A lone index-driven producer can return a whole batch just after
		// a stall. Do not advance through the first missing block until
		// it has had a bounded chance to finish. Never wait for a stream
		// that needs a MIX event, a ready successor or a shallow queue.
		bool check_single(us now, us queued, word active, word holes, word ahead, bool pressure_now,
			bool pending, counters& stats, bool trained = false, us earned_until = 0, us tick = 0, us funded_until = 0, us supply_until = 0)
		{
			if (!active || (active & (active - 1)) || holes != active ||
				pressure_now || (active & ahead)) return false;
			// An inFamous polling writer can return with no credit left.
			// Never append a new hold to an earned, funded or deep one.
			// The existing per-port failure backoff and first deadline
			// apply, including if a callback drains the queue mid-check.
			if (supply_check || (!probed && supply_until && !earned_until && !funded_until))
			{
				if (pending || queued < 36'000 || queued >= 65'000 || !tick || supply_until <= now ||
					tick >= queued - 30'000) return false;
				const us limit = (std::min)(queued - 30'000 - tick, queued < 47'000 ? tick / 2 : tick);
				repaying = supply_check = true;
				return check(now, queued, active, holes, ahead, false, false, stats, true,
					(std::min)(supply_until, now + limit), true);
			}
			if (queued < 65'000 || repaying)
			{
				// A live early-refill balance can finish an existing
				// check across a 10 ms drain. Never restart the clock.
				const bool low_depth = queued < 47'000;
				if (pending || queued < 40'000 || (low_depth && !tick)) return false;
				const bool ordinary = trained && earned_until > now && (!probed || repaying) &&
					(!low_depth || !probed || thin_single);
				if (!ordinary || funded)
				{
					if (funded_until <= now || (probed && !held)) return false;
					earned_until = funded_until;
				}
				if (!probed)
				{
					thin_single = queued < 47'000;
					if (thin_single) earned_until = (std::min)(earned_until, now + tick / 2);
					else if (tick && earned_until - now > tick) extra_after = now + tick;
				}
				repaying = true;
				const bool wait = check(now, queued, active, holes, ahead, false, false, stats, true, earned_until, true);
				if (wait && !ordinary) funded = true;
				return wait;
			}
			// The ordinary 10 ms limit stays in force until a proven
			// producer has resumed with four consecutive audible slots.
			// With ample reserve, allow at most ~one 60 Hz frame. Never
			// extend a deadline on a recheck or override failure backoff.
			if (!probed) adaptive_single = trained && !pending && queued >= 90'000;
			const us bound = adaptive_single && !pending ? 16'000 : 10'000;
			const us start = probed ? opened : now;
			return check(now, queued, active, holes, ahead, false, pending, stats, true, start + bound, true);
		}

		bool check(us now, us queued, word active, word holes, word ahead, bool pressure_now,
			bool pending, counters& stats, bool index_driven = false, us dependency_deadline = 0,
			bool single = false)
		{
			// Keep two complete 10 ms device callbacks and a guest block.
			// Recheck actual consumption instead of assuming the next
			// callback runs exactly 10 ms after this first observation.
			constexpr us floor = 26'000;
			if (!probed)
			{
				probed = true;
				first_active = active;
				first_missing = holes & active;
				if (!first_missing) return false;
				const bool whole = first_missing == active;
				stats.add(whole ? due_empty : due_partial);
				if (pending) stats.add(empty_with_signal);
				if (queued <= floor + 2'000) { stats.add(low); return false; }
				if (pressure_now) { stats.add(pressure); return false; }
				bool established = false, proven = false;
				word possible_start = 0;
				const word previous = active & last_sound();
				for (unsigned i = 0; i < port_count; ++i)
				{
					const word bit = 1u << i;
					const auto& h = lanes[i];
					if (!(first_missing & bit) || (ahead & bit) || h.absent || now < h.retry) continue;
					// A subsequent phrase can arrive just after its deadline.
					// Only probe an actual hole following a steady writer that
					// has carried sound. Never wait for written silence itself.
					if (single && h.complete < (adaptive_single || repaying ? 4u : 8u)) continue;
					if (!h.recent)
					{
						if (index_driven && h.onset_armed && h.complete >= 8 &&
							(single || (previous && !(holes & previous))))
							possible_start |= bit;
						continue;
					}
					established |= h.was_audible && h.complete >= 8;
					proven |= h.was_audible && !h.misses;
					protect |= bit;
				}
				const bool onset_only = !protect && possible_start;
				// An optional check must neither prolong an existing
				// hold nor put a later audible phrase into backoff.
				watched = protect;
				if (onset_only) protect = possible_start;
				if (!protect) { stats.add(backoff); return false; }
				// A previously silent track gets one opportunity at a phrase
				// boundary. More zeros cannot rearm it. Spend only queued
				// time above the callback floor and stop on wrap pressure.
				if (onset_only)
				{
					for (unsigned i = 0; i < port_count; ++i)
						if (possible_start & (1u << i)) lanes[i].onset_armed = false;
				}
				const bool alone = (previous & (previous - 1)) == 0;
				short_probe = index_driven && !onset_only && alone && !proven;
				us limit = short_probe ? 1'500 : (pending || whole || established) ? 120'000 : 32'000;
				if (onset_only) limit = std::min<us>(queued - floor, 60'000);
				whole_poll = index_driven && !single && whole && !onset_only && (active & (active - 1)) &&
					!(ahead & active) && watched;
				if (whole_poll && failed_mask == active && failures >= 2 && now >= last_failure &&
					now - last_failure <= 30'000'000 && limit > 12'000 && queued > 32'000)
				{
					limit = 12'000;
					shortened = true;
				}
				opened = now;
				until = now + std::min(limit, queued - 20'000);
			}
			// Once armed, a graphics/MIX dependency can only shorten this
			// deadline. Clearing the label or changing queue depth cannot
			// reopen a spent hold.
			// A polling group with all writers silent may itself be
			// holding up the guest's next graphics signal. Bound even
			// the first such hold. Never shorten a partial refill here.
			if (pending && whole_poll && holes == active && until > opened + 24'000)
			{
				until = opened + 24'000;
				shortened = true;
			}
			if (dependency_deadline && until) until = std::min(until, dependency_deadline);
			if (active != first_active || pressure_now || queued <= floor || now >= until)
			{
				protect = 0;
				return false;
			}
			protect &= holes & ~ahead;
			if (!protect) return false;
			held = true;
			return true;
		}

		void finish(us now, word active, word holes, word sound, counters& stats, word ready_successor = 0)
		{
			const bool same = probed && active == first_active;
			const word returned = same && held ? first_missing & ~holes & sound : 0;
			if (held)
			{
				const auto elapsed = static_cast<word>(std::min<us>(now >= opened ? now - opened : 0, 1'000'000));
				if (supply_check)
				{
					auto& detail = uwp_protected_park::audio_detail;
					detail.thin_waits.fetch_add(1, std::memory_order_relaxed);
					if (returned) detail.thin_returns.fetch_add(1, std::memory_order_relaxed);
				}
				if (funded)
				{
					auto& detail = uwp_protected_park::audio_detail;
					detail.funded_waits.fetch_add(1, std::memory_order_relaxed);
					if (returned) detail.funded_returns.fetch_add(1, std::memory_order_relaxed);
				}
				if (thin_single || (extra_after && now > extra_after))
				{
					auto& detail = uwp_protected_park::audio_detail;
					detail.single_probes.fetch_add(1, std::memory_order_relaxed);
					if (returned) detail.single_rescues.fetch_add(1, std::memory_order_relaxed);
				}
				if (shortened) stats.shortened.fetch_add(1, std::memory_order_relaxed);
				if (same && (returned || (whole_poll && holes != active))) forget_failures();
				else if (same && whole_poll && holes == active && !ready_successor &&
					(elapsed >= 30'000 || (shortened && elapsed >= 12'000)))
				{
					const bool recent = failed_mask == active && now >= last_failure && now - last_failure <= 30'000'000;
					failures = recent ? std::min(2u, failures + 1) : 1u;
					failed_mask = active;
					last_failure = now;
				}
				stats.add(waited);
				stats.add(spent_us, elapsed);
				stats.peak(peak_us, elapsed);
				if (returned) stats.add(returned_sound);
				if (same && !holes) stats.add(first_missing == active ? filled_empty : filled_partial);
			}
			bool masked = false;
			for (unsigned i = 0; i < port_count; ++i)
			{
				const word bit = 1u << i;
				auto& h = lanes[i];
				if (!(active & bit)) { h = {}; continue; }
				const unsigned base = ports + i * stride;
				stats.add(base + running);
				if (holes & bit)
				{
					stats.add(base + missing);
					masked |= h.was_audible && sound != 0;
					h.complete = 0;
					h.ahead_streak = 0;
					if (h.absent != UINT32_MAX) ++h.absent;
					if (same && held && (watched & bit))
					{
						// An event-driven producer may require the next MIX.
						// One missed probe backs off that port alone.
						h.retry = now + (250'000ull << h.misses);
						h.misses = std::min(h.misses + 1, 3u);
					}
				}
				else
				{
					if (sound & bit)
					{
						h.onset_armed = true;
						stats.add(base + audible);
						if (returned & bit) stats.add(base + recovered);
						if (h.was_audible && h.absent)
						{
							stats.add(base + interrupted);
							stats.peak(base + longest, h.absent);
						}
					}
					h.was_audible = (sound & bit) != 0;
					h.absent = 0;
					h.complete = std::min(h.complete + 1, 1024u);
					// A failed hold can suppress recovery for up to two seconds,
					// even after an independent writer has resumed. Re-arm only
					// after four consecutive audible slots with a supplied next
					// slot. Event-dependent or silent ports keep their backoff.
					h.ahead_streak = (sound & ready_successor & bit) ?
						std::min(h.ahead_streak + 1, 4u) : 0u;
					if (h.ahead_streak == 4)
					{
						h.retry = 0;
						h.misses = 0;
					}
					if ((returned & bit) || h.complete >= 188) h.misses = 0;
				}
				if (sound & bit) h.recent = 12;
				else if (h.recent) --h.recent;
			}
			if (masked) stats.add(lost_over_music);
			first_active = first_missing = protect = watched = 0;
			opened = until = extra_after = 0;
			supply_check = funded = thin_single = false;
			probed = held = short_probe = whole_poll = shortened = adaptive_single = repaying = false;
		}
	};
}
