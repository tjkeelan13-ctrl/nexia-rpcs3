#pragma once

#include "uwp_pipeline_activity.h"
#include "uwp_spu_defaults.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <cstdint>

namespace uwp_work
{
	// Bucket selector for the live Xbox map only. The serialized shader
	// cache keeps its existing hash. Full state equality is still required.
	inline constexpr std::uint64_t draw_hash(std::uint32_t vp, std::uint32_t fp, std::uint64_t pass,
		std::uint32_t topology, std::uint32_t depth, std::uint32_t writes, std::uint32_t colors)
	{
		const std::uint64_t stages = (std::uint64_t{vp} << 32) | fp;
		const std::uint64_t state = topology | (depth << 8) | (writes << 16) | (colors << 24);
		std::uint64_t key = (stages * 0x9e3779b97f4a7c15ull) ^ (pass + state * 0x94d049bb133111ebull);
		key = (key ^ (key >> 30)) * 0xbf58476d1ce4e5b9ull;
		return key ^ (key >> 31);
	}

	// A score or menu quad may appear only once per frame. Give its first
	// miss the same weight as subsequent misses. The boost expires
	// with the other fresh demand and cannot take the oldest job's turn.
	inline constexpr unsigned miss_weight(bool hud) { return hud ? 8u : 1u; }

	// The renderer advances this at a real swap request, not on menu refresh
	// or readback completion. Only relative comparisons within a job matter.
	inline std::atomic<std::uint32_t> scene_frame{}, scene_promotions{}, scene_ready_us{};

	// High water mark since the monitor's last exchange. This is the time
	// to publish an async pipeline, including queue time, before disk I/O.
	inline void record_ready(std::uint64_t requested, std::uint64_t published)
	{
		if (published <= requested) return;
		const auto elapsed = published - requested;
		const auto value = elapsed > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(elapsed);
		auto old = scene_ready_us.load(std::memory_order_relaxed);
		while (old < value && !scene_ready_us.compare_exchange_weak(old, value, std::memory_order_relaxed)) {}
	}

	// Last MK9 scene sample, plus work completed by demand jobs in the
	// reporting window. Keep individual counters wide until serialization.
	// Count completions rather than claims so long calls contribute both
	// durations to the same population, even across a window boundary.
	struct fight_diagnostics
	{
		using word = std::uint32_t;
		using wide = std::uint64_t;
		static constexpr auto relaxed = std::memory_order_relaxed;
		std::array<std::atomic<word>, 4> latest{};
		std::atomic<word> draws{}, long_driver{}, waiting{}, long_wait{};
		std::atomic<wide> driver_us{}, queue_us{};

		static constexpr word pair(word low, word high)
		{
			return (std::min)(low, 65535u) | ((std::min)(high, 65535u) << 16);
		}

		void scene(word live, word idle, word planned, word deferred, word late, word adopted, word previous, word observed)
		{
			latest[0].store(pair(live, idle), relaxed);
			latest[1].store(pair(planned, deferred), relaxed);
			latest[2].store(pair(late, adopted), relaxed);
			latest[3].store(pair(previous, observed), relaxed);
		}

		void publish(wide queue, wide driver)
		{
			draws.fetch_add(1, relaxed);
			if (driver >= 1'000'000) long_driver.fetch_add(1, relaxed);
			if (queue >= 250'000) waiting.fetch_add(1, relaxed);
			if (queue >= 1'000'000) long_wait.fetch_add(1, relaxed);
			driver_us.fetch_add(driver, relaxed);
			queue_us.fetch_add(queue, relaxed);
		}

		std::array<word, 8> snapshot(bool consume)
		{
			const auto read = [consume](auto& n) { return consume ? n.exchange(0, relaxed) : n.load(relaxed); };
			const auto ms = [&](auto& us) { return static_cast<word>((std::min<wide>)(UINT32_MAX, read(us) / 1000)); };
			return {read(latest[0]), read(latest[1]), read(latest[2]), read(latest[3]),
				pair(read(draws), read(long_driver)), ms(driver_us), pair(read(waiting), read(long_wait)), ms(queue_us)};
		}
	};
	inline fight_diagnostics mk36;
	inline std::array<std::uint32_t, 8> mk36_snapshot(bool consume) { return mk36.snapshot(consume); }

	// One RSX producer updates this shared record. No renderer or guest
	// pointers need to survive a cache lookup. The first frame is remembered
	// even for unweighted placeholders so an adjacent repeat can be detected.
	struct draw_demand
	{
		std::atomic<std::uint32_t> hits{};
		std::atomic<std::uint64_t> seen{scene_frame.load(std::memory_order_relaxed)};
		std::uint64_t requested{};
		// The automatic worker that claims this job also runs its callback.
		// Keep its queue time separate from setup before submission.
		std::uint64_t claimed{}, queue_us{};
		bool speculative = false; // Immutable once handed to a worker.
		std::atomic<bool> superseded{}; // Exact key now requested by a real draw.

		explicit draw_demand(unsigned initial = 0) : hits(initial) {}

		// An idle job starts without a placeholder. Only after the
		// worker owns its callback can an async draw adopt the result.
		// A draw arriving first atomically cancels the unstarted job.
		enum class phase : std::uint8_t { queued, running, adopted, closed };
		std::atomic<phase> prediction_phase{phase::queued};

		bool begin_prediction()
		{
			auto state = phase::queued;
			return !superseded.load(std::memory_order_acquire) &&
				prediction_phase.compare_exchange_strong(state, phase::running, std::memory_order_acq_rel);
		}

		// Only called under the pipeline mutex for an exact-key match.
		bool adopt_or_cancel()
		{
			auto state = phase::queued;
			if (prediction_phase.compare_exchange_strong(state, phase::closed, std::memory_order_acq_rel)) return false;
			return state == phase::running &&
				prediction_phase.compare_exchange_strong(state, phase::adopted, std::memory_order_acq_rel);
		}

		bool finish_prediction()
		{
			// Close under the same mutex even if the budget is now full.
			// A weak owner may remain alive briefly after this callback.
			return prediction_phase.exchange(phase::closed, std::memory_order_acq_rel) == phase::adopted;
		}

		void observe(bool hud)
		{
			const auto frame = scene_frame.load(std::memory_order_relaxed);
			const auto last = static_cast<std::uint32_t>(seen.load(std::memory_order_relaxed));
			if (frame != last)
			{
				const auto adjacent = std::uint64_t(frame - last == 1u) << 32;
				seen.store(adjacent | frame, std::memory_order_relaxed);
			}
			hits.fetch_add(miss_weight(hud), std::memory_order_release);
		}

		bool persistent(std::uint32_t frame) const
		{
			const auto tag = seen.load(std::memory_order_relaxed);
			// Allow the previous frame until this one's pass reaches the
			// material. Unsigned subtraction also handles a counter wrap.
			return (tag >> 32) && frame - static_cast<std::uint32_t>(tag) <= 1u;
		}

		// During a scene change, a heavily used material from the previous
		// shot can have many hits left when a worker next checks the queue.
		// Prefer a draw from the last two submissions even on its first miss.
		// Read the stamp once so recency and persistence describe the same draw.
		unsigned visibility(std::uint32_t frame) const
		{
			const auto tag = seen.load(std::memory_order_relaxed);
			if (frame - static_cast<std::uint32_t>(tag) > 1u) return 0;
			return tag >> 32 ? 2u : 1u;
		}
	};

	using demand = std::shared_ptr<draw_demand>;

	// Two primaries, four ordinary spares and two borrowed workers.
	// Only enroll the full pool after automatic startup has finished.
	inline constexpr unsigned cold_lane = 6;
	inline constexpr unsigned private_lane = draw_lanes;
	// Keep the two borrowed compilers out of MK9 gameplay. These
	// workers can still service their own preload and manual mailboxes.
	inline constexpr unsigned gameplay_workers(bool mk9)
	{
		return mk9 ? cold_lane : draw_lanes;
	}

	inline constexpr bool shared_pool(bool automatic, unsigned active, std::size_t pool)
	{
		return automatic && active == 2 && pool >= draw_lanes;
	}

	inline constexpr unsigned minimum_queue(unsigned lane)
	{
		return lane == 4 ? 6u : lane == 5 ? 12u : lane == cold_lane ? 16u : lane == 7 ? 32u : 1u;
	}

	// Four occupied compilers and one waiting material can cost an entire
	// driver compile. Count only this queue's live gameplay claims. The
	// last two helpers still require a real backlog.
	inline constexpr bool short_burst(unsigned lane, unsigned waiting, unsigned running)
	{
		return lane >= 2 && lane <= 5 && waiting && waiting + running > lane;
	}

	inline constexpr bool wake_helper(unsigned lane, unsigned assigned, unsigned waiting, unsigned running, bool automatic)
	{
		if (lane >= draw_lanes || !waiting) return false;
		if (automatic && short_burst(lane, waiting, running)) return true;
		if (lane == 2) return assigned >= 2 || waiting >= 3;
		if (lane == 3) return assigned >= 3 || waiting >= 6;
		return waiting >= minimum_queue(lane);
	}

	// One per automatic worker iteration. Register the claim under the
	// queue lock, before publishing the shorter queue. Release it after the
	// callback, including on early return. Preload and private jobs never
	// count towards a burst.
	class draw_flight
	{
		template<typename> friend class draw_queue;
		std::atomic<unsigned>* count = nullptr;
		std::atomic<bool>* promotion = nullptr;
	public:
		draw_flight() = default;
		draw_flight(const draw_flight&) = delete;
		draw_flight& operator=(const draw_flight&) = delete;
		// Keep the worker charged through publication and cache I/O. Once
		// native priority has been restored a different worker can take the
		// slot. Clear ownership first so destruction cannot release it twice.
		void release_priority()
		{
			if (auto* slot = std::exchange(promotion, nullptr)) slot->store(false, std::memory_order_release);
		}
		~draw_flight()
		{
			release_priority();
			if (count) count->fetch_sub(1, std::memory_order_relaxed);
		}
	};

	// A request that waited a minute may have vanished from the scene
	// long before it was claimed. Measure the subset with current, repeated
	// demand. Keep both counts and the peak in one atomic window.
	class persistent_claims
	{
		std::atomic<std::uint64_t> packed{};
	public:
		void record(std::uint64_t wait_us, bool promoted)
		{
			const auto wait = wait_us > UINT32_MAX ? UINT32_MAX : wait_us;
			auto old = packed.load(std::memory_order_relaxed);
			for (;;)
			{
				const auto count = old & 0xffffu;
				const auto boosted = (old >> 16) & 0xffffu;
				const auto peak = old >> 32;
				const auto next = (count + (count < 0xffffu)) |
					((boosted + (promoted && boosted < 0xffffu)) << 16) |
					((wait > peak ? wait : peak) << 32);
				if (packed.compare_exchange_weak(old, next, std::memory_order_relaxed)) return;
			}
		}

		std::array<std::uint32_t, 2> snapshot(bool reset)
		{
			const auto value = reset ? packed.exchange(0, std::memory_order_relaxed) : packed.load(std::memory_order_relaxed);
			return {static_cast<std::uint32_t>(value), static_cast<std::uint32_t>(value >> 32)};
		}
	};
	inline persistent_claims mk9_claims, lbp3_claims;
	// Completed gameplay jobs, including jobs that entered the driver
	// before a second frame could request the draw.
	struct dispatch_stats
	{
		std::atomic<std::uint32_t> completed{}, boosted{}, pressure{}, optimizing{}, normal_ms{}, low_ms{};
		void finish(std::uint64_t us, bool promoted, bool blocked, bool competing)
		{
			const auto relaxed = std::memory_order_relaxed;
			completed.fetch_add(1, relaxed);
			if (promoted) boosted.fetch_add(1, relaxed);
			if (blocked) pressure.fetch_add(1, relaxed);
			if (competing) optimizing.fetch_add(1, relaxed);
			auto& peak = promoted ? normal_ms : low_ms;
			const auto ms = static_cast<std::uint32_t>((std::min)(us / 1000, std::uint64_t{65535}));
			auto old = peak.load(relaxed);
			while (old < ms && !peak.compare_exchange_weak(old, ms, relaxed)) {}
		}
		std::array<std::uint32_t, 2> snapshot(bool consume)
		{
			const auto read = [consume](auto& n)
			{
				return consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed);
			};
			const auto byte = [&](auto& n) { return (std::min)(255u, read(n)); };
			return {byte(completed) | (byte(boosted) << 8) | (byte(pressure) << 16) | (byte(optimizing) << 24),
				read(normal_ms) | (read(low_ms) << 16)};
		}
	};
	inline dispatch_stats dispatch32;
	// Saturating counts of large queue claims, recurring draws older
	// than one second and those on the additional deadline turns.
	inline std::atomic<std::uint32_t> mk9_bursts{};
	inline void note_burst(bool overdue, bool served)
	{
		auto old = mk9_bursts.load(std::memory_order_relaxed);
		for (;;)
		{
			const auto next = old + ((old & 255u) != 255u) +
				(overdue && (old & 0xff00u) != 0xff00u ? 256u : 0u) +
				(served && (old & 0xff0000u) != 0xff0000u ? 65536u : 0u);
			if (next == old || mk9_bursts.compare_exchange_weak(old, next, std::memory_order_relaxed)) return;
		}
	}
	inline std::uint32_t burst_snapshot(bool consume)
	{
		const auto n = consume ? mk9_bursts.exchange(0, std::memory_order_relaxed) : mk9_bursts.load(std::memory_order_relaxed);
		return n ? 0xb9000000u | n : 0u;
	}

	inline constexpr bool assist(unsigned lane, unsigned free_mib, bool pressure = false)
	{
		if (lane < 4)
			return lane < 2 || (lane == 2 && free_mib >= 960) || (lane == 3 && free_mib >= 1152);
		return !pressure && ((lane == 4 && free_mib >= 1280) || (lane == 5 && free_mib >= 1408) ||
			(lane == cold_lane && free_mib >= 1792) || (lane == 7 && free_mib >= 2048));
	}

	// Don't fill the final two CPU slots if the guest or optimizer needs
	// them. Re-evaluate before each claim. Six workers remain independent
	// of this gate, so a sustained backlog of SPU work cannot stop progress.
	inline constexpr bool borrow_worker(unsigned lane, unsigned pending_spu, unsigned active_spu,
		bool guest_wait, bool stalled)
	{
		if (guest_wait || stalled) return false;
		return (lane == cold_lane && active_spu <= 1 && pending_spu < 64) ||
			(lane == 7 && !active_spu && !pending_spu);
	}

	// The mixer requests a 6 ms handoff. A single handoff should not park
	// an otherwise eligible helper for an entire 500 ms memory retry.
	inline constexpr unsigned assist_delay(unsigned lane, unsigned free_mib, bool memory, bool audio, bool fast_retry,
		bool deep_scene = false)
	{
		// Never bypass the memory gate. A temporary LLVM waiter can clear
		// in a frame, so recheck sooner if the actual headroom is sufficient.
		if (deep_scene && memory && lane >= 4 && assist(lane, free_mib)) return 32'000;
		if (!assist(lane, free_mib, memory)) return 500'000;
		if (lane >= 4 && audio) return fast_retry ? 16'000 : 500'000;
		return 0;
	}

	inline constexpr unsigned burst_threshold = 64;
	struct optimizer_policy
	{
		bool lbp2{}, share_cpu{}, watch_stalls{};

		constexpr bool prioritize_live(bool adaptive, std::size_t queued) const
		{
			return share_cpu && adaptive && queued >= burst_threshold;
		}
	};

	// Resolve the serial once for this dispatcher. The live pacing flag
	// still gates all changes, including while the game is starting.
	inline constexpr optimizer_policy optimizer_for(std::string_view id, bool automatic)
	{
		const bool lbp2 = id == "BCUS98372";
		const bool mk9 = uwp_spu::mk9_edition(id) != 0;
		const bool share = automatic && (mk9 || lbp2 || id == "BCUS98148" || uwp_spu::is_infamous(id));
		return {lbp2, share, lbp2 || (mk9 && automatic)};
	}

	// LBP2 and MK9 can queue hundreds of blocks at a scene change.
	// Require a live queue and either an active event retry or 100 ms
	// without a frame after this game's first delivery. A previous
	// launch's final frame must not count against a new game.
	inline constexpr bool stalled_burst(std::size_t queued, std::uint64_t initial_frame, std::uint64_t last_frame,
		std::uint64_t now_ms, bool retrying)
	{
		return queued >= burst_threshold && (retrying ||
			(last_frame > initial_frame && now_ms >= last_frame && now_ms - last_frame >= 100));
	}

	// Only defer a new, unclaimed automatic gameplay draw. Two primaries
	// and the first spare keep taking work even during prolonged stalls.
	// Use live competing work: neither lifetime queue totals nor a previous
	// slow pipeline should slow down a fresh scene or a warm cache hit.
	struct draw_relief
	{
		std::uint64_t since = 0;

		unsigned delay_us(unsigned lane, bool playing, unsigned pending_spu, unsigned active_spu,
			std::uint64_t initial_frame, std::uint64_t frame, std::uint64_t now, pipeline_activity& activity,
			bool mk9 = false)
		{
			// Short MK9 effects can enqueue SPU and shader work while frames
			// still advance. Ease only the optional helpers when two or more
			// optimizers compete with already slow, concurrent driver calls.
			const bool competing = mk9 && active_spu >= 2 && frame > initial_frame && now >= frame;
			const bool stalled = stalled_burst(pending_spu, initial_frame, frame, now, false);
			if (playing && lane >= 3 && lane < cold_lane && active_spu && pending_spu >= burst_threshold &&
				(stalled || competing))
			{
				const auto live = activity.snapshot(now);
				if ((stalled && live.active >= 3 && live.oldest_ms >= 250) ||
					(competing && live.active >= 2 && live.oldest_ms >= 100))
				{
					// Even if the frame never advances, periodically admit a
					// job. Stagger the three helpers to avoid a joint restart.
					if (!since) since = now;
					const unsigned limit = 250 + (lane - 3) * 125;
					if (now >= since && now - since < limit)
					{
						activity.defer();
						const auto left = limit - static_cast<unsigned>(now - since);
						return (left < 16 ? left : 16) * 1000;
					}
				}
			}
			since = 0;
			return 0;
		}
	};

	// During gameplay the two primary pipeline workers can run alongside
	// normal SPU optimization. When helpers join, aim for seven background
	// jobs, six while the RSX needs a guest write or the mixer needs data.
	// Keep two hot optimizers making progress where memory permits. Only
	// an active audio handoff can give up the second one in a heavy burst.
	inline constexpr unsigned optimizer_budget(unsigned width, unsigned pipelines, bool writer, bool audio, bool stalled = false)
	{
		if (stalled && width > 2) width = 2;
		if (width < 2 || pipelines < 3) return width;
		const unsigned target = writer || audio ? 6 : 7;
		const unsigned floor = audio ? 1 : 2;
		const unsigned available = pipelines >= target - floor ? floor : target - pipelines;
		return width < available ? width : available;
	}

	// A level can enqueue several hundred new programs between flips.
	// Keep the fast path running and narrow only new background claims.
	// A late frame alone never serializes the optimizer. Require both
	// the deep live queue and a late shell heartbeat for the last step.
	inline constexpr unsigned level_budget(unsigned budget, bool story, std::size_t pending,
		std::uint64_t initial, std::uint64_t frame, std::uint64_t main, std::uint64_t now)
	{
		if (!story || pending < 2 * burst_threshold || frame <= initial || now < frame) return budget;
		const bool shell_late = main > initial && now >= main && now - main >= 100;
		return (std::min)(budget, shell_late && now - frame >= 100 ? 1u : 2u);
	}

	// The scheduler is the only producer. Count all outstanding jobs,
	// including ones outside a recently narrowed memory window. Jobs can
	// finish during this check, in which case the next probe sees the slot.
	template <typename Load>
	bool optimizer_full(unsigned limit, unsigned workers, Load load)
	{
		unsigned active = 0;
		for (unsigned i = 0; i < workers; ++i)
			if (load(i) && ++active >= limit) return true;
		return false;
	}

	// The clock and heartbeat use steady milliseconds, unlike the
	// job ages below, which are in microseconds.
	inline constexpr bool fight_advancing(bool adaptive, std::uint64_t initial, std::uint64_t frame, std::uint64_t now)
	{
		return adaptive && frame > initial && now >= frame && now - frame < 100;
	}

	// A fight load in .33 still had 17 queued materials and six in
	// progress after several seconds without a delivery. Only consider
	// draining an existing burst after the first frame of this launch.
	inline constexpr bool fight_loading(bool active, std::uint64_t initial, std::uint64_t frame, std::uint64_t now)
	{
		return active && frame > initial && now >= frame && now - frame >= 100 && now - frame < 5'000;
	}

	// A regular worker can win the opening draw ahead of the primary.
	// Fast hits cannot retrigger a boost. Only a congested MK9 queue
	// may renew the same worker's priority for one more visible effect.
	struct draw_priority
	{
		bool normal = false;
		std::uint64_t eligible = 0;
		bool lbp2 = false;
		bool pressure = false;
		bool optimizing{}, advancing{};
		bool renewed{}, loading{}, shared_live{};

		// Large level changes leave independent materials in the queue
		// for seconds. Lend the second slot earlier in deep bursts. Keep
		// an overdue visible tail eligible while a slow job is in flight.
		bool story_slot(unsigned lane, unsigned depth, unsigned active, std::uint64_t age) const
		{
			if (!assist_lbp2(lane, depth)) return false;
			if (depth >= 16 && active >= 3 && age >= 500'000 && shared_live) return true;
			if (age < 1'000'000) return false;
			return depth >= 8 ? active >= 3 : shared_live && active != 0;
		}

		// A short burst in LBP3 can leave an effect missing for many
		// frames even when the primary is occupied. Lend its priority
		// slot to an existing worker only during live, uncongested play.
		bool assist_lbp3(unsigned lane, unsigned depth) const
		{
			return lane < cold_lane && depth && depth < minimum_queue(cold_lane) &&
				advancing && !optimizing && !pressure;
		}

		// Story level changes in BCUS98372 can leave 40+ pending draws.
		// Share up to two normal-priority slots among the six regular
		// workers. Borrowed workers always keep their background priority.
		bool assist_lbp2(unsigned lane, unsigned depth) const
		{
			return lbp2 && lane < cold_lane && depth && advancing && !optimizing && !pressure;
		}

		void select(unsigned lane, unsigned depth, unsigned recent, std::uint64_t age, std::uint64_t now,
			bool persistent = false, bool opening = false, bool mk9 = false, bool lbp3 = false,
			bool congested = false, bool isolated = false, bool drain = false, bool repeated = false)
		{
			// Even the last item can still be missing on screen. Require
			// consecutive frame demand for the small-queue exception.
			// Under prolonged visible demand, let the primary recover after
			// 100 ms instead of 350 ms. It still alternates with low priority,
			// including a low claim forced by guest or mixer pressure.
			// A persistent LBP2 state can wait over half a second even
			// with only one or two jobs queued. Share the deep-queue
			// cooldown for those claims and keep it through the middle
			// of a draining queue while the story is advancing.
			const bool story = assist_lbp2(lane, depth);
			const bool overdue = persistent && age >= 500'000 &&
				(depth >= 16 || (lbp2 && depth && depth <= 2) || story || (mk9 && depth));
			const bool cooled = now >= eligible || (overdue && eligible - now <= 250'000);
			// MK9 can enter a multi-second driver call before the second
			// frame requests the draw. During optional SPU optimization,
			// also admit one fresh, isolated start after 500 ms of quiet.
			// Audio, memory and guest waits remain hard gates.
			const bool fight = mk9 && (advancing || drain) && lane < cold_lane && depth &&
				((opening && (!optimizing || (isolated && depth == 1))) ||
					(persistent && age >= (optimizing ? 250'000u : 100'000u)));
			// An isolated story draw can enter the driver before the SPU
			// optimizer quiets down. It still needs a real idle gap and
			// can only use the existing first priority slot.
			const bool story_start = lbp2 && advancing && lane < cold_lane && opening && isolated && depth == 1;
			const bool material = story_start || (((lbp3 && assist_lbp3(lane, depth)) || story) &&
				(opening || (persistent && age >= 100'000)));
			const bool primary = !optimizing && !lane &&
				(opening || (age >= 33'333 && ((depth >= 3 && recent >= 2) || persistent)));
			// When other workers remain inside the driver for seconds,
			// alternating after a long compile can leave a priority slot
			// idle for another whole compile. Reuse it for one overdue
			// request only. The queue must still award a free slot.
			renewed = congested && fight && persistent && age >= 500'000 &&
				normal && !renewed && eligible && !pressure && !optimizing;
			// Alternation protects the game during a sustained burst. It
			// should not demote a separate arena's first effect because
			// the same worker happened to run the last one seconds ago.
			const bool rested = (fight || story) && opening && eligible && now >= eligible && now - eligible >= 650'000;
			normal = renewed || (!pressure && (!normal || rested) && cooled && (primary || fight || material || repeated));
		}

		void finished(std::uint64_t now) { eligible = now + 350'000; }
	};

	template<typename Job>
	class draw_queue
	{
		struct entry
		{
			demand misses;
			std::unique_ptr<Job> job;
			unsigned lane;
			std::uint32_t previous = 0;
			std::uint64_t queued = 0, ticket = 0;
			std::uint32_t active = 0;
			unsigned observed = 0;
		};
		std::mutex lock;
		std::list<entry> waiting;
		// A speculative rebuild has no FIFO position or visible ticket.
		// Keep one separate slot so even a forced oldest-first turn serves
		// a real draw. The producer owns admission and cancellation.
		std::unique_ptr<Job> prediction;
		demand prediction_owner;
		std::atomic<bool> predicted{};
		typename std::list<entry>::iterator sweep = waiting.end();
		std::uint64_t sequence{}, last_request{}, opening{}, followup{};
		unsigned turn{};
		std::atomic<unsigned> queued[private_lane]{};
		std::atomic<unsigned> depth{}, in_flight{};
		std::atomic<bool> promotion{}, fight_promotion{};
		pipeline_activity* const activity = nullptr;

	public:
		draw_queue() = default;
		explicit draw_queue(pipeline_activity& monitor) : activity(&monitor) {}

		struct stats
		{
			unsigned claimed{}, helpers{}, deep{}, peak{}, promoted{}, cold_claims{}, final_claims{}, early_helpers{}, scene_claims{}, openings{};
			std::uint64_t longest_us{};
			unsigned persistent{}, persistent_promoted{}, fight_extra{}, fight_peak{}, fight_redirects{};
			unsigned fight_followups{}, fight_drains{};
			unsigned lbp2_recurring{}, lbp2_promoted{}, lbp2_helpers{}, lbp2_redirects{}, fight_isolated{};
			unsigned early_repeats{}, story_isolated{};
			std::uint64_t persistent_wait_us{};
		};

	private:
		stats totals{};

		// Live workers pass a clock. Sample inside the lock so a delayed
		// worker cannot claim a job before its recorded submission time.
		// Fixed timestamps also support the mailbox and deterministic tests.
		static std::uint64_t timestamp(const auto& source)
		{
			if constexpr (requires { source(); }) return source();
			else return source;
		}

	public:
		// Nominal lanes support load balancing and diagnostics. No worker
		// owns a queued job. An idle helper can take the next one even when
		// the scene has stopped making new pipeline requests.
		unsigned assigned(unsigned lane) const { return lane < draw_lanes ? queued[lane].load(std::memory_order_relaxed) : 0; }
		unsigned pending() const { return depth.load(std::memory_order_acquire); }
		unsigned running() const { return in_flight.load(std::memory_order_relaxed); }

		bool has_prediction() const { return predicted.load(std::memory_order_acquire); }
		std::unique_ptr<Job> take_prediction()
		{
			std::unique_ptr<Job> job;
			demand owner;
			{
				std::lock_guard guard(lock);
				if (!waiting.empty() || running() || !prediction) return {};
				job = std::move(prediction);
				owner = std::move(prediction_owner);
				predicted.store(false, std::memory_order_release);
			}
			// A real draw may have rebuilt the same pipeline while this
			// job waited. Release its callback outside the queue lock.
			if (!owner->begin_prediction()) return {};
			return job;
		}

		bool eligible(unsigned lane, unsigned waiting_count, bool automatic) const
		{
			return waiting_count >= minimum_queue(lane) ||
				(automatic && short_burst(lane, waiting_count, running()));
		}

		template<typename Time, typename... Args>
		unsigned submit(unsigned lane, Time clock, demand misses, Args&&... args)
		{
			auto next = std::make_unique<Job>(std::forward<Args>(args)...);
			std::lock_guard guard(lock);
			if (lane < private_lane && misses->speculative)
			{
				if (!prediction && waiting.empty() && !running())
				{
					prediction = std::move(next);
					prediction_owner = std::move(misses);
					predicted.store(true, std::memory_order_release);
				}
				return 0;
			}
			const auto now = timestamp(clock);
			if (lane < private_lane && waiting.empty())
			{
				const bool quiet = !last_request || (now >= last_request && now - last_request >= 500'000);
				if (!running())
				{
					opening = quiet ? now : 0;
					followup = 0;
				}
				else if (quiet)
				{
					// A previous job can still be inside the driver several
					// seconds after the last draw was submitted.
					followup = now;
				}
			}
			last_request = now;
			waiting.push_back({std::move(misses), std::move(next), lane, 0, now, sequence++});
			const auto size = static_cast<unsigned>(waiting.size());
			if (size > totals.peak) totals.peak = size;
			if (lane < private_lane) ++queued[lane];
			depth.store(size, std::memory_order_release);
			if (activity) activity->queue_size(size);
			return size;
		}

		template<typename... Args>
		void push(demand misses, Args&&... args)
		{
			submit(private_lane, 0, std::move(misses), std::forward<Args>(args)...);
		}

		template<typename Time = std::uint64_t>
		std::unique_ptr<Job> take(unsigned lane = private_lane, Time clock = {}, draw_priority* priority = nullptr,
			draw_flight* flight = nullptr, bool prioritize_scene = false, bool mk9 = false, bool lbp3 = false)
		{
			std::lock_guard guard(lock);
			const auto waiting_count = static_cast<unsigned>(waiting.size());
			if (flight && flight->count) return {};
			auto best = waiting.begin();
			bool deep = false;
			unsigned active_hits = 0;
			std::pair<unsigned, std::uint32_t> top{};
			// Reserve an oldest-first turn even under continuous demand.
			// Give a moving scene seven of eight claims in deep bursts.
			const bool scene = prioritize_scene && flight && lane < private_lane;
			const bool lbp2 = scene && priority && priority->lbp2;
			const bool story = lbp2 && priority->assist_lbp2(lane, waiting_count);
			const bool short_queue = (story && waiting_count < 16) ||
				(scene && lbp3 && priority && priority->assist_lbp3(lane, waiting_count));
			const unsigned fifo_period = scene && waiting_count >= 16 ? 8u : 4u;
			bool extra_deadline = false;
			if (scene && lane >= gameplay_workers(mk9)) return {};
			if (!eligible(lane, waiting_count, flight != nullptr)) return {};
			const bool ranked = ++turn % fifo_period != 0;
			// While a fight or LBP2 story backlog drains, a fourth claim can
			// strand a visible effect behind a shot no longer being drawn.
			// Keep every eighth claim unconditionally oldest first. Borrow
			// only the extra shallow FIFO turn, under live contention.
			const bool redirect = !ranked && turn % 8 == 4 && scene && (mk9 || story) && waiting_count > 1 &&
				priority && priority->advancing && !priority->pressure && running() >= 3 &&
				!best->misses->visibility(scene_frame.load(std::memory_order_relaxed));
			if ((ranked || redirect) && waiting.size() > 1)
			{
				// MK9 can still have seconds of work left below 16 jobs.
				// Keep the midpoint turn for overdue visible draws as the
				// queue shrinks. The oldest-first turn is always reserved.
				// A 71-job arena change can strand low-frequency passes behind
				// bursts of new geometry. Serve persistent, one-second-old
				// effects on turns 2 and 6. Keep turn 4 for the usual deadline
				// and turn 8 strictly oldest first, including off-screen jobs.
				extra_deadline = scene && (mk9 || story) && waiting_count >= 16 && turn % 4 == 2;
				const bool overdue_turn = extra_deadline ||
					((waiting_count >= 16 || mk9 || short_queue) && turn % fifo_period == fifo_period / 2);
				const bool shallow = short_queue || (mk9 && waiting_count < 16);
				const auto overdue_age = extra_deadline ? 1'000'000u : shallow ? 250'000u : 500'000u;
				const auto scan_time = (overdue_turn || redirect) && scene ? timestamp(clock) : 0;
				// Compare with weighted hits during the same bounded scan.
				const auto frame = scene_frame.load(std::memory_order_relaxed);
				auto by_hits = best;
				std::pair<unsigned, std::uint32_t> strongest{};
				bool checked = false, occupied = false;
				const auto inspect = [&](auto it, bool beyond_first_64)
				{
					const auto hits = it->misses->hits.load(std::memory_order_acquire);
					const std::uint32_t recent = hits - it->previous;
					if (recent)
					{
						it->previous = hits;
						it->observed = turn;
						it->active = recent;
					}
					// Let other workers see a batch of simultaneous misses for
					// one round. Once expired, it gets no persistence boost.
					const auto count = turn - it->observed < (scene ? draw_lanes : 4u) ? it->active : 0u;
					auto score = std::pair{recent ? 2u : count ? 1u : 0u, count};
					if (score > strongest || (score == strongest && it->ticket < by_hits->ticket))
					{
						strongest = score;
						by_hits = it;
					}
					if (scene)
					{
						const auto visible = it->misses->visibility(frame);
						// Do not trade a stale claim for a transient pass, a
						// fresh request or a duplicate translation. If none
						// qualify, best remains the original FIFO entry.
						if (redirect)
						{
							if (visible != 2 || scan_time < it->queued || scan_time - it->queued < overdue_age) return;
							if constexpr (requires(const Job& job) { job.uwp_inflight_shader(); })
								if (it->job->uwp_inflight_shader()) return;
						}
						if (visible)
						{
							// Prefer independent driver translations within two
							// hit bands. A persistent draw always outranks a
							// one-frame variant, even if its pair is already busy.
							score.first = 4u + visible * 64u + std::bit_width(count);
							// Halfway between forced FIFO claims, serve the oldest
							// overdue persistent material. A single
							// draw per frame can otherwise lose to every later batch.
							if (overdue_turn && visible == 2 &&
								scan_time >= it->queued && scan_time - it->queued >= overdue_age)
								score = {192u, 0u};
							if constexpr (requires(const Job& job) { job.uwp_inflight_shader(); })
							{
								if (!redirect && score.first >= top.first && it->job->uwp_inflight_shader())
									score.first -= 2;
							}
						}
					}
					else if (lane < private_lane && count && it->misses->persistent(frame))
						score.first += 2;
					const bool similar = scene && score.first > 2 && score.first == top.first;
					if (!similar && score < top) return;
					if (similar || score == top)
					{
						bool prefer = score > top || (score == top && it->ticket < best->ticket);
						// On an otherwise equal claim, try independent shader
						// work. If every candidate is busy the oldest still wins.
						if constexpr (requires(const Job& job) { job.uwp_inflight_shader(); })
						{
							if (lane < private_lane && it != best)
							{
								if (!checked)
								{
									occupied = best->job->uwp_inflight_shader();
									checked = true;
								}
								if (prefer || occupied)
								{
									const bool busy = it->job->uwp_inflight_shader();
									if (busy != occupied) prefer = !busy;
								}
							}
						}
						if (!prefer) return;
					}
					top = score;
					best = it;
					active_hits = count;
					deep = beyond_first_64;
					checked = false;
				};
				const auto size = static_cast<unsigned>(waiting.size());
				auto first = waiting.begin();
				if (size <= 256)
				{
					for (unsigned i = 0; i < size; ++i)
						inspect(first++, i >= 64);
				}
				else
				{
					// Keep the 256-entry work bound while rotating through the
					// middle of long queues. List insertion keeps sweep valid.
					auto last = waiting.end();
					for (unsigned i = 0; i < 96; ++i)
					{
						inspect(first++, i >= 64);
						inspect(--last, true);
					}
					if (sweep == waiting.end() || sweep->ticket < first->ticket || sweep->ticket >= last->ticket)
						sweep = first;
					for (unsigned i = 0; i < 64 && sweep != last; ++i)
						inspect(sweep++, true);
				}
				if (redirect && best != waiting.begin())
				{
					if (mk9) ++totals.fight_redirects;
					else ++totals.lbp2_redirects;
				}
				if (scene && top.first > 2 && by_hits != best) ++totals.scene_claims;
				if (top.first > 2 && by_hits != best && best->misses->persistent(frame) && !by_hits->misses->persistent(frame))
					scene_promotions.fetch_add(1, std::memory_order_relaxed);
			}
			// The .34 MK9 peak spent 16 ms waiting and 2.85 s in Vulkan.
			// Count repeats on a single-item or FIFO claim too. These skip
			// the score scan, and a boost after dispatch would be too late.
			// Only use a free primary slot for a current, independent pass.
			const bool repeat_candidate = scene && (mk9 || story) && priority && priority->advancing &&
				!priority->pressure && !priority->optimizing && !priority->normal &&
				waiting_count <= 3 && !promotion.load(std::memory_order_relaxed) &&
				best->misses->hits.load(std::memory_order_acquire) >= 2;
			// A worker can spend seconds inside the driver before the
			// next visible pass is submitted. Let a regular worker take
			// an unused normal slot even when it was not lane zero that
			// reached the new material. Beyond four queued jobs require
			// repeated demand. The frame, age and shader checks below
			// still apply, even on an oldest-first turn.
			const bool live = scene && priority && priority->shared_live && lane < cold_lane &&
				priority->advancing && !priority->pressure && !priority->optimizing &&
				!priority->normal && (waiting_count <= 4 ||
					best->misses->hits.load(std::memory_order_acquire) >= 2);
			// Check before registering the new pair so a draw cannot
			// collide with itself on a single-item or FIFO turn.
			bool independent = true;
			if constexpr (requires(const Job& job) { job.uwp_inflight_shader(); })
			{
				if (live || (scene && (mk9 || story) && priority &&
					(repeat_candidate || (mk9 && (followup || priority->loading)) || priority->normal || promotion.load(std::memory_order_relaxed))))
					independent = !best->job->uwp_inflight_shader();
			}
			if constexpr (requires(const Job& job) { job.uwp_claim_shader(lane); })
			{
				if (lane < private_lane) best->job->uwp_claim_shader(lane);
			}
			if (best->lane < private_lane) --queued[best->lane];
			++totals.claimed;
			totals.helpers += lane >= 2 && lane < private_lane;
			totals.cold_claims += lane == cold_lane;
			totals.final_claims += lane == 7;
			totals.deep += deep;
			const auto now = timestamp(clock);
			const auto age = now >= best->queued ? now - best->queued : 0;
			if (flight && lane < private_lane && best->lane < private_lane)
			{
				best->misses->claimed = now;
				best->misses->queue_us = age;
			}
			if (age > totals.longest_us) totals.longest_us = age;
			if (priority || (scene && (mk9 || lbp3)))
			{
				// Include single-item and FIFO turns, which skip the score scan.
				const auto frame = scene_frame.load(std::memory_order_relaxed);
				const bool visible = flight && best->misses->persistent(frame);
				if (scene && mk9 && waiting_count >= 16)
				{
					const bool overdue = visible && age >= 1'000'000;
					note_burst(overdue, overdue && extra_deadline);
				}
				if (priority)
				{
					const bool first = scene && opening && now >= opening && now - opening < 33'333 &&
						best->misses->visibility(frame);
					const bool isolated = first && (mk9 || lbp2) && priority->optimizing && waiting_count == 1 && !running();
					const auto active = running();
					// When one driver call holds a slot for seconds, the
					// final pass can still be absent every frame. Allow the
					// spare slot on sustained demand even as the queue empties.
					const bool tail = scene && mk9 && priority->shared_live && priority->advancing &&
						!priority->optimizing && !priority->pressure && active && independent &&
						visible && age >= 1'000'000 && lane < cold_lane;
					const bool congested = scene && mk9 && priority->normal && independent && (active >= 3 || tail);
					// The renderer may enqueue the next pass of a fight a few
					// microseconds later. Once claimed it cannot be promoted,
					// even if the next 200 frames all miss the same material.
					const bool fresh = scene && mk9 && active && independent && priority->advancing &&
						!priority->optimizing && followup && now >= followup && now - followup < 33'333 &&
						best->misses->visibility(frame);
					// No first-use guesses during a long frame. Only help an
					// independent, overdue pass with consecutive demand and
					// enough other work that the normal slots might sit idle.
					const bool drain = scene && mk9 && priority->loading && !priority->optimizing &&
						independent && visible && age >= 500'000 && active >= 3 && waiting_count >= 4;
					const bool repeated = repeat_candidate && !first && !fresh && independent && now >= best->queued &&
						age < 33'333 && static_cast<std::uint32_t>(best->misses->seen.load(std::memory_order_relaxed)) == frame;
					// .36 had 16 demand jobs, 15 with at least a second
					// of driver work. Queue delays peaked near 300 ms and
					// the half-second priority threshold missed these jobs.
					// Use only a current, independent request. A second MK9
					// slot still requires repeated or persistent demand.
					const bool current = live && independent && now >= best->queued && age < 500'000 &&
						static_cast<std::uint32_t>(best->misses->seen.load(std::memory_order_relaxed)) == frame;
					const bool take_idle = current && !promotion.load(std::memory_order_relaxed) &&
						(first || (active && (visible || age < 33'333)));
					const bool pair_live = current && mk9 && active && !first && !fresh && !drain &&
						(visible || best->misses->hits.load(std::memory_order_acquire) >= 2);
					priority->select(lane, waiting_count, active_hits, age, now, visible, first || fresh, scene && mk9, scene && lbp3,
						congested, isolated, drain, repeated || take_idle || pair_live);
					if (scene && (mk9 || lbp3 || lbp2 || priority->shared_live) && priority->normal)
					{
						// A slow driver call may occupy the first slot for seconds.
						// An independent LBP2 material can use the same second
						// slot as MK9 under sustained demand. The fresh
						// follow-up and frame-gap exceptions are MK9 only.
						const bool overdue_story = story && priority->story_slot(lane, waiting_count, active, age) &&
							independent && visible;
						if (!promotion.exchange(true, std::memory_order_acq_rel))
							flight->promotion = &promotion;
						else if ((fresh || drain || tail || pair_live || overdue_story || (mk9 && priority->advancing && !priority->optimizing &&
							independent && visible && age >= 500'000 && waiting_count + active >= 4)) &&
							!fight_promotion.exchange(true, std::memory_order_acq_rel))
						{
							flight->promotion = &fight_promotion;
							if (mk9) ++totals.fight_extra;
						}
						else priority->normal = false;
					}
					totals.promoted += priority->normal;
					totals.openings += first && priority->normal;
					totals.fight_isolated += mk9 && isolated && priority->normal;
					totals.story_isolated += lbp2 && isolated && priority->normal;
					totals.early_repeats += repeated && priority->normal;
					if (mk9 && priority->normal)
					{
						totals.fight_drains += drain;
						totals.fight_followups += fresh;
						if (first) followup = opening;
						else if (fresh) followup = 0;
					}
					if ((mk9 || lbp3 || lbp2 || priority->shared_live) && first && priority->normal) opening = 0;
					if (lbp2)
					{
						totals.lbp2_recurring += visible;
						totals.lbp2_promoted += visible && priority->normal;
						totals.lbp2_helpers += lane && priority->normal;
					}
				}
				if (scene && lbp3 && visible)
					lbp3_claims.record(age, priority && priority->normal);
				if (scene && mk9 && visible)
				{
					const bool promoted = priority && priority->normal;
					++totals.persistent;
					totals.persistent_promoted += promoted;
					if (age > totals.persistent_wait_us) totals.persistent_wait_us = age;
					mk9_claims.record(age, promoted);
				}
			}
			if (!lane) opening = 0;
			if (flight)
			{
				flight->count = &in_flight;
				const auto active = in_flight.fetch_add(1, std::memory_order_relaxed) + 1;
				if (scene && mk9 && active > totals.fight_peak) totals.fight_peak = active;
				totals.early_helpers += waiting_count < minimum_queue(lane);
			}
			auto job = std::move(best->job);
			if (sweep == best) ++sweep;
			waiting.erase(best);
			depth.store(static_cast<unsigned>(waiting.size()), std::memory_order_release);
			if (activity) activity->queue_size(static_cast<unsigned>(waiting.size()));
			return job;
		}

		stats clear()
		{
			std::lock_guard guard(lock);
			waiting.clear();
			prediction.reset();
			prediction_owner.reset();
			predicted.store(false, std::memory_order_release);
			sweep = waiting.end();
			sequence = last_request = opening = followup = 0;
			turn = 0;
			for (auto& count : queued) count = 0;
			depth = 0;
			if (activity) activity->queue_size(0);
			return std::exchange(totals, stats{});
		}
	};

	// Automatic draws use no per-worker tokens. Preserve the token queue for
	// manual settings independently so no wake can consume the wrong job.
	template<typename Job> inline draw_queue<Job> shared_draws{graphics};

	// A worker can be busy with a private batch even when its public queue is empty.
	template <typename Load>
	std::uint32_t least_loaded(std::uint32_t start, std::uint32_t count, Load load)
	{
		if (!count) return 0;
		std::uint32_t best = start % count;
		auto min_work = load(best);
		for (std::uint32_t i = 1; i < count && min_work; ++i)
		{
			const auto candidate = (start + i) % count;
			const auto work = load(candidate);
			if (work < min_work)
			{
				best = candidate;
				min_work = work;
			}
		}
		return best;
	}

	inline std::atomic<std::uint32_t> pipeline_builds{}, busy{};
	// Background LLVM workers publish pressure only while blocked by the
	// existing memory gate. Never reset a live gauge on a game change.
	inline std::atomic<std::uint32_t> memory_waiters{}, memory_stalls{};
	inline bool custom_pipeline_limit = false; // Read once before Vulkan startup.
	struct optimizer_wait
	{
		bool waiting = false;
		void begin()
		{
			if (waiting) return;
			waiting = true;
			++memory_waiters;
			++memory_stalls;
		}
		~optimizer_wait() { if (waiting) --memory_waiters; }
		optimizer_wait() = default;
		optimizer_wait(const optimizer_wait&) = delete;
		optimizer_wait& operator=(const optimizer_wait&) = delete;
	};

	// The reservation covers waiting in the mailbox, the worker's private
	// batch, compilation and its callback. Inline work is never queued.
	struct pipeline_load
	{
		std::atomic<std::uint32_t> count{};
		std::atomic<unsigned> lane{private_lane};
		void reserve() { ++count; }
		struct running
		{
			pipeline_load& owner;
			explicit running(pipeline_load& load) : owner(load) { ++busy; }
			~running() { --owner.count; --busy; }
			running(const running&) = delete;
			running& operator=(const running&) = delete;
		};
	};

	// Shader preload links can enter Vulkan without an async worker.
	// Keep the first two minutes and any live draw backlog clear of
	// background snapshots. Quit uses a separate, unconditional path.
	inline constexpr bool capture_allowed(std::uint64_t age_us, unsigned workers, unsigned waiters,
		const pipeline_sample& jobs)
	{
		return age_us >= 120'000'000 && !workers && !waiters && !jobs.active && !jobs.queued;
	}

	inline constexpr bool capture_fits(std::uint64_t bytes, std::uint64_t free_bytes, unsigned reserve_mib)
	{
		const auto reserve = std::uint64_t{reserve_mib < 1280 ? 1280u : reserve_mib} << 20;
		return bytes && free_bytes >= reserve && bytes <= free_bytes - reserve;
	}

	// Avoid asking the driver to serialize the entire cache during a burst.
	// Bound the delay for games that keep generating pipelines indefinitely.
	inline constexpr bool save_due(bool changed, bool quiet, bool compiling, std::uint64_t since_save_us)
	{
		return changed && ((!compiling && (quiet || since_save_us >= 60'000'000)) || since_save_us >= 120'000'000);
	}
}
