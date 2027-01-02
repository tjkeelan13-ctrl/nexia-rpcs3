#pragma once

#include "uwp_lbp_online.h"
#include "uwp_guest_trace.h"
#include "uwp_spu_defaults.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>

namespace uwp_pacing
{
	using us = std::uint64_t;
	using word = std::uint32_t;
	inline std::atomic<bool> standard{}, active{};
	// Orthogonal launch-time A/B controls. Balanced is deliberately
	// conservative: avoid the .55 bulk notification path and request
	// audio assistance only for an actually late current slot.
	enum class assist_mode : unsigned { balanced, legacy, bulk, legacy_bulk };
	inline std::atomic<assist_mode> selected_assist{assist_mode::balanced}, session_assist{assist_mode::balanced};
	inline constexpr const char* assist_label(assist_mode mode)
	{
		switch (mode)
		{
		case assist_mode::legacy: return "Legacy";
		case assist_mode::bulk: return "Balanced + bulk";
		case assist_mode::legacy_bulk: return "Legacy + bulk";
		default: return "Balanced";
		}
	}
	inline constexpr assist_mode parse_assist(std::string_view value)
	{
		for (auto mode : {assist_mode::legacy, assist_mode::bulk, assist_mode::legacy_bulk})
			if (value == assist_label(mode)) return mode;
		return assist_mode::balanced;
	}
	inline constexpr bool bulk_enabled(assist_mode mode)
	{
		return mode == assist_mode::bulk || mode == assist_mode::legacy_bulk;
	}
	inline constexpr bool demand_driven(assist_mode mode)
	{
		return mode == assist_mode::balanced || mode == assist_mode::bulk;
	}
	inline constexpr bool audio_needed(assist_mode mode, word risk, word holes, bool writing)
	{
		return demand_driven(mode) ? (risk & holes) != 0 || writing : risk != 0;
	}
	// Progress counters outlive a game. A previous cache writer may finish
	// during the next session. Never reset active counts at a frame boundary.
	alignas(64) inline std::atomic<word> foreground_reads{}, completed_reads{};
	alignas(64) inline std::atomic<word> active_writes{}, completed_chunks{}, write_sequence{};
	inline std::atomic<word> slow_reads_alone{}, cache_yields{};
	inline std::atomic<us> slow_reads_with_write{}, written_chunks{};

	// Keep each count and peak together so a frame cannot take only one.
	inline void record_io_peak(std::atomic<us>& pair, us elapsed)
	{
		const auto duration = static_cast<word>((std::min)(elapsed, us{UINT32_MAX}));
		auto prior = pair.load(std::memory_order_relaxed);
		while (!pair.compare_exchange_weak(prior,
			(((prior >> 32) + 1) << 32) | (std::max)(static_cast<word>(prior), duration),
			std::memory_order_relaxed)) {}
	}

	inline std::array<word, 6> take_io_sample()
	{
		const auto reads = slow_reads_with_write.exchange(0, std::memory_order_relaxed);
		const auto writes = written_chunks.exchange(0, std::memory_order_relaxed);
		const auto overlap = static_cast<word>(reads >> 32);
		return {slow_reads_alone.exchange(0, std::memory_order_relaxed) + overlap, overlap,
			static_cast<word>(reads), static_cast<word>(writes >> 32), static_cast<word>(writes),
			cache_yields.exchange(0, std::memory_order_relaxed)};
	}

	// Only the synchronous WriteFile call counts as overlap. Publish every
	// return, including short writes, before dropping the active count.
	template <typename Write, typename Clock>
	inline bool write_cache_chunk(Write write, Clock now)
	{
		const us start = now();
		active_writes.fetch_add(1);
		const bool complete = write();
		write_sequence.fetch_add(1);
		active_writes.fetch_sub(1);
		if (complete)
		{
			record_io_peak(written_chunks, now() - start);
			completed_chunks.fetch_add(1, std::memory_order_relaxed);
		}
		return complete;
	}

	inline void record_read(us duration);
	// Count actual guest reads, including time queued on the mount. Release
	// before emulated drive timing. Early returns only retire the live count.
	class read_activity
	{
		bool active_read;
		word before{};
	public:
		explicit read_activity(bool reading = true) : active_read(reading)
		{
			if (active_read)
			{
				before = write_sequence.load();
				foreground_reads.fetch_add(1, std::memory_order_relaxed);
			}
		}
		read_activity(const read_activity&) = delete;
		read_activity& operator=(const read_activity&) = delete;
		void finish()
		{
			if (!active_read) return;
			active_read = false;
			foreground_reads.fetch_sub(1, std::memory_order_relaxed);
		}
		void complete(us duration)
		{
			if (!active_read) return;
			if (duration >= 20'000)
			{
				// A write may start and finish entirely inside the guest read,
				// or remain in flight across multiple frame boundaries.
				if (active_writes.load() || write_sequence.load() != before)
					record_io_peak(slow_reads_with_write, duration);
				else
					slow_reads_alone.fetch_add(1, std::memory_order_relaxed);
			}
			finish();
			completed_reads.fetch_add(1, std::memory_order_relaxed);
			record_read(duration);
		}
		~read_activity() { finish(); }
	};

	// Poll from the existing saver wakeup. The read counter catches even a
	// completed burst between polls, without adding clocks to guest reads.
	struct cache_read_window
	{
		static constexpr us quiet_us = 2'000'000, interval_us = 60'000'000;
		word reads = completed_reads.load(std::memory_order_relaxed);
		us since{};

		void poll(us now)
		{
			const word count = completed_reads.load(std::memory_order_relaxed);
			if (!since || now < since || count != reads || foreground_reads.load(std::memory_order_relaxed))
				since = now;
			reads = count;
		}

		bool ready(us now, us last_attempt) const
		{
			return since && now >= since && now - since >= quiet_us &&
				now >= last_attempt && now - last_attempt >= interval_us &&
				!foreground_reads.load(std::memory_order_relaxed) &&
				reads == completed_reads.load(std::memory_order_relaxed);
		}
	};

	// Only the background writer waits, always outside the Vulkan lock.
	// After a burst, require a quiet tail before issuing another chunk.
	// Expiry abandons the scratch file and preserves the old snapshot.
	struct cache_write_budget
	{
		static constexpr word quantum_us = 4'000, quiet_ticks = 100'000 / quantum_us;
		static constexpr word max_ticks = 2'000'000 / quantum_us;
		word remaining = max_ticks;
		word reads = completed_reads.load(std::memory_order_relaxed);
		bool deferred{};

		template <typename Running, typename Urgent, typename Sleep>
		bool yield_to_reads(Running running, Urgent urgent, Sleep sleep)
		{
			word tail = 0;
			while (!deferred && running())
			{
				const word count = completed_reads.load(std::memory_order_relaxed);
				if (count != reads || foreground_reads.load(std::memory_order_relaxed) || urgent())
					tail = quiet_ticks;
				reads = count;
				if (!tail) return true;
				if (!remaining) break;
				--tail;
				--remaining;
				cache_yields.fetch_add(1, std::memory_order_relaxed);
				sleep(quantum_us);
			}
			deferred = true;
			return false;
		}
	};

	inline std::atomic<word> read_peak{};
	// Count short reads in the same atomic as their aggregate duration.
	// A submission cannot take the duration and leave its count behind.
	inline std::atomic<us> short_reads{};
	// Cumulative counters. Sample differences on submission as with audio.
	inline std::atomic<word> stamp_exits{}, short_monitors{}, late_timers{};
	inline std::atomic<word> extra_checks{}, extra_hits{};
	// Single RSX consumer. Low 32 bits hold the local label, high 32 the
	// first overlapping SPU write's timestamp. Never export the address.
	alignas(64) inline std::atomic<us> watched_label{};
	alignas(64) inline std::atomic<word> label_signals{}, probes{}, probe_hits{};
	inline std::atomic<word> reservation_wakes{}, ppu_prompts{};
	inline std::atomic<word> spurs_prompts{}, handoffs{};

	inline constexpr us sync_target = 30'000;

	// Per-run differences, never guest memory, register values or samples.
	enum measure : unsigned
	{
		poll_blocks, deadline_risk, short_holds, index_notifications,
		worker_checks, worker_changes, registration_races, audio_prompts,
		starved, starved_wait, quiet_writes, late_releases, measure_count
	};
	using measures = std::array<word, measure_count>;
	inline std::array<std::atomic<word>, measure_count> totals{};
	inline void record(measure which)
	{
		totals[which].fetch_add(1, std::memory_order_relaxed);
	}
	inline measures read_measures()
	{
		measures out{};
		for (unsigned i = 0; i < out.size(); ++i) out[i] = totals[i].load(std::memory_order_relaxed);
		return out;
	}

	// Open one short handoff window before a previously audible port
	// runs dry. No worker has to wait for the next graphics semaphore.
	alignas(64) inline std::atomic<us> audio_deadline{};
	inline void need_audio(us now)
	{
		if (!active.load(std::memory_order_relaxed)) return;
		audio_deadline.store(now + 6'000, std::memory_order_relaxed);
		record(deadline_risk);
	}
	inline bool audio_pending(us now)
	{
		const auto deadline = audio_deadline.load(std::memory_order_relaxed);
		return now < deadline && deadline - now <= 6'000 && active.load(std::memory_order_relaxed);
	}

	// One mixer thread owns the hint. Keep it alive while rechecking
	// an overdue slot. Expiry still covers a preempted or stopped mixer.
	inline void update_audio(us now, bool needed)
	{
		const auto deadline = audio_deadline.load(std::memory_order_relaxed);
		if (!needed)
		{
			if (deadline) audio_deadline.store(0, std::memory_order_relaxed);
		}
		else if (deadline <= now + 1'000 || deadline > now + 6'000)
		{
			need_audio(now);
		}
	}

	// The first probe remains shared with the .47 handoff path. Give
	// short, productive lines a chance to complete after registration
	// before Windows rounds a 100 us park to a full timer tick. Limit
	// extra residency to 1.2 ms per worker per 33 ms, with a cold miss
	// throttle so an idle worker goes back to sleep.
	struct dispatch_budget
	{
		us refresh{}, retry_at{};
		word last_line{}, remaining{};
		word previous_line{}, boot{}, redirects{};
		bool take(us now, word address, bool pressure, bool retarget = false)
		{
			// A notifier miss does not predict a miss on the reservation
			// stamp. Both probes draw on the same per-worker time limit.
			if (!pressure || !address || (!retarget && now < retry_at)) return false;
			if (now >= refresh)
			{
				remaining = 24;
				redirects = 4;
				refresh = now + 33'333;
			}
			if (!remaining) return false;
			--remaining;
			return true;
		}
		void finish(us now, word line, bool changed, word epoch = 0)
		{
			// A missed B after a productive A used to suppress A for
			// another millisecond. Remember only the immediately preceding
			// success, on this worker and within this game.
			previous_line = !changed && last_line != line && boot == epoch &&
				now >= retry_at && now - retry_at <= 1'000 ? last_line : 0;
			retry_at = changed ? now : now + (line == last_line ? 250 : 1'000);
			last_line = changed ? line : 0;
			boot = epoch;
		}
	};
	inline thread_local dispatch_budget dispatch{};

	inline bool signal_pending()
	{
		const auto label = watched_label.load(std::memory_order_relaxed);
		return label && !(label >> 32);
	}

	// Lower bits encode temporary reservation locks. The outer SPU
	// check, not this hint, decides whether the reservation was lost.
	inline constexpr bool stamp_changed(us expected, us current)
	{
		return ((expected ^ current) & ~us{127}) != 0;
	}

	// On the tested LBP2 disc the RSX spends most of a frame waiting for
	// the first producer. Never give all six SPUs a busy-wait loop. Let a
	// single already waiting SPU recheck registered lines between short
	// hardware waits. The original notification and LR checks remain final.
	inline std::atomic<bool> assist_lbp2{};

	// An accepted MIX can be followed by a full queue even when the
	// current block has all its tags. A full queue in nearby mixer
	// periods signals that the guest consumer needs CPU, independently
	// of the existing 6 ms hint for a producer missing a block.
	inline std::atomic<us> mix_backlog_until{};
	inline void note_full_mix(us now, bool recent)
	{
		if (recent && assist_lbp2.load(std::memory_order_relaxed))
			mix_backlog_until.store(now + 16'000, std::memory_order_relaxed);
	}

	inline bool graphics_audio_pressure(us now)
	{
		const auto until = mix_backlog_until.load(std::memory_order_relaxed);
		return audio_pending(now) || (now < until && until - now <= 16'000 &&
			assist_lbp2.load(std::memory_order_relaxed));
	}

	// LBP3 also has repeated late SPU label writes. Let a worker return to
	// its own productive line without enabling LBP2's peer scans, stamp
	// prediction, always-on reservation assistance or compiler policy.
	inline std::atomic<bool> redirect_late_writers{};
	// Graphics scheduling only. Do not opt in to LBP-specific RSX or
	// guest reservation behavior when sharing the compilation policy.
	inline std::atomic<bool> prioritize_scene{};
	// Cumulative counters. No guest address, generation or thread ID is
	// exported. A claimed notification need not unblock the guest.
	inline std::atomic<word> peer_scans{}, peer_wakes{}, stamp_parks{}, stamp_rechecks{}, stamp_hits{};

	// A single slow scene change must not enable assistance. The RSX
	// samples known non-flip handoffs, and publishes a short deadline to
	// workers only after several delayed writes in the last eight waits.
	struct writer_pressure
	{
		us previous{};
		word recent{};
		std::atomic<us> until{}, next_scan{};

		void reset()
		{
			previous = recent = 0;
			until.store(0, std::memory_order_relaxed);
			next_scan.store(0, std::memory_order_relaxed);
		}

		void observe(us now, us before, bool known)
		{
			if (now < previous || now - previous > 150'000) recent = 0;
			previous = now;
			recent = ((recent << 1) | (known && before >= 20'000 && before <= 100'000)) & 255u;
			until.store(std::popcount(recent) >= 3 ? now + 100'000 : 0, std::memory_order_relaxed);
		}

		bool pending(us now) const
		{
			const us limit = until.load(std::memory_order_relaxed);
			return now < limit && limit - now <= 100'000;
		}

		// A worker already about to wait can relay a committed change to
		// a parked peer. Inspect only VM metadata, never the guest mapping.
		// Exactly one generation must have completed, the slot must still
		// match, and the VM must grant the notifier. No background poller.
		template<typename Slots, typename Load, typename Notify>
		void relay(us now, const Slots& slots, Load load, Notify notify)
		{
			us due = next_scan.load(std::memory_order_relaxed);
			if (now < due || !next_scan.compare_exchange_strong(due, now + 50, std::memory_order_relaxed)) return;
			const word first = peer_scans.fetch_add(1, std::memory_order_relaxed);
			for (word i = 0; i < slots.size(); ++i)
			{
				const auto& slot = slots[(first + i) % slots.size()];
				const us key = slot.key.load(std::memory_order_acquire);
				if (!key) continue;
				const word line = static_cast<word>(key), stamp = static_cast<word>(key >> 32);
				if (!line || ((line | stamp) & 127u)) continue;
				if (static_cast<word>(load(line)) != stamp + 128u ||
					slot.key.load(std::memory_order_acquire) != key) continue;
				if (notify(line, stamp))
				{
					peer_wakes.fetch_add(1, std::memory_order_relaxed);
					return;
				}
			}
			// If there was nothing to wake, back off across all workers.
			due = now + 50;
			next_scan.compare_exchange_strong(due, now + 250, std::memory_order_relaxed);
		}
	};
	alignas(64) inline writer_pressure writers;

	// Keep a local, lossy prediction only. Two recent stamp exits on the
	// same worker teach its next short probe to watch the generation,
	// rather than the possibly deferred notification. A miss disarms it.
	struct stamp_prediction
	{
		us until{};
		word epoch{}, signature{}, credit{};
		static constexpr word hash(word line) { return ((line >> 7) ^ (line >> 19)) & 4095u; }
		bool matches(us now, word boot, word line) const
		{
			return now < until && until - now <= 100'000 && boot == epoch && signature == hash(line);
		}
		void learn(us now, word boot, word line)
		{
			credit = matches(now, boot, line) ? 1u : 0u;
			signature = hash(line);
			epoch = boot;
			until = now + 100'000;
		}
		void finish(bool hit)
		{
			if (!hit) credit = 0;
			stamp_rechecks.fetch_add(1, std::memory_order_relaxed);
			if (hit) stamp_hits.fetch_add(1, std::memory_order_relaxed);
		}
	};
	inline thread_local stamp_prediction predicted;
	// Use the same scheduler for other games when repeated SPU writes
	// actually hold up the renderer. Only the RSX thread samples history.
	// Keep the launch policy and recent history in a single atomic word.
	struct reservation_pressure
	{
		static constexpr word learn = 64, enabled = 32, history_mask = 31;
		static constexpr word allow_late = 128, temporary = 256;
		std::atomic<word> state{};
		void reset(bool initial, bool automatic, bool late = false)
		{
			state.store((initial ? enabled : 0u) | (automatic ? learn : 0u) | (late ? allow_late : 0u),
				std::memory_order_relaxed);
		}
		void observe(us before)
		{
			word old = state.load(std::memory_order_relaxed);
			if (!(old & learn)) return;
			const word history = ((old << 1) | (before > 20'000)) & history_mask;
			const auto delayed = std::popcount(history);
			const bool on = delayed >= 4 || (delayed >= 2 && (old & enabled));
			const word next = (old & allow_late) | learn | history | (on ? enabled : 0u);
			if (old != next) state.compare_exchange_strong(old, next, std::memory_order_relaxed);
		}
	};
	alignas(64) inline reservation_pressure label_pressure;
	inline bool reservation_adaptive()
	{
		return (label_pressure.state.load(std::memory_order_relaxed) &
			(reservation_pressure::enabled | reservation_pressure::temporary)) != 0;
	}
	enum assist_stat : unsigned
	{
		attempts, ready, scans, elapsed_us, stamp_wakes,
		cooldown_skips, redirected_checks, redirected_hits, registry_retries, registry_recovered,
		generation_retries, generation_hits, direct_monitors, direct_changes, budget_skips,
		reclaimed_slices, relay_checks, relay_wakes, relay_limited,
		line_checks, line_resumes, line_data_only, line_scans, line_elapsed_us, line_budget_skips,
		heap_candidates, heap_checks, heap_resumes, heap_signals, heap_stamps, heap_elapsed_us,
		label_parks, label_park_time, label_unchanged, other_parks,
		stat_count
	};
	using assist_sample = std::array<word, stat_count>;
	inline std::array<std::atomic<word>, stat_count> assist_counts{};
	// Charge each long pure LR park to the phase where it started.
	// Wall time can overlap across workers. A missing notifier change is
	// only a hint, since callbacks can return early on a data-only write.
	inline void record_lr_park(bool pending, us elapsed, bool unchanged)
	{
		if (elapsed < 1'000 || elapsed > 30'000'000) return;
		assist_counts[pending ? label_parks : other_parks].fetch_add(1, std::memory_order_relaxed);
		if (!pending) return;
		assist_counts[label_park_time].fetch_add(static_cast<word>(elapsed), std::memory_order_relaxed);
		if (unchanged) assist_counts[label_unchanged].fetch_add(1, std::memory_order_relaxed);
	}
	inline assist_sample assist_snapshot()
	{
		assist_sample out{};
		for (unsigned i = 0; i < stat_count; ++i) out[i] = assist_counts[i].load(std::memory_order_relaxed);
		return out;
	}

	// The notifier is shared and may not be signalled on a stamp-only
	// update. Monitor the generation itself on alternating slices. Keep
	// the notifier for data-only writes, including ordinary DMA. Neither
	// a spurious wake nor a temporary lock completes the guest wait.
	template<typename Load, typename Watch, typename Notify>
	inline void monitor_reservation(word turn, word duration, us stamp, Load load, Watch watch, Notify notify)
	{
		if (turn & 1)
		{
			notify(duration);
			return;
		}
		const auto observed = load();
		if (stamp_changed(stamp, observed)) return;
		watch(observed, duration);
		assist_counts[direct_monitors].fetch_add(1, std::memory_order_relaxed);
		if (stamp_changed(stamp, load()))
			assist_counts[direct_changes].fetch_add(1, std::memory_order_relaxed);
	}

	struct reservation_assist
	{
		static constexpr word slice = 50;
		static constexpr word credits = 100; // 5 ms shared per 33.33 ms
		// A miss used to silence all six workers for up to 2 ms. Keep a
		// cooldown per bucket instead. Aliases only share scheduling hints.
		// Keep only a generation hint. No guest address or data is retained.
		struct history
		{
			us next{}, stamp{};
			word misses{};
			bool productive{};
		};
		static constexpr word bucket(word line)
		{
			const word x = line >> 7;
			return (x ^ (x >> 4) ^ (x >> 9) ^ (x >> 15) ^ (x >> 21)) & 15u;
		}
		std::array<history, 16> lines{};
		// Another bucket may use at most 1.2 ms *of* the shared budget
		// while the preceding miss is cooling down, even on rotating lines.
		static constexpr word redirect_limit = 24;
		std::atomic_flag owned = ATOMIC_FLAG_INIT;
		us refill{}, redirect_until{};
		word remaining{}, redirects_left{}, spare_us{}, reclaim_left{};
		std::atomic<us> next_prompt{}, next_relay{};
		std::atomic<word> generation{};
		word observed{};
		struct release_guard
		{
			std::atomic_flag& flag;
			~release_guard() { flag.clear(std::memory_order_release); }
		};

		// The worker owning the flag resets its budget on the next use.
		void reset()
		{
			generation.fetch_add(1, std::memory_order_relaxed);
			next_prompt.store(0, std::memory_order_relaxed);
			next_relay.store(0, std::memory_order_relaxed);
		}

		// Even an unchanged PUTLLC may advance the reservation generation.
		// At most one extra notification per 125 us across all writers.
		bool prompt(us now)
		{
			us due = next_prompt.load(std::memory_order_relaxed);
			return now >= due && next_prompt.compare_exchange_strong(due, now + 125, std::memory_order_relaxed);
		}

		// Only relay an observed generation change to other registered
		// readers of this line. A notification is just a reason to retry.
		// Keep this cap independent of the producer's prompt budget.
		template<typename Slots, typename Clock, typename Notify>
		void relay(word line, us stamp, us observed_stamp, const Slots& slots, Clock clock, Notify notify)
		{
			if (!line || !stamp_changed(stamp, observed_stamp)) return;
			word readers = 0;
			for (const auto& slot : slots)
			{
				const word entry = static_cast<word>(slot.load());
				if ((entry & ~127u) == line) readers += entry & 127u;
				if (readers >= 2) break;
			}
			if (readers < 2) return;
			assist_counts[relay_checks].fetch_add(1, std::memory_order_relaxed);
			const us now = clock();
			us due = next_relay.load(std::memory_order_relaxed);
			if (now < due || !next_relay.compare_exchange_strong(due, now + 125, std::memory_order_relaxed))
				assist_counts[relay_limited].fetch_add(1, std::memory_order_relaxed);
			else if (notify())
				assist_counts[relay_wakes].fetch_add(1, std::memory_order_relaxed);
		}

		// A plain store may leave the generation and notifier unchanged. On
		// hosts without the dedicated LR checker, one registered waiter can
		// monitor its *own* two cache lines and check peers before parking.
		// Never retain a guest pointer, line number or data beyond the call.
		enum class line_status { same, metadata, data, retry, notified };
		enum class line_source { none, direct, heap };
		static constexpr line_source source(word line)
		{
			if (!line || (line & 127u)) return line_source::none;
			if (line < 0x2000'0000u || (line >> 28) == 0xd) return line_source::direct;
			// The allocator may replace these mappings while we sleep.
			// Monitor only the permanent VM notifier and stamp for them.
			return line < 0xc000'0000u ? line_source::heap : line_source::none;
		}
		static constexpr word line_slice = 32;
		static constexpr word line_turns = 64; // up to 2.048 ms per park
		// Keep the common helper available to peers. A quiet heap can use
		// 128 us, rising to 384 us only after a productive handoff.
		static constexpr word heap_cold = 4, heap_hot = 12;
		static constexpr word line_credits = 12'000 / line_slice; // shared across SPUs
		us line_refill{};
		word line_left{}, line_epoch{};
		std::array<bool, 16> heap_productive{};

		template<typename Slots, typename Clock, typename Pending, typename Probe, typename Monitor, typename Scan>
		bool observe_line(word line, const Slots& slots, Clock clock, Pending pending, Probe probe, Monitor monitor, Scan scan)
		{
			const auto where = source(line);
			if (where == line_source::none) return false;
			const bool heap = where == line_source::heap;
			if (heap) assist_counts[heap_candidates].fetch_add(1, std::memory_order_relaxed);
			if (owned.test(std::memory_order_relaxed) ||
				owned.test_and_set(std::memory_order_acquire)) return false;
			release_guard guard{owned};
			const us start = clock();
			if (!pending(start)) return false;
			const word epoch = generation.load(std::memory_order_relaxed);
			if (epoch != line_epoch || start >= line_refill)
			{
				heap_productive = {};
				line_epoch = epoch;
				line_left = line_credits;
				line_refill = start + 33'333;
			}
			if (!line_left)
			{
				assist_counts[line_budget_skips].fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			bool registered = false;
			word readers = 0;
			for (const auto& slot : slots)
			{
				const word entry = static_cast<word>(slot.load());
				if (!(entry & ~127u) || !(entry & 127u)) continue;
				registered |= (entry & ~127u) == line;
				readers += entry & 127u;
				if (registered && readers >= 2) break;
			}
			if (!registered || readers < 2) return false;

			auto& productive = heap_productive[bucket(line)];
			const word limit = std::min(line_left, heap ? (productive ? heap_hot : heap_cold) : line_turns);
			const us until = std::min(line_refill, start + limit * line_slice);
			word turns = 0, passes = 0;
			auto status = line_status::same;
			for (; turns < limit; )
			{
				const us now = clock();
				if (now + line_slice > until || epoch != generation.load(std::memory_order_relaxed) || !pending(now)) break;
				status = probe();
				if (status != line_status::same) break;
				// Pay even on a spurious or immediate return. Alternate the
				// two host halves on direct RAM or the two VM signals on heaps.
				--line_left;
				monitor((turns++ & 1u) * 64u);
				status = probe();
				const us after = clock();
				// A full fourth slice can land exactly on the deadline. Scan
				// halfway through a cold heap wait so we also catch plain stores.
				const bool check_peers = (turns & 3u) == (heap ? 2u : 0u);
				if ((status == line_status::data || (status == line_status::same && check_peers)) &&
					after < until && epoch == generation.load(std::memory_order_relaxed) && pending(after))
				{
					scan();
					++passes;
					if (status == line_status::same) status = probe();
				}
				if (status != line_status::same) break;
			}
			if (turns)
			{
				const us elapsed = clock() - start;
				// Scheduler delays and peer checks can cost more than the
				// requested waits. Debit any overrun from this window too.
				const us charged = turns * line_slice;
				if (elapsed > charged)
					line_left -= static_cast<word>(std::min<us>(line_left, 1 + (elapsed - charged - 1) / line_slice));
				if (heap)
				{
					productive = status == line_status::notified || status == line_status::metadata;
					assist_counts[heap_checks].fetch_add(1, std::memory_order_relaxed);
					if (productive)
					{
						assist_counts[heap_resumes].fetch_add(1, std::memory_order_relaxed);
						assist_counts[status == line_status::notified ? heap_signals : heap_stamps].fetch_add(1, std::memory_order_relaxed);
					}
					assist_counts[heap_elapsed_us].fetch_add(static_cast<word>(elapsed), std::memory_order_relaxed);
				}
				else
				{
					assist_counts[line_checks].fetch_add(1, std::memory_order_relaxed);
					if (status == line_status::data || status == line_status::metadata)
						assist_counts[line_resumes].fetch_add(1, std::memory_order_relaxed);
					if (status == line_status::data) assist_counts[line_data_only].fetch_add(1, std::memory_order_relaxed);
					assist_counts[line_scans].fetch_add(passes, std::memory_order_relaxed);
					assist_counts[line_elapsed_us].fetch_add(static_cast<word>(elapsed), std::memory_order_relaxed);
				}
			}
			return status != line_status::same;
		}

		template<typename Clock, typename Pending, typename Changed, typename Monitor, typename Scan>
		bool check(word line, Clock clock, Pending pending, Changed changed, Monitor monitor, Scan scan, us stamp = 0)
		{
			if (!line || !pending() || owned.test(std::memory_order_relaxed) ||
				owned.test_and_set(std::memory_order_acquire)) return false;
			release_guard guard{owned};
			const word epoch = generation.load(std::memory_order_relaxed);
			if (epoch != observed)
			{
				observed = epoch;
				refill = redirect_until = remaining = redirects_left = 0;
				lines = {};
			}
			const us start = clock();
			auto& h = lines[bucket(line)];
			// Many workers can wait in one bucket. A miss on a previous
			// generation should not park the next handoff for up to 2 ms.
			// Aliasing can only spend a short retry from the existing budget.
			const bool retry = start < h.next && stamp_changed(h.stamp, stamp);
			if (start < h.next && !retry)
			{
				assist_counts[cooldown_skips].fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (start >= refill)
			{
				refill = start + 33'333;
				remaining = credits;
				spare_us = 0;
				reclaim_left = credits;
				redirects_left = redirect_limit;
			}
			// Reserve each complete slice before waiting.
			const bool redirected = !retry && start < redirect_until;
			const word available = (redirected || retry) ? std::min(remaining, redirects_left) : remaining;
			const word count = std::min(available, retry ? 2u : (h.productive ? 8u : 4u));
			if (!count)
			{
				assist_counts[budget_skips].fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			const us until = std::min(refill, start + count * slice);
			word passes = 0;
			const word initial = remaining;
			bool hit = changed();
			for (word i = 0; !hit && i < count && pending() && clock() < until; ++i)
			{
				--remaining;
				monitor(slice);
				hit = changed();
				// Ordinary guest stores can change data without changing a
				// counter. Reuse LV2's bounded scan of registered lines.
				if (!hit && (i & 1) && pending() && clock() < until)
				{
					scan();
					++passes;
					hit = changed();
				}
			}
			const us end = clock();
			h.stamp = stamp;
			h.productive = hit;
			h.misses = hit ? 0u : std::min(4u, h.misses + 1);
			h.next = end + (hit ? 0u : 125u << h.misses);
			redirect_until = hit ? 0 : h.next;
			if ((redirected || retry) && initial != remaining)
			{
				redirects_left -= initial - remaining;
				assist_counts[retry ? generation_retries : redirected_checks].fetch_add(1, std::memory_order_relaxed);
				if (hit) assist_counts[retry ? generation_hits : redirected_hits].fetch_add(1, std::memory_order_relaxed);
			}
			// A successful handoff often uses a fraction of a slice. Bank
			// unused time only after a hit, charging elapsed time including
			// scans and at least 10 us per probe. At most 100 extra slices,
			// even on immediate wakes. Never restore the redirect allowance.
			const word spent = initial - remaining;
			if (hit && reclaim_left && end - start < spent * slice)
			{
				const word used = std::max(spent * 10u, static_cast<word>(end - start));
				spare_us += spent * slice - used;
				const word refund = std::min(reclaim_left, spare_us / slice);
				if (refund)
				{
					spare_us -= refund * slice;
					reclaim_left -= refund;
					remaining += refund;
					assist_counts[reclaimed_slices].fetch_add(refund, std::memory_order_relaxed);
				}
			}
			assist_counts[attempts].fetch_add(1, std::memory_order_relaxed);
			if (hit) assist_counts[ready].fetch_add(1, std::memory_order_relaxed);
			assist_counts[scans].fetch_add(passes, std::memory_order_relaxed);
			assist_counts[elapsed_us].fetch_add(static_cast<word>(end - start), std::memory_order_relaxed);
			return hit;
		}
	};
	alignas(64) inline reservation_assist helper;

	// Several SPUs can lose both attempts to claim the first free slot.
	// Make one last bounded pass from the opposite end. Join only the
	// exact address + data hash, never a stale slot or saturated count.
	template<typename Slot, std::size_t N>
	inline std::size_t retry_waiter_registration(us key, Slot (&slots)[N])
	{
		if (!key || (key & 127u)) return N;
		std::size_t empty = N;
		for (std::size_t i = N; i-- > 0;)
		{
			auto& slot = slots[i];
			const us old = slot.load();
			if (!old && empty == N) empty = i;
			if ((old & ~us{127}) != key) continue;
			// A racing acquire/release can change only the reference count.
			if (!(old & 127u) || (old & 127u) == 127u) return N;
			if (slot.compare_and_swap_test(old, old + 1)) return i;
			const us fresh = slot.load();
			return (fresh & ~us{127}) == key && (fresh & 127u) && (fresh & 127u) != 127u &&
				slot.compare_and_swap_test(fresh, fresh + 1) ? i : N;
		}
		return empty != N && slots[empty].compare_and_swap_test(0, key + 1) ? empty : N;
	}

	// A confirmed producer handoff can be urgent even when the renderer
	// has no outstanding semaphore. Use the same short-lived credit and
	// per-worker cap for both kinds of dependency.
	inline bool producer_pending(us now)
	{
		return active.load(std::memory_order_relaxed) && (signal_pending() || audio_pending(now));
	}

	// An idle FIFO can wait for PUT directly instead of parking for an
	// entire host scheduler tick. Bound the extra monitor time across
	// repeated empty reads, and keep the ordinary backoff on exhaustion.
	struct fifo_probe_budget
	{
		static constexpr us interval = 33'333;
		static constexpr us max_residency = 2'000;
		static constexpr us probe = 100;
		us refill_at{}, remaining{};

		bool take(us now, bool enabled, bool hardware, word sleep_us, bool waiting_for_put)
		{
			if (!enabled || !hardware || sleep_us != 200 || !waiting_for_put) return false;
			if (now >= refill_at)
			{
				refill_at = now + interval;
				remaining = max_residency;
			}
			if (remaining < probe) return false;
			remaining -= probe;
			return true;
		}
	};
	inline thread_local fifo_probe_budget fifo_probe;

	// A recent writer or a woken worker may monitor its next reservation.
	// Productive handoffs earn another check, up to 720 us / 33 ms.
	struct producer_budget
	{
		us expires{}, refill_at{}, next_handoff{};
		unsigned credit{}, remaining{};
		bool productive{};
		void signaled(us now)
		{
			expires = now + 50'000;
			credit = 4;
		}
		bool handoff(us now)
		{
			// A worker feeding the writer need not itself write the label.
			// A real changed reservation earns one short-lived check. Share
			// the same 24-probe ceiling, even across a change of role.
			if (now < next_handoff || (credit && now < expires)) return false;
			if (now < refill_at && !remaining) return false;
			productive = false;
			credit = 1;
			expires = next_handoff = now + 4'000;
			return true;
		}
		bool take(us now)
		{
			if (now >= expires) credit = 0;
			if (!credit) return false;
			if (now >= refill_at)
			{
				refill_at = now + 33'333;
				remaining = 24;
			}
			if (!remaining) return false;
			--credit;
			--remaining;
			return true;
		}

		// A worker which just handed off successfully may spend one more
		// 30 us slot on the same handoff. Share the 24-slot time budget.
		bool retry(us now)
		{
			if (!productive || !remaining || now >= refill_at || now >= expires) return false;
			--remaining;
			productive = false;
			return true;
		}
		void completed(bool changed)
		{
			productive = changed;
			if (changed) credit = std::min(credit + 1, 4u);
		}
	};
	inline thread_local producer_budget producer{};
	inline void end_probe(bool changed)
	{
		producer.completed(changed);
		probes.fetch_add(1, std::memory_order_relaxed);
		if (changed) probe_hits.fetch_add(1, std::memory_order_relaxed);
	}

	inline bool note_write(word address, us now)
	{
		us expected = address;
		const bool first = watched_label.compare_exchange_strong(expected, (now << 32) | address, std::memory_order_relaxed);
		producer.signaled(now);
		return first;
	}

	inline constexpr bool overlaps_label(word label, word address, word size)
	{
		return label && size && us{address} < us{label} + 4 && us{label} < us{address} + size;
	}

	// Some LBP3 transitions keep flipping and mixing silent blocks for
	// minutes. Neither the stalled-RSX nor the starved-mixer path applies.
	// In a few short windows let a changed PPU store notify a registered
	// SPU immediately. The ordinary VM and guest checks remain mandatory.
	struct transition_handoff
	{
		std::atomic<bool> enabled{};
		std::atomic<us> until{};
		std::atomic<word> budget{}, quiet{}, opened{}, matched{}, resumed{};
		std::atomic<bool> tracking{};
		std::atomic<word> workers{}, transfers{};

		void begin(bool use)
		{
			until = 0;
			budget = 0;
			quiet = opened = matched = resumed = 0;
			tracking = false;
			workers = transfers = 0;
			enabled = use;
		}

		void open(us now)
		{
			budget.store(64, std::memory_order_relaxed);
			until.store(now + 500'000, std::memory_order_release);
			opened.fetch_add(1, std::memory_order_relaxed);
		}

		bool pending() const
		{
			return until.load(std::memory_order_relaxed) != 0;
		}

		word snapshot(bool consume)
		{
			const auto read = [consume](auto& n)
			{
				return (std::min)(255u, consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed));
			};
			return read(quiet) | (read(opened) << 8) | (read(matched) << 16) | (read(resumed) << 24);
		}
	};
	inline transition_handoff transition33;

	// sync_get publishes the whole cached prefix to the guest. A jump,
	// call or return ends that prefix even when its last word coincides
	// with the current reservation boundary. Only count shortened GETs.
	struct fifo_publication
	{
		std::atomic<word> partial{}, boundary{}, forced{};

		bool at_boundary(word next, word ready, word limit)
		{
			if (next != ready || next >= limit) return false;
			boundary.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		// All positions are byte offsets into the local cache. Continue
		// from the parser's next header, possibly beyond the copied bytes.
		// An argument can have exactly the same bits as a jump.
		template<class Read>
		word finish(word next, word limit, word control_mask, bool capped, Read read)
		{
			while (next < limit)
			{
				const word cmd = read(next);
				next += 4;
				if (cmd & control_mask)
				{
					if (next < limit)
						(capped ? forced : partial).fetch_add(1, std::memory_order_relaxed);
					return next;
				}
				next += ((cmd >> 18) & 0x7ffu) * 4;
			}
			return limit;
		}

		word snapshot(bool consume)
		{
			const auto read = [consume](auto& n, word cap)
			{
				return (std::min)(cap, consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed));
			};
			return read(partial, 65535) | (read(boundary, 255) << 16) | (read(forced, 255) << 24);
		}
	};
	inline fifo_publication flow34;

	// Frame-thread state, independent of pairing. A boot, pause gap,
	// static silent opening, movie decoder or new pipeline is not a cue.
	// Group intervals so the mixer and quiet counters can differ by one
	// at the sample boundary. No inspection of picture or audio data.
	struct transition_probe
	{
		us start{}, last{};
		word mixed{}, silent{}, video{}, pipelines{}, frames{}, uploads{}, peak{}, prior{}, stable{};
		bool heard{}, attempted{}, blocked{};

		template<class Counts>
		void frame(us now, const Counts& c, transition_handoff& h)
		{
			if (!h.enabled.load(std::memory_order_relaxed)) return;
			if (!last || now < last || now - last > 250'000)
			{
				*this = {};
				h.until = 0;
				h.tracking = false;
			}
			last = now;
			const auto& g = c.rsx.graphics;
			const auto advance = [&]
			{
				start = now;
				mixed = c.mixed;
				silent = c.quiet;
				video = c.video_output;
				pipelines = c.pipelines;
				frames = uploads = peak = 0;
				blocked = false;
			};
			if (!start) { advance(); return; }
			++frames;
			if (g.host_upload_bytes >= (3u << 20) && g.geometry_draws >= 128)
			{
				++uploads;
				peak = (std::max)(peak, g.geometry_draws);
			}
			blocked |= g.skipped_draws || c.video_output != video || c.pipelines != pipelines;
			const word blocks = c.mixed - mixed, quiet = c.quiet - silent;
			const bool audible = blocks > quiet && blocks - quiet >= 8;
			const auto deadline = h.until.load(std::memory_order_relaxed);
			if (deadline && (blocked || audible || now >= deadline)) h.until = 0;
			if (blocked || audible) h.tracking.store(false, std::memory_order_relaxed);
			if (now - start < 500'000) return;
			if (audible)
			{
				if (attempted) h.resumed.fetch_add(1, std::memory_order_relaxed);
				attempted = false;
				heard = true;
			}
			if (!blocked && heard && frames >= 8 && uploads * 4 >= frames &&
				blocks >= 60 && blocks < 160 && quiet >= blocks - 1 && quiet <= blocks + 1)
			{
				if (prior && ((std::max)(peak, prior) - (std::min)(peak, prior)) <= prior / 16)
				{
					++stable;
					h.quiet.fetch_add(1, std::memory_order_relaxed);
					if (stable == 2 || stable == 8 || stable == 32)
					{
						h.open(now);
						attempted = true;
					}
				}
				else stable = 0;
				prior = peak;
			}
			else prior = stable = 0;
			h.tracking.store(stable >= 2, std::memory_order_relaxed);
			advance();
		}
	};

	// The VM notifier hashes multiple reservations to the same bucket.
	// Check the full 128-byte line in the SPU waiter registry as well.
	template<typename Slots>
	inline bool has_spu_waiter(word line, const Slots& slots)
	{
		for (const auto& slot : slots)
		{
			const word entry = static_cast<word>(slot.load());
			if ((entry & 127u) && (entry & ~127u) == line) return true;
		}
		return false;
	}

	// Called only for a changed store with real VM waiters. Check the
	// complete line before spending credit. Never generate an event,
	// forge a label, inspect guest bytes, or skip the notifier claim.
	template<class Slots>
	inline bool transition_prompt(transition_handoff& h, word address, us now, const Slots& slots)
	{
		const auto deadline = h.until.load(std::memory_order_acquire);
		if (now >= deadline || deadline - now > 500'000 || address < 128 || address >= 0xc000'0000) return false;
		auto credits = h.budget.load(std::memory_order_relaxed);
		if (!credits || !has_spu_waiter(address & ~127u, slots) || h.until.load(std::memory_order_relaxed) != deadline ||
			!h.budget.compare_exchange_strong(credits, credits - 1, std::memory_order_relaxed)) return false;
		h.matched.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	// Share the same short window and line budget with PPU producers.
	// Count a worker wake only if the VM actually claimed a live flag.
	template<class Slots, class Wake>
	inline bool transition_wake(transition_handoff& h, word line, us now, const Slots& slots, bool dma, Wake wake)
	{
		if (!transition_prompt(h, line, now, slots) || !wake()) return false;
		(dma ? h.transfers : h.workers).fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	// This is a scheduling hint only. Always recheck the normal guest
	// conditions after a notification, a write without a stamp, or a
	// spurious return. No wait callbacks are armed until this returns.
	template<typename Changed, typename Monitor>
	inline bool check_dispatch(us now, word line, bool pressure, Changed changed, Monitor monitor, bool retarget = false)
	{
		if (!pressure || !line) return false;
		if (changed())
		{
			record(registration_races);
			return true;
		}
		// During repeated late writes, borrow at most four
		// of the same 24 slots, never an extra wait. Keep the original
		// cooldown in force whether the one probe succeeds or misses.
		const bool redirect = !retarget && line == dispatch.previous_line && dispatch.redirects &&
			now < dispatch.retry_at && dispatch.retry_at - now <= 1'000 &&
			redirect_late_writers.load(std::memory_order_relaxed) && writers.pending(now) &&
			dispatch.boot == helper.generation.load(std::memory_order_relaxed) &&
			signal_pending() && !audio_pending(now);
		if (!dispatch.take(now, line, pressure, retarget || redirect)) return false;
		monitor();
		const bool hit = changed();
		if (redirect)
		{
			dispatch.previous_line = 0;
			--dispatch.redirects;
		}
		else dispatch.finish(now, line, hit, helper.generation.load(std::memory_order_relaxed));
		record(worker_checks);
		if (hit) record(worker_changes);
		return hit;
	}

	template<typename Slots>
	inline bool prompt_spu(word address, bool changed, const Slots& slots, bool audio = false)
	{
		if (!changed || address < 128 || address >= 0xc000'0000) return false;
		// The first SPU write has already arrived if the timestamp is set.
		return (signal_pending() || audio) && has_spu_waiter(address & ~127u, slots);
	}

	// A waiter's fixed starting index can leave the same two lines
	// unchecked on every pass. Rotate the existing four-check budget
	// during a non-flip dependency. Keep the original order otherwise.
	struct scan_order
	{
		unsigned cursor{};
		unsigned first(unsigned id, unsigned count, bool pending)
		{
			if (!pending) return id % count;
			const unsigned start = (id % count + cursor) % count;
			cursor = (cursor + 1) % count;
			return start;
		}
	};
	inline thread_local scan_order reservation_scan;

	// Accurate guest usleep normally relies solely on its host thread's
	// timeout. Also register moderate sleeps in LV2's existing deadline
	// queue, so other guest scheduling operations can wake an overdue
	// thread. Keep very short sleeps and non-unity clock scaling unchanged.
	inline constexpr bool share_timer_deadline(us duration, bool accurate, unsigned scale)
	{
		return accurate && scale == 100 && duration >= 1'000 && duration <= 50'000;
	}

	// A very short OS sleep can cost a full timer tick on Xbox. Keep
	// the normal limit unless short guest sleeps have actually been
	// late on this same thread. Frame and audio waits share one budget.
	struct sleep_budget
	{
		us refill{}, remaining{}, late_until{};
		us poll_end{}, poll_late_until{}, handoff_start{};
		void late(us now) { late_until = now + 250'000; }
		bool repeated(us start) const
		{
			return poll_end && start >= poll_end && start - poll_end <= 150;
		}
		// An accurate usleep normally has no queued timeout. Use exactly
		// the same clock origin as a queued LV2 sleep during rapid polls.
		// Consume this thread-local hint once, including on fallback.
		us take_handoff(us now, bool eligible)
		{
			const us begin = handoff_start;
			handoff_start = 0;
			if (!eligible || !begin || now < begin || now - begin > 33'333 || !repeated(begin)) return 0;
			return now - begin;
		}
		void finish_poll(us start, us request, us elapsed)
		{
			// Forget previous bursts after a gap. A single ordinary sleep
			// cannot arm the monitor for a different burst.
			if (!repeated(start)) poll_late_until = 0;
			else if (elapsed >= request + 32) poll_late_until = start + elapsed + 33'333;
			poll_end = start + elapsed;
		}
		bool allow(us now, us request, us quantum, bool hardware, bool pending, bool polling = false)
		{
			if (!pending || !hardware || quantum != 500 || !request || request > 1'000) return false;
			const bool short_poll = request <= quantum && now >= late_until;
			if (short_poll && (!polling || request > 100 || now >= poll_late_until || !repeated(now))) return false;
			if (now >= refill)
			{
				refill = now + 33'333;
				remaining = now < late_until ? 4'000 : 2'000;
			}
			// Share the original budget. Keep at least 1 ms available to
			// longer sleeps when only a short polling burst was late.
			if (remaining < request + (short_poll ? 1'000 : 0)) return false;
			remaining -= request;
			return true;
		}
	};
	inline thread_local sleep_budget short_sleep;

	// First CellSpurs line. Ignore idling-bit churn and local accounting.
	// A workload may become runnable when another worker gives up a slot.
	template<typename Line>
	inline bool workload_changed(const Line& before, const Line& after)
	{
		for (unsigned i = 0; i < 16; ++i)
		{
			if (before[i] != after[i] || before[i + 16] != after[i + 16]) return true;
			if (static_cast<unsigned>(after[i]) == 0 &&
				static_cast<unsigned>(after[i + 16]) == 0) continue;
			for (unsigned base : {0x20u, 0x30u})
			{
				const unsigned a = static_cast<unsigned>(before[base + i]);
				const unsigned b = static_cast<unsigned>(after[base + i]);
				if ((b & 15) < (a & 15) || (b >> 4) < (a >> 4)) return true;
			}
		}
		return before[0x70] != after[0x70] || before[0x71] != after[0x71] ||
			before[0x72] != after[0x72] || before[0x78] != after[0x78] || before[0x79] != after[0x79];
	}

	// Normal SPU DMA writes need not change the reservation timestamp.
	// Only look up small control transfers, at most two 128-byte lines.
	// A hash hit alone is insufficient, confirm a registered full address.
	template<typename Pending, typename Registered, typename Wake>
	inline void wake_reservations(word address, word size, Pending pending, Registered registered, Wake wake)
	{
		if (!size || size > 128 || address >= 0xc000'0000) return;
		const word end = (address + size - 1) & ~127u;
		for (word line = address & ~127u; line <= end; line += 128)
		{
			if (line && pending(line) && registered(line)) wake(line);
		}
	}

	// A bulk PUT can contain a control word in the same transfer as data.
	// Instead of walking up to 129 reservation lines, examine only the
	// six live registrations. Keep notifications unique and in range.
	template<typename Slot, std::size_t N, typename Pending, typename Wake>
	inline void wake_bulk_reservations(word address, word size, const Slot (&slots)[N], Pending pending, Wake wake)
	{
		const us end = us{address} + size;
		if (size <= 128 || size > 0x4000 || address >= 0xc000'0000 || end > 0xc000'0000) return;
		std::array<word, N> seen{};
		std::size_t count = 0;
		for (const auto& slot : slots)
		{
			const word entry = static_cast<word>(slot.load());
			const word line = entry & ~127u;
			if (!(entry & 127u) || !line || us{line} >= end || us{line} + 128 <= address) continue;
			if (std::find(seen.begin(), seen.begin() + count, line) != seen.begin() + count) continue;
			seen[count++] = line;
			if (pending(line)) wake(line);
		}
	}

	// Some games rotate several command buffers. A single previous label
	// misses every handoff in an alternating pair. Only learn from observed
	// writes, expire quickly and forget a label on its first missed write.
	struct label_history
	{
		struct entry { word address{}; us until{}; };
		std::array<entry, 8> recent{};
		unsigned next{};

		bool known(word address, us now) const
		{
			for (const auto& e : recent)
				if (address && address == e.address && now < e.until) return true;
			return false;
		}

		void remember(word address, us now, bool seen)
		{
			if (!address) return;
			const entry update = seen ? entry{address, now + 250'000} : entry{};
			for (auto& e : recent)
			{
				if (e.address != address) continue;
				e = update;
				return;
			}
			if (seen) recent[next++ % recent.size()] = update;
		}
	};

	struct label_watch
	{
		bool armed{}, eligible{}, assisting{};
		unsigned rounded{};
		bool arm(word address, bool default_unknown = false)
		{
			if (armed) return false;
			watched_label.store(address);
			armed = true;
			eligible = default_unknown && (label_pressure.state.load(std::memory_order_relaxed) &
				(reservation_pressure::allow_late | reservation_pressure::enabled)) == reservation_pressure::allow_late;
			return true;
		}

		// Updated BCUS98148 can stall on labels without a matching SPU DMA.
		// Such waits never train observe(). For one overdue wait, let the
		// existing bounded reservation checks run without teaching the
		// history a fictitious write or adding more RSX monitor time.
		void end_assist()
		{
			if (assisting) label_pressure.state.fetch_and(~reservation_pressure::temporary, std::memory_order_relaxed);
			eligible = assisting = false;
		}
		void after_park(us now, us age, us duration, bool signaled)
		{
			if (!eligible) return;
			if (age >= sync_target + 33'333 || !signal_pending() || (assisting && audio_pending(now)))
			{
				end_assist();
				return;
			}
			if (assisting || signaled || duration < 500 || duration > 4'000) return;
			if (++rounded < 2 || age < sync_target || audio_pending(now)) return;
			label_pressure.state.fetch_or(reservation_pressure::temporary, std::memory_order_relaxed);
			assisting = true;
		}
		~label_watch()
		{
			end_assist();
			if (armed) watched_label.store(0, std::memory_order_relaxed);
		}
		label_watch() = default;
		label_watch(const label_watch&) = delete;
		label_watch& operator=(const label_watch&) = delete;
	};

	// Called after guest producers and the RSX consumer have stopped. Never
	// carry a guest address or an audio wake deadline into another title.
	inline void end_session()
	{
		label_pressure.reset(false, false);
		writers.reset();
		transition33.enabled = false;
		transition33.tracking = false;
		transition33.until = 0;
		active = false;
		assist_lbp2 = false;
		mix_backlog_until = 0;
		redirect_late_writers = false;
		prioritize_scene = false;
		watched_label = 0;
		audio_deadline = 0;
	}

	inline void begin(std::string_view id, std::string_view /*title*/)
	{
		end_session();
		take_io_sample();
		read_peak = 0;
		short_reads = 0;
		label_signals = 0;
		probes = probe_hits = 0;
		reservation_wakes = 0;
		ppu_prompts = 0;
		spurs_prompts = handoffs = 0;
		// Use the conservative pre-.55 behavior automatically. The
		// previous experiment is not a requirement for playing a game.
		session_assist = assist_mode::legacy;
		// Keep the verified timing policy even on an upgrade from Standard.
		// Leave the preference intact for the next game, including other discs.
		helper.reset();
		const bool adaptive = id == "BCUS98372";
		const bool low_latency = adaptive || id == "BCUS98148" || (!id.empty() && !standard.load());
		active = low_latency;
		assist_lbp2 = adaptive;
		redirect_late_writers = adaptive || (low_latency && uwp_spu::lbp3_release(id));
		flow34.snapshot(true);
		transition33.begin(low_latency && uwp_spu::lbp3_release(id));
		prioritize_scene = low_latency;
		label_pressure.reset(adaptive, low_latency && !adaptive, id == "BCUS98148");
	}

	// The renderer can complete the flip (and clear the label) synchronously.
	// A new interrupt only asks for another loop iteration. Only the actual
	// guest value satisfies the semaphore.
	enum class step { complete, retry, monitor, sleep };
	struct wait_policy
	{
		us refill_at{}, credit{};

		step next(us now, us age, word sleep_us, bool hardware, bool flip,
			bool ready, bool interrupted, bool known_writer = false)
		{
			if (ready) return step::complete;
			if (interrupted) return step::retry;
			// A repeated SPU label has a direct wake path. Relinquish the
			// RSX time slice early, preserving custom sleeps and flip waits.
			if (known_writer && !flip && sleep_us == 200 && age >= 100) return step::sleep;
			if (!sleep_us || age < 1000) return step::monitor;

			// Extend the upstream cache-line wait on short, guest-written
			// labels only. Limit extra CPU residency to 4 ms per 33 ms.
			// Flips can use the event directly. Honor custom sleep intervals.
			if (!hardware || flip || sleep_us != 200 || age >= 4000) return step::sleep;
			if (now >= refill_at)
			{
				refill_at = now + 33'333;
				credit = 4000;
			}
			if (!credit) return step::sleep;
			credit -= 100;
			return step::monitor;
		}
	};

	// Measurements belong to the interval ending at the next submission.
	// An async flip may submit an image inside on_semaphore_acquire_wait.
	// Split the in-progress wait there instead of charging it to the next frame.
	struct wait_stats
	{
		us count{}, longest{}, flip{}, service{}, slept{}, sleeps{}, longest_sleep{};
		us signals{}, released{};
		bool hardware{};
		word dma{};
		us observed{}, before_max{}, after_max{}, before_late{}, after_late{};
		word attempted{}, changed{};
		word wakes{}, known{}, confirmed{}, ppu{};
		word spurs{}, assisted{};
		word rechecks{}, second_changes{}, early{};
		uwp_guest_trace::writer_site writer{};
		word writer_epoch{};
	};
	struct timings
	{
		us fifo{}, jump{}, semaphore{};
		word longest_read{};
		bool enabled{};
		wait_stats waits{};
		word small_reads{}, small_us{};
	};

	struct wait_clock
	{
		us start{}, service_start{};
		bool waiting{}, flip{}, servicing{}, hardware{};
		label_history history{};
		bool known{};

		void enter(us now, bool display, bool hw, word address = 0)
		{
			known = !display && address && history.known(address, now);
			start = now;
			waiting = true;
			flip = display;
			hardware = hw;
			servicing = false;
		}

		void service(us now)
		{
			servicing = true;
			service_start = now;
		}

		void resumed(timings& result, us now)
		{
			if (servicing && now > service_start) result.waits.service += now - service_start;
			servicing = false;
		}

		void split(timings& result, us now)
		{
			if (!waiting || now <= start) return;
			if (servicing)
			{
				resumed(result, now);
				service(now);
			}
			auto& w = result.waits;
			const us elapsed = now - start;
			result.semaphore += elapsed;
			++w.count;
			w.longest = std::max(w.longest, elapsed);
			if (flip) w.flip += elapsed;
			w.hardware |= hardware;
			start = now;
		}

		void leave(timings& result, us now)
		{
			const us record = watched_label.load(std::memory_order_relaxed);
			const word stamp = static_cast<word>(record >> 32);
			// Subtraction modulo 2^32 also covers a wait across a wrap.
			const word after = static_cast<word>(now) - stamp;
			const bool seen = !flip && waiting && stamp && now >= start && after <= now - start;
			if (!flip && waiting && record)
			{
				history.remember(static_cast<word>(record), now, seen);
				result.waits.known += known;
				result.waits.confirmed += known && seen;
			}
			if (seen)
			{
				const us before = now - start - after;
				label_pressure.observe(before);
				if (redirect_late_writers.load(std::memory_order_relaxed)) writers.observe(now, before, known);
				auto& w = result.waits;
				if (!w.observed || before > w.before_max)
				{
					w.before_max = before;
					w.writer_epoch = uwp_guest_trace::current();
					w.writer = uwp_guest_trace::take_writer(stamp, w.writer_epoch);
				}
				++w.observed;
				w.after_max = std::max<us>(w.after_max, after);
				w.before_late += before > sync_target;
				w.after_late += after > 1'000;
			}
			split(result, now);
			waiting = servicing = false;
		}

		void woke(timings& result, us duration, bool signaled)
		{
			auto& w = result.waits;
			w.slept += duration;
			++w.sleeps;
			w.longest_sleep = std::max(w.longest_sleep, duration);
			w.signals += signaled;
		}
	};
	inline thread_local timings work{};
	inline thread_local wait_clock clock{};
	inline thread_local wait_policy policy{};

	inline timings snapshot(us now)
	{
		clock.split(work, now);
		auto report = work;
		work.waits = {};
		report.waits.dma = label_signals.exchange(0, std::memory_order_relaxed);
		report.waits.attempted = probes.exchange(0, std::memory_order_relaxed);
		report.waits.changed = probe_hits.exchange(0, std::memory_order_relaxed);
		report.waits.wakes = reservation_wakes.exchange(0, std::memory_order_relaxed);
		report.waits.ppu = ppu_prompts.exchange(0, std::memory_order_relaxed);
		report.waits.spurs = spurs_prompts.exchange(0, std::memory_order_relaxed);
		report.waits.assisted = handoffs.exchange(0, std::memory_order_relaxed);
		// The two .42 extended probe fields remain zero for wire compatibility.
		// The .43 pre-emptive worker count remains zero as well.
		report.longest_read = read_peak.exchange(0, std::memory_order_relaxed);
		const us brief = short_reads.exchange(0, std::memory_order_relaxed);
		report.small_reads = static_cast<word>(brief >> 32);
		report.small_us = static_cast<word>(brief);
		report.enabled = active.load(std::memory_order_relaxed);
		return report;
	}

	inline void record_read(us duration)
	{
		if (duration < 2000)
		{
			auto before = short_reads.load(std::memory_order_relaxed);
			while ((before >> 32) < UINT32_MAX && static_cast<word>(before) <= UINT32_MAX - duration &&
				!short_reads.compare_exchange_weak(before, before + (us{1} << 32) + duration, std::memory_order_relaxed)) {}
			return;
		}
		const word elapsed = duration > UINT32_MAX ? UINT32_MAX : static_cast<word>(duration);
		auto prev = read_peak.load(std::memory_order_relaxed);
		while (prev < elapsed && !read_peak.compare_exchange_weak(prev, elapsed, std::memory_order_relaxed)) {}
	}
}
