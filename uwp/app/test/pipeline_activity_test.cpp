#include "uwp_compile_work.h"
#include "uwp_pipeline_store.h"
#include "uwp_spu_startup_report.h"
#include "uwp_diagnostics.h"

#include <array>
#include <barrier>
#include <cassert>
#include <cstring>
#include <optional>
#include <thread>

static void test_live_ages()
{
	uwp_work::pipeline_activity activity;
	const auto a = activity.enter(0);
	const auto b = activity.enter(50);
	assert(activity.snapshot(0).oldest_ms == 0);
	auto live = activity.snapshot(400);
	assert(live.active == 2 && live.peak == 2 && live.oldest_ms == 400 && !live.completed);
	activity.leave(a, 500);
	const auto c = activity.enter(501);
	live = activity.snapshot(600);
	assert(live.oldest_ms == 550 && live.longest_ms == 500 && live.completed == 1);
	activity.leave(c, 610);
	activity.leave(b, 46'957);
	live = activity.snapshot(47'500);
	assert(!live.active && !live.oldest_ms && live.completed == 3 && live.longest_ms == 46'907);
	activity.reset();
	live = activity.snapshot(47'500);
	assert(!live.active && !live.peak && !live.completed && !live.longest_ms);

	// Extra inline calls still contribute to totals if the timestamp slots
	// are exhausted. No worker may overwrite another worker's start.
	std::array<uwp_work::pipeline_activity::ticket, 40> calls;
	for (auto& call : calls) call = activity.enter(80);
	assert(activity.snapshot(100).active == calls.size());
	for (const auto call : calls) activity.leave(call, 90);
	live = activity.snapshot(100);
	assert(!live.active && !live.oldest_ms && live.completed == calls.size() && live.peak == calls.size());
}

static void test_optimizer_titles()
{
	using namespace uwp_work;
	for (const auto title : {"BLUS30522", "BLES01132", "NPUB30668", "NPEB00847", "BLUS30902", "BLES01508"})
	{
		const auto automatic = optimizer_for(title, true);
		const auto manual = optimizer_for(title, false);
		assert(!automatic.lbp2 && automatic.watch_stalls && automatic.share_cpu);
		assert(!manual.lbp2 && !manual.watch_stalls && !manual.share_cpu);
		assert(!manual.prioritize_live(true, 128));
		assert(!automatic.prioritize_live(false, 128)); // Standard or pre-boot
		assert(!automatic.prioritize_live(true, 63) && automatic.prioritize_live(true, 64));
		// Keep progress through a large burst, then restore all slots on
		// the very next frame. Ignore a heartbeat from the preceding boot.
		const auto budget = [&](std::uint64_t last, unsigned jobs, unsigned gpu)
		{
			return optimizer_budget(4, automatic.share_cpu ? gpu : 0, false, false,
				automatic.watch_stalls && stalled_burst(jobs, 100, last, 1000, false));
		};
		assert(budget(100, 128, 0) == 4);
		assert(budget(900, 128, 0) == 2);
		assert(budget(901, 128, 0) == 4);
		assert(budget(901, 128, 4) == 3);
		assert(budget(900, 63, 0) == 4);
	}
	for (const auto title : {"", "MK9", "BLES01508X", "BCUS98362", "BLUS00000"})
	{
		const auto next = optimizer_for(title, true);
		assert(!next.lbp2 && !next.watch_stalls && !next.share_cpu);
	}
	for (bool automatic : {false, true})
	{
		const auto lbp2 = optimizer_for("BCUS98372", automatic);
		assert(lbp2.lbp2 && lbp2.watch_stalls && lbp2.share_cpu == automatic);
		for (const auto title : {"BCUS98148", "BCUS98119"})
		{
			const auto old = optimizer_for(title, automatic);
			assert(!old.lbp2 && !old.watch_stalls && old.share_cpu == automatic);
		}
	}
}

static void test_live_pressure()
{
	uwp_work::pipeline_activity activity;
	uwp_work::draw_relief spare;
	const auto a = activity.enter(750);
	const auto b = activity.enter(900);
	assert(!spare.delay_us(4, true, 64, 1, 10, 900, 1000, activity));
	const auto c = activity.enter(950);
	for (unsigned lane : {0u, 1u, 2u, 6u, 7u})
		assert(!spare.delay_us(lane, true, 64, 1, 10, 900, 1000, activity));
	assert(!spare.delay_us(4, false, 64, 1, 10, 900, 1000, activity)); // LBP1, pause or suspend
	assert(!spare.delay_us(4, true, 64, 1, 900, 900, 1000, activity)); // previous session
	assert(!spare.delay_us(4, true, 64, 1, 10, 901, 1000, activity)); // frame moving
	assert(!spare.delay_us(4, true, 64, 1, 10, 899, 999, activity)); // driver <250 ms
	assert(!spare.delay_us(4, true, 63, 1, 10, 900, 1000, activity)); // quiet compiler
	assert(!spare.delay_us(4, true, 64, 0, 10, 900, 1000, activity)); // no live optimizer
	assert(!activity.snapshot(1000).deferred);
	for (unsigned lane = 3; lane <= 5; ++lane)
	{
		const unsigned limit = 250 + (lane - 3) * 125;
		assert(spare.delay_us(lane, true, 64, 1, 10, 900, 1000, activity) == 16'000);
		assert(spare.delay_us(lane, true, 64, 1, 10, 900, 999 + limit, activity) == 1000);
		assert(!spare.delay_us(lane, true, 64, 1, 10, 900, 1000 + limit, activity));
	}
	assert(activity.snapshot(1500).deferred == 6);
	assert(spare.delay_us(3, true, 64, 2, 10, 900, 1600, activity));
	activity.leave(a, 1601);
	assert(!spare.delay_us(3, true, 64, 2, 10, 900, 1602, activity)); // pressure lifted
	activity.leave(b, 1603);
	activity.leave(c, 1604);

	// A burst during a fight, before any frame has actually stalled.
	const auto one = activity.enter(2100);
	const auto two = activity.enter(2150);
	for (unsigned lane : {0u, 1u, 2u, 6u, 7u})
		assert(!spare.delay_us(lane, true, 100, 3, 10, 2195, 2200, activity, true));
	assert(!spare.delay_us(3, false, 100, 3, 10, 2195, 2200, activity, true));
	assert(!spare.delay_us(3, true, 100, 3, 10, 2195, 2200, activity, false));
	assert(!spare.delay_us(3, true, 100, 3, 10, 2195, 2199, activity, true));
	assert(!spare.delay_us(3, true, 100, 3, 2195, 2195, 2200, activity, true));
	assert(!spare.delay_us(3, true, 63, 3, 10, 2195, 2200, activity, true));
	assert(!spare.delay_us(3, true, 64, 1, 10, 2195, 2200, activity, true));
	assert(spare.delay_us(3, true, 64, 2, 10, 2195, 2200, activity, true) == 16'000);
	assert(spare.delay_us(3, true, 64, 2, 10, 2440, 2449, activity, true) == 1000);
	assert(!spare.delay_us(3, true, 64, 2, 10, 2440, 2450, activity, true));
	activity.leave(one, 2451);
	assert(!spare.delay_us(3, true, 64, 2, 10, 2440, 2452, activity, true));
	activity.leave(two, 2453);
}

static void test_visible_queue()
{
	uwp_work::pipeline_activity activity;
	uwp_work::draw_queue<unsigned> q(activity);
	for (unsigned i = 0; i < 87; ++i)
		q.submit(i % 2, 0, std::make_shared<uwp_work::draw_demand>(0), i);
	assert(activity.snapshot(1).queued == 87);
	// All three unthrottled workers can drain the burst even if the
	// remaining helpers never get to claim a job.
	std::array<std::atomic<unsigned>, 87> seen{};
	std::array<std::thread, 3> workers;
	for (unsigned i = 0; i < workers.size(); ++i)
		workers[i] = std::thread([&, i]
		{
			while (auto job = q.take(i, 1))
			{
				const auto ticket = activity.enter(1);
				++seen.at(*job);
				activity.leave(ticket, 2);
			}
		});
	for (auto& worker : workers) worker.join();
	for (const auto& hits : seen) assert(hits == 1);
	auto live = activity.snapshot(10);
	assert(live.peak_queued == 87 && !live.queued && !live.active && live.completed == 87);
	q.submit(0, 2, std::make_shared<uwp_work::draw_demand>(0), 0);
	q.clear();
	assert(!activity.snapshot(10).queued);
	activity.reset();
	assert(!activity.snapshot(10).peak_queued);
}

static void test_short_bursts()
{
	using namespace uwp_work;
	// One enqueue per worker, with all previous jobs still in progress.
	// The fourth through sixth worker get a wake even with depth one.
	static_assert(!wake_helper(3, 0, 1, 3, false));
	static_assert(!wake_helper(4, 0, 1, 3, true));
	static_assert(!wake_helper(5, 0, 1, 4, true));
	static_assert(!wake_helper(6, 0, 1, 6, true));
	static_assert(wake_helper(6, 0, 32, 0, true));
	static_assert(wake_helper(4, 0, 6, 0, false));
	static_assert(wake_helper(5, 0, 12, 0, false));
	static_assert(!short_burst(5, 0, 6));
	draw_queue<unsigned> q;
	std::array<std::optional<draw_flight>, 6> flights;
	for (unsigned i = 0; i < flights.size(); ++i)
	{
		auto depth = q.submit(0, 1, std::make_shared<draw_demand>(), i);
		assert(depth == 1 && q.running() == i);
		if (i >= 2) assert(wake_helper(i, 0, depth, q.running(), true));
		if (i >= 4) assert(!q.take(i)); // ordinary threshold still applies
		assert(q.eligible(i, depth, true));
		auto job = q.take(i, 2, nullptr, &flights[i].emplace());
		assert(job && *job == i && !q.pending());
	}
	assert(q.running() == 6);
	flights[5].reset();
	q.submit(1, 3, std::make_shared<draw_demand>(), 6);
	assert(q.eligible(5, q.pending(), true));
	flights[1].reset(); // A job finished between wake and claim.
	draw_flight spare;
	assert(!q.take(5, 4, nullptr, &spare) && q.pending() == 1);
	assert(!q.take(4, 4, nullptr, &*flights[4])); // only one job per flight
	for (auto& f : flights) f.reset();
	assert(!q.running() && *q.take(0) == 6);
	const auto stats = q.clear();
	assert(stats.claimed == 7 && stats.early_helpers == 2 && stats.peak == 1);

	// First-use HUD priority requires no second lookup. Repeated scenery
	// still becomes eligible for the guarded primary on a one-job tail.
	scene_frame = 10;
	auto scenery = std::make_shared<draw_demand>();
	q.submit(0, 1, scenery, 0);
	q.submit(1, 2, std::make_shared<draw_demand>(miss_weight(true)), 1);
	assert(*q.take(1, 3) == 1);
	++scene_frame;
	scenery->observe(false);
	draw_priority priority;
	{
		draw_flight primary;
		assert(*q.take(0, 40'000, &priority, &primary) == 0);
		assert(priority.normal && q.running() == 1);
		priority.finished(100'000);
	}
	assert(!q.running() && q.clear().promoted == 1);
	for (unsigned i = 0; i < 4; ++i)
	{
		auto material = std::make_shared<draw_demand>();
		q.submit(0, 1, material, i);
		++scene_frame;
		material->observe(true);
		if (i == 2) scene_frame += 2; // stale after a scene change
		draw_flight primary;
		assert(*q.take(0, i < 2 ? 200'000 : 600'000, &priority, &primary) == i);
		assert(priority.normal == (i == 3)); // fourth, oldest-first turn
	}
	assert(!q.running() && q.clear().promoted == 1);
}

static void test_pair_hints()
{
	using namespace uwp_work;
	shader_pairs pairs;
	pairs.reset();
	const int vs = 0, fs = 0;
	const auto key = shader_pairs::signature(&vs, &fs);
	assert(key && !shader_pairs::signature(&vs, nullptr));
	assert(key != shader_pairs::signature(&fs, &vs));
	pairs.claim(0, key);
	{
		shader_pairs::lease first(pairs, 0);
		assert(pairs.candidate_busy(key));
		assert(pairs.candidate_busy(key));
		assert(!pairs.candidate_busy(0));
		pairs.claim(1, key); // no alternative, the job still runs
		shader_pairs::lease second(pairs, 1);
		assert(pair_conflicts == 1 && pair_duplicates == 1);
		// Neither completed. Returning the lanes must not mark either warm.
	}
	assert(!pairs.pending(key));
	pairs.claim(0, key);
	{
		shader_pairs::lease success(pairs, 0);
		assert(pairs.pending(key));
		success.complete();
	}
	pairs.claim(0, key);
	{
		shader_pairs::lease later(pairs, 0);
		assert(!pairs.pending(key)); // prior completion
	}
	pairs.reset();
	assert(!pair_conflicts && !pair_duplicates);
	pairs.claim(0, key);
	shader_pairs::lease new_device(pairs, 0);
	assert(pairs.pending(key));
}

static void test_borrowed_workers()
{
	using namespace uwp_work;
	static_assert(!wake_helper(6, 0, 15, 6, true) && wake_helper(6, 0, 16, 0, true));
	static_assert(!wake_helper(7, 0, 31, 7, true) && wake_helper(7, 0, 32, 0, true));
	static_assert(!wake_helper(private_lane, 0, 64, 8, true));
	static_assert(borrow_worker(6, 63, 1, false, false) && !borrow_worker(6, 64, 1, false, false));
	static_assert(!borrow_worker(6, 1, 2, false, false) && !borrow_worker(7, 1, 0, false, false));
	static_assert(!borrow_worker(7, 0, 1, false, false) && borrow_worker(7, 0, 0, false, false));
	for (unsigned lane : {6u, 7u})
	{
		assert(!borrow_worker(lane, 0, 0, true, false));
		assert(!borrow_worker(lane, 0, 0, false, true));
		assert(assist_delay(lane, 4096, false, true, true, true) == 16'000);
		assert(assist_delay(lane, 4096, true, false, true, true) == 32'000);
		assert(assist_delay(lane, 1301, false, false, true, true) == 500'000);
	}
	// A queued burst can fill all slots without handing any job out
	// twice. The final slot stops taking work as soon as depth falls.
	draw_queue<unsigned> q;
	for (unsigned i = 0; i < 39; ++i)
		q.submit(i % draw_lanes, 1, std::make_shared<draw_demand>(), i);
	{
		std::array<draw_flight, draw_lanes> active;
		for (unsigned lane = 0; lane < draw_lanes; ++lane)
		{
			auto job = q.take(lane, 2, nullptr, &active[lane], true);
			assert(job && *job == lane && q.running() == lane + 1);
		}
		assert(q.pending() == 31 && !q.take(7, 3));
		assert(!q.assigned(private_lane));
	}
	assert(!q.running());
	const auto stats = q.clear();
	assert(stats.claimed == 8 && stats.helpers == 6 && stats.cold_claims == 1 && stats.final_claims == 1);
}

static void test_opening()
{
	using namespace uwp_work;
	draw_queue<unsigned> q;
	draw_priority priority;
	const auto claim = [&](unsigned now, bool pressure, bool stale)
	{
		q.submit(0, now, std::make_shared<draw_demand>(), 11);
		if (stale) scene_frame += 2;
		draw_flight flight;
		priority.pressure = pressure;
		auto job = q.take(0, now + 1, &priority, &flight, true);
		assert(job && *job == 11);
		if (!priority.normal) return false;
		priority.finished(now + 2);
		return true;
	};
	assert(claim(1, false, false)); // initial scene, no 33 ms wait
	assert(!claim(500'001, false, false)); // never twice in a row
	assert(!claim(900'001, false, false)); // less than 500 ms quiet
	assert(!claim(1'400'001, true, false)); // pressure
	assert(!claim(1'900'001, false, true)); // old scene
	assert(claim(2'400'001, false, false));
	const auto stats = q.clear();
	assert(stats.promoted == 2 && stats.openings == 2);
}

static void test_predicted()
{
	using namespace uwp_work;
	pipeline_activity activity;
	draw_queue<unsigned> queue(activity);
	auto hint = std::make_shared<draw_demand>(1000);
	hint->speculative = true;
	assert(!queue.submit(1, 1, hint, 42));
	assert(queue.has_prediction() && !queue.pending() && !queue.assigned(1));
	assert(!queue.submit(1, 2, hint, 43)); // one slot
	assert(!queue.take(0) && !queue.take(1));
	for (unsigned i = 0; i < 48; ++i)
		queue.submit(0, 3, std::make_shared<draw_demand>(), i);
	for (unsigned i = 0; i < 48; ++i)
	{
		assert(!queue.take_prediction()); // even when a FIFO turn is due
		draw_flight flight;
		auto job = queue.take(1, 4, nullptr, &flight, true);
		assert(job && *job == i && !queue.take_prediction());
	}
	auto job = queue.take_prediction();
	assert(job && *job == 42 && !queue.has_prediction() && !queue.take_prediction());
	assert(activity.snapshot(1).peak_queued == 48);
	auto stats = queue.clear();
	assert(stats.peak == 48 && stats.claimed == 48 && stats.longest_us == 1);
	queue.submit(0, 5, std::make_shared<draw_demand>(), 1);
	assert(!queue.submit(1, 6, hint, 99) && !queue.has_prediction()); // lost enqueue race
	queue.clear();
	queue.submit(1, 7, hint, 55);
	assert(queue.has_prediction() && !queue.clear().claimed && !queue.has_prediction());
	assert(!queue.take_prediction());

	graphics.reset();
	{
		prediction_scope scope;
		graphics_call predicted_call;
		assert(predicting_draw && !graphics.snapshot(0).active);
		std::thread visible([] { assert(!predicting_draw); graphics_call real; });
		visible.join();
	}
	assert(!predicting_draw && graphics.snapshot(0).completed == 1);
	graphics.reset();
}

// Compare two schedules, not wall time. All first-use jobs have equal
// demand. Driver state variants are adjacent and every slot in the wave
// starts before any of them finish. Every draw must be built exactly once.
struct pair_job
{
	unsigned index, key;
	bool tie_break;
	bool uwp_inflight_shader() const
	{
		return tie_break && uwp_work::draw_pairs.candidate_busy(key);
	}
	void uwp_claim_shader(unsigned lane) const { uwp_work::draw_pairs.claim(lane, key); }
};

static unsigned overlap_count(unsigned lanes, unsigned variants, bool tie_break)
{
	using namespace uwp_work;
	draw_pairs.reset();
	draw_queue<pair_job> queue;
	std::array<bool, 91> built{};
	for (unsigned i = 0; i < built.size(); ++i)
		queue.submit(0, 0, std::make_shared<draw_demand>(0), pair_job{i, 1 + i / variants, tie_break});

	unsigned turn = 0;
	while (queue.pending())
	{
		std::array<std::optional<shader_pairs::lease>, private_lane> wave;
		for (unsigned lane = 0; lane < lanes; ++lane)
		{
			auto job = queue.take(lane, 1);
			if (!job) break;
			wave[lane].emplace(draw_pairs, lane);
			assert(!built.at(job->index));
			if (++turn % 4 == 0)
				for (unsigned i = 0; i < job->index; ++i) assert(built[i]);
			built[job->index] = true;
			wave[lane]->complete();
		}
	}
	for (bool once : built) assert(once);
	return pair_duplicates.load();
}

static void test_pair_concurrency()
{
	using namespace uwp_work;
	draw_pairs.reset();
	draw_queue<pair_job> queue;
	std::array<std::atomic<unsigned>, 289> built{};
	std::array<std::thread, private_lane> workers;
	for (unsigned i = 0; i < built.size(); ++i)
		queue.submit(0, 0, std::make_shared<draw_demand>(0), pair_job{i, 1 + i / 4, true});
	for (unsigned lane = 0; lane < workers.size(); ++lane)
	{
		workers[lane] = std::thread([&, lane]
		{
			for (;;)
			{
				draw_flight flight;
				auto job = queue.take(lane, 1, nullptr, &flight);
				if (!job) break;
				shader_pairs::lease claim(draw_pairs, lane);
				++built.at(job->index);
				std::this_thread::yield();
				if (job->index % 3) claim.complete();
			}
		});
	}
	for (auto& thread : workers) thread.join();
	assert(!queue.running() && !queue.pending());
	for (const auto& once : built) assert(once == 1);
	assert(pair_conflicts <= built.size() && pair_duplicates <= pair_conflicts);
}

static void test_changing_scene()
{
	using namespace uwp_work;
	static_assert(assist_delay(4, 1280, true, false, true, true) == 32'000);
	static_assert(assist_delay(5, 1407, true, true, true, true) == 500'000);
	static_assert(assist_delay(5, 1408, true, false, true, false) == 500'000);
	static_assert(assist_delay(4, 1280, false, true, true, true) == 16'000);

	// An outgoing scene has 136 busy jobs. A new camera angle needs
	// fourteen different ones, including a persistent low-volume pass.
	for (const bool automatic : {false, true})
	{
		draw_queue<unsigned> queue;
		scene_frame = UINT32_MAX - 2;
		for (unsigned i = 0; i < 136; ++i)
			queue.submit(0, 1, std::make_shared<draw_demand>(200), i);
		scene_frame = UINT32_MAX;
		auto repeated = std::make_shared<draw_demand>();
		queue.submit(0, 2, repeated, 149);
		scene_frame = 0;
		repeated->observe(false);
		for (unsigned i = 136; i < 149; ++i)
			queue.submit(0, 3, std::make_shared<draw_demand>(), i);
		std::array<bool, 150> built{};
		unsigned visible = 0;
		for (unsigned turn = 1; turn <= built.size(); ++turn)
		{
			draw_flight flight;
			auto job = queue.take(automatic ? 0u : private_lane, 4, nullptr, automatic ? &flight : nullptr, true);
			assert(job && !built.at(*job));
			if (turn == 1) assert(*job == (automatic ? 149u : 0u));
			if (turn % (automatic ? 8 : 4) == 0)
				for (unsigned i = 0; i < *job; ++i) assert(built[i]);
			built[*job] = true;
			if (turn <= 16 && *job >= 136) ++visible;
		}
		assert(visible == (automatic ? 14u : 0u));
		assert(!queue.running() && !queue.pending());
		assert(queue.clear().scene_claims == (automatic ? 14u : 0u));
	}

	// An independent pair with nearly equal live demand should run
	// ahead of a variant another compiler is already translating.
	draw_queue<pair_job> queue;
	draw_pairs.reset();
	draw_pairs.claim(1, 21);
	shader_pairs::lease owner(draw_pairs, 1);
	for (unsigned i = 0; i < 16; ++i)
		queue.submit(0, 1, std::make_shared<draw_demand>(i == 0 ? 15 : i == 1 ? 12 : 1),
			pair_job{i, 21 + i, true});
	draw_flight flight;
	auto job = queue.take(0, 2, nullptr, &flight, true);
	shader_pairs::lease lease(draw_pairs, 0);
	assert(job && job->index == 1 && !pair_duplicates);
}

static void test_independent_pairs()
{
	using namespace uwp_work;
	draw_pairs.reset();
	draw_pairs.claim(7, 141);
	shader_pairs::lease busy(draw_pairs, 7);
	for (unsigned variant_hits : {31u, 63u, 127u})
	{
		draw_queue<pair_job> q;
		q.submit(0, 1, std::make_shared<draw_demand>(variant_hits), pair_job{0, 141, true});
		q.submit(1, 2, std::make_shared<draw_demand>(12), pair_job{1, 142, true});
		draw_flight flight;
		auto job = q.take(0, 3, nullptr, &flight, true);
		shader_pairs::lease claim(draw_pairs, 0);
		// Choose independent work even in a two-job queue, unless a
		// busy pair's demand is more than two hit bands ahead.
		assert(job && job->index == (variant_hits == 127 ? 0u : 1u));
	}
	assert(pair_conflicts == 3 && pair_duplicates == 1);
}

static void test_preload_variants()
{
	enum shape { point, line, loop, list, strip, fan };
	struct assembly
	{
		shape topology;
		unsigned primitiveRestartEnable;
		unsigned flags;
	};
	for (const auto type : {point, line, loop, list, strip, fan})
		for (const unsigned restart : {0u, 1u})
		{
			const assembly disk{type, restart, 11};
			auto warm = disk;
			const bool exact = uwp_shader::prepare_assembly(warm, strip, fan, list);
			assert(exact == !(type == strip && restart));
			assert(warm.topology == (type == fan ? list : type));
			assert(warm.primitiveRestartEnable == (type == fan ? 0u : restart));
			assert(warm.flags == disk.flags && disk.topology == type && disk.primitiveRestartEnable == restart);
			assert(uwp_shader::prepare_assembly(warm, strip, fan, list) == exact);
			assert(warm.flags == disk.flags);
		}
}

static void test_strip_stage_identity()
{
	using namespace uwp_shader;
	struct specialization
	{
		unsigned mapEntryCount{};
		const void* pMapEntries{};
		std::size_t dataSize{};
		const void* pData{};
	};
	struct stage
	{
		const specialization* pSpecializationInfo{};
	};
	stage_id vertex{}, fragment{};
	vertex.fill(0x3c);
	fragment.fill(0x3c);
	vertex.back() = 1;
	fragment.back() = 2;
	const specialization existing{1, &vertex, 1, vertex.data()};
	// A rejected pair must not overwrite either stage or caller storage.
	for (unsigned mask = 0; mask < 15; ++mask)
	{
		stage stages[2]{{mask & 1 ? nullptr : &existing}, {mask & 2 ? nullptr : &existing}};
		specialization data[2]{existing, existing};
		assert(!pair_strip_stages(stages, data, mask & 4 ? &vertex : nullptr, mask & 8 ? &fragment : nullptr));
		for (unsigned i = 0; i < 2; ++i)
		{
			assert(stages[i].pSpecializationInfo == (mask & (1u << i) ? nullptr : &existing));
			assert(data[i].mapEntryCount == 1 && data[i].pMapEntries == &vertex);
			assert(data[i].dataSize == 1 && data[i].pData == vertex.data());
		}
	}

	stage first[2]{}, second[2]{};
	specialization first_data[2]{}, second_data[2]{};
	assert(pair_strip_stages(first, first_data, &vertex, &fragment));
	auto other = fragment;
	other.back() = 3;
	assert(pair_strip_stages(second, second_data, &vertex, &other));
	// The first call's pointers must still refer to its own storage after
	// another pair has been prepared with an almost identical fragment.
	const auto verify = [](const stage& s, const specialization& info, const stage_id& opposite)
	{
		assert(s.pSpecializationInfo == &info);
		assert(!info.mapEntryCount && !info.pMapEntries);
		assert(info.dataSize == opposite.size() && info.pData == opposite.data());
	};
	verify(first[0], first_data[0], fragment);
	verify(first[1], first_data[1], vertex);
	verify(second[0], second_data[0], other);
	verify(second[1], second_data[1], vertex);
	assert(std::memcmp(first_data[0].pData, second_data[0].pData, first_data[0].dataSize) != 0);
	assert(std::memcmp(first_data[1].pData, second_data[1].pData, first_data[1].dataSize) == 0);
}

static void test_sustained_burst()
{
	using namespace uwp_work;
	// One stale request and a persistent single draw precede 77 heavily
	// repeated materials. Verify both deadlines and no discarded jobs.
	scene_frame = 100;
	draw_queue<unsigned> q;
	q.submit(0, 1, std::make_shared<draw_demand>(), 0);
	scene_frame = 104;
	std::array<demand, 79> visible;
	for (unsigned i = 1; i < visible.size(); ++i)
	{
		visible[i] = std::make_shared<draw_demand>();
		q.submit(0, i + 1, visible[i], i);
	}
	++scene_frame;
	for (unsigned i = 1; i < visible.size(); ++i) visible[i]->observe(i != 1);
	std::array<bool, 79> seen{};
	for (unsigned i = 1; i <= seen.size(); ++i)
	{
		draw_flight flight;
		auto job = q.take(0, 600'000, nullptr, &flight, true);
		assert(job && !seen.at(*job));
		if (i <= 3) assert(*job > 1);
		if (i == 4) assert(*job == 1);
		if (i == 8) assert(*job == 0);
		seen[*job] = true;
	}
	assert(!q.pending() && !q.running());
	draw_priority primary;
	primary.finished(1'000'000);
	primary.select(0, 16, 1, 500'000, 1'099'999, true);
	assert(!primary.normal);
	primary.select(0, 15, 1, 500'000, 1'100'000, true);
	assert(!primary.normal);
	primary.select(0, 16, 1, 499'999, 1'100'000, true);
	assert(!primary.normal);
	primary.select(0, 16, 1, 500'000, 1'100'000, true);
	assert(primary.normal);
	primary.select(0, 16, 1, 500'000, 1'500'000, true);
	assert(!primary.normal);

	constexpr auto start = 120'000'000ull;
	static_assert(!capture_allowed(start - 1, 0, 0, {}));
	static_assert(!capture_allowed(start, 1, 0, {}));
	static_assert(!capture_allowed(start, 0, 1, {}));
	static_assert(capture_allowed(start, 0, 0, {}));
	pipeline_sample jobs{};
	jobs.active = 1;
	assert(!capture_allowed(start, 0, 0, jobs));
	jobs.active = 0;
	jobs.queued = 1;
	assert(!capture_allowed(start, 0, 0, jobs));
	constexpr auto available = 1312ull << 20;
	static_assert(capture_fits(32u << 20, available, 1280));
	static_assert(!capture_fits((32u << 20) + 1, available, 0));
	static_assert(!capture_fits(32u << 20, available, 1281));
	static_assert(!capture_fits(1, 0, 0));
}

static void test_attachment_state()
{
	struct depth
	{
		unsigned depthTestEnable = 1, depthWriteEnable = 1, depthBoundsTestEnable = 1;
		unsigned depthCompareOp = 5, minDepthBounds = 1, maxDepthBounds = 2;
		unsigned stencilTestEnable = 1, front = 11, back = 12;
	};
	struct target
	{
		unsigned colorWriteMask{}, blendEnable{}, srcAlphaBlendFactor{}, dstAlphaBlendFactor{};
		unsigned srcColorBlendFactor{}, dstColorBlendFactor{}, colorBlendOp{}, alphaBlendOp{};
	};
	struct graphics
	{
		depth ds;
		struct { unsigned attachmentCount = 3; } cs;
		target att_state[4]{{15,1,3,4}, {0,1,1,7}, {8,1,5,6}, {0,1,5,9}};
	};
	// Every write mask. In particular preserve SRC_ALPHA and DST_ALPHA
	// when only RGB is written and preserve the inverse case for alpha.
	for (unsigned mask = 0; mask < 16; ++mask)
	for (unsigned op = 0; op < 6; ++op)
	for (unsigned enabled : {0, 1})
	{
		target a{mask, enabled, 2, 4, 6, 8, op, op};
		const auto initial = a;
		uwp_shader::normalize_blend(a);
		const bool rgb = (enabled && (mask & 7)) || op == 5;
		const bool alpha = (enabled && (mask & 8)) || op == 5;
		assert(a.srcColorBlendFactor == (rgb ? 6u : 0) && a.dstColorBlendFactor == (rgb ? 8u : 0));
		assert(a.colorBlendOp == (rgb ? op : 0) && a.alphaBlendOp == (alpha ? op : 0));
		assert(a.srcAlphaBlendFactor == (alpha ? 2u : 0) && a.dstAlphaBlendFactor == (alpha ? 4u : 0));
		assert(a.blendEnable == initial.blendEnable && a.colorWriteMask == initial.colorWriteMask);
		const auto once = a;
		uwp_shader::normalize_blend(a);
		assert(!std::memcmp(&once, &a, sizeof(a)));
	}
	for (unsigned format : {0u, 124u, 126u, 129u, 130u, 255u})
	{
		graphics state{};
		const auto key = (3ull << 31) | (4ull << 16) | (format << 8) | 44;
		for (unsigned iteration = 0; iteration < 2; ++iteration)
		{
			uwp_shader::match_attachments(state, key, 124, 126);
			const auto& d = state.ds;
			assert(d.depthTestEnable == !!format && d.depthWriteEnable == !!format && d.depthBoundsTestEnable == !!format);
			assert(d.depthCompareOp == (format ? 5u : 0u));
			const bool stencil = format && format != 124 && format != 126;
			assert(d.stencilTestEnable == stencil && d.front == (stencil ? 11u : 0u) && d.back == (stencil ? 12u : 0u));
			assert(state.cs.attachmentCount == 3);
			assert(state.att_state[0].blendEnable && state.att_state[0].srcAlphaBlendFactor == 3);
			assert(!state.att_state[1].blendEnable && !state.att_state[1].colorWriteMask && !state.att_state[1].dstAlphaBlendFactor);
			assert(state.att_state[2].colorWriteMask == 8 && state.att_state[2].dstAlphaBlendFactor == 6);
			assert(state.att_state[3].blendEnable && state.att_state[3].dstAlphaBlendFactor == 9);
		}
	}
}

static void test_shallow_priority()
{
	using namespace uwp_work;
	for (const auto lane : {0u, 1u, 3u})
	for (const auto depth : {1u, 2u, 3u, 15u, 16u})
	for (const auto age : {499999u, 500000u, 648000u})
	for (const bool visible : {false, true})
	for (const auto elapsed : {99999u, 100000u, 349999u, 350000u})
	for (const bool consecutive : {false, true})
	for (const bool lbp2 : {false, true})
	for (const bool mk9 : {false, true})
	{
		draw_priority p{};
		p.normal = consecutive;
		p.lbp2 = lbp2;
		p.finished(1'000'000);
		p.select(lane, depth, 1, age, 1'000'000 + elapsed, visible, false, mk9);
		const bool overdue = age >= 500000 && (depth >= 16 || (lbp2 && depth <= 2) || mk9);
		assert(p.normal == (lane == 0 && !consecutive && visible && elapsed >= (overdue ? 100000u : 350000u)));
	}

	// Under pressure the caller withholds promotion completely. Releasing
	// the pressure does not bypass either the lane or alternation checks.
	draw_queue<int> queue;
	draw_priority p{};
	p.lbp2 = true;
	p.finished(1'000'000);
	for (unsigned i = 0; i < 3; ++i)
	{
		auto material = std::make_shared<draw_demand>();
		queue.submit(0, 500'000, material, i);
		++scene_frame;
		material->observe(false);
		draw_flight primary;
		p.pressure = i == 0;
		assert(*queue.take(0, 1'148'000, &p, &primary, true) == static_cast<int>(i));
		assert(p.normal == (i == 1));
	}
	assert(queue.clear().promoted == 1);
}

static void test_pressure_release()
{
	using namespace uwp_work;
	for (bool mk9 : {false, true})
	for (bool low_claim : {false, true})
	for (unsigned elapsed : {99'999u, 100'000u, 349'999u, 350'000u})
	{
		draw_queue<unsigned> q;
		draw_priority primary;
		const auto enqueue = [&]
		{
			auto pass = std::make_shared<draw_demand>();
			q.submit(0, 100'000, pass, 1);
			++scene_frame;
			pass->observe(false);
		};
		const auto take = [&](unsigned now)
		{
			draw_flight flight;
			return q.take(0, now, &primary, &flight, true, mk9);
		};
		enqueue();
		assert(take(800'000) && primary.normal);
		primary.finished(1'000'000);
		primary.pressure = true;
		// A lost claim under pressure cannot reset alternation.
		assert(!take(1'010'000) && primary.normal);
		if (low_claim)
		{
			enqueue();
			assert(take(1'020'000) && !primary.normal);
		}
		assert(primary.eligible == 1'350'000);
		primary.pressure = false;
		enqueue();
		const bool promoted = low_claim && elapsed >= (mk9 ? 100'000u : 350'000u);
		assert(take(1'000'000 + elapsed) && primary.normal == promoted);
		assert(q.clear().promoted == 1u + promoted);
	}
}

static void test_story_drain()
{
	using namespace uwp_work;
	struct material
	{
		bool shared;
		bool uwp_inflight_shader() const { return shared; }
	};
	for (unsigned depth : {1u, 7u, 8u, 15u, 16u, 97u})
	for (unsigned age : {499'999u, 500'000u, 999'999u, 1'000'000u})
	for (unsigned gate = 0; gate < 6; ++gate)
	{
		draw_queue<material> q;
		scene_frame = 90;
		std::vector<demand> passes;
		for (unsigned i = 0; i < depth + 3; ++i)
		{
			passes.emplace_back(std::make_shared<draw_demand>());
			q.submit(0, 100, passes.back(), material{gate == 4});
		}
		++scene_frame;
		if (gate != 5) for (const auto& item : passes) item->observe(false);
		std::array<draw_flight, 5> jobs;
		for (unsigned lane = 0; lane < 3; ++lane)
		{
			draw_priority p{};
			p.lbp2 = p.advancing = p.shared_live = true;
			// Hold the first priority slot and two ordinary jobs.
			p.pressure = lane != 0;
			assert(q.take(lane, 101, &p, &jobs[lane], true));
			assert(p.normal == (lane == 0));
		}
		draw_priority p{};
		p.lbp2 = p.shared_live = true;
		p.advancing = gate != 1;
		p.pressure = gate == 2;
		p.optimizing = gate == 3;
		assert(q.take(0, 100 + age, &p, &jobs[3], true));
		const bool expected = gate == 0 && age >= (depth >= 16 ? 500'000u : 1'000'000u);
		assert(p.normal == expected);
		if (p.normal && depth > 1)
		{
			draw_priority next{};
			next.lbp2 = next.advancing = next.shared_live = true;
			assert(q.take(1, 100 + age, &next, &jobs[4], true) && !next.normal);
		}
	}
}

static void test_lbp2_story()
{
	using namespace uwp_work;
	// .30 spent two story windows below the 16-job deadline tier.
	// An overdue recurring material can use the shorter cooldown only
	// during active play, still alternating on each physical worker.
	for (unsigned lane : {0u, 1u, 5u})
	for (unsigned depth : {3u, 10u, 15u})
	for (unsigned elapsed : {99'999u, 100'000u, 349'999u})
	for (unsigned age : {499'999u, 500'000u})
	for (bool advancing : {false, true})
	for (bool pressure : {false, true})
	for (bool optimizing : {false, true})
	for (bool consecutive : {false, true})
	{
		draw_priority p;
		p.lbp2 = true;
		p.normal = consecutive;
		p.advancing = advancing;
		p.pressure = pressure;
		p.optimizing = optimizing;
		p.finished(1'000'000);
		p.select(lane, depth, 2, age, 1'000'000 + elapsed, true);
		const bool allowed = advancing && !optimizing && !pressure && !consecutive;
		assert(p.normal == (allowed && elapsed >= 100'000 && age >= 500'000));
	}
	for (unsigned lane : {1u, 2u, 5u, 6u, 7u})
	for (unsigned depth : {1u, 15u, 16u, 43u})
	for (unsigned age : {99'999u, 100'000u, 14'533'039u})
	for (bool enabled : {false, true})
	for (bool advancing : {false, true})
	for (bool pressure : {false, true})
	for (bool optimizing : {false, true})
	for (bool persistent : {false, true})
	for (bool opening : {false, true})
	{
		draw_priority p;
		p.lbp2 = enabled;
		p.advancing = advancing;
		p.pressure = pressure;
		p.optimizing = optimizing;
		p.select(lane, depth, 1, age, 20'000'000u, persistent, opening);
		const bool allowed = enabled && advancing && !optimizing && !pressure && lane < cold_lane;
		assert(p.normal == (allowed && (opening || (persistent && age >= 100'000))));
	}
	for (unsigned count : {12u, 43u})
	for (bool enabled : {false, true})
	{
		// One stale state, a low-frequency recurring background pass
		// and many high-frequency draws. No MK9 counters or second boost.
		draw_queue<unsigned> q;
		std::array<demand, 43> passes;
		scene_frame = 1;
		for (unsigned i = 0; i < count; ++i)
		{
			if (i == 1) scene_frame = 10;
			passes[i] = std::make_shared<draw_demand>();
			q.submit(0, 1, passes[i], i);
		}
		++scene_frame;
		for (unsigned i = 1; i < count; ++i) passes[i]->observe(i > 1);
		std::array<std::optional<draw_flight>, 3> workers;
		const auto take = [&](unsigned lane, bool boosted)
		{
			draw_priority p;
			p.lbp2 = enabled;
			p.advancing = true;
			auto job = q.take(lane, 1'000'001, &p, &workers[lane].emplace(), true);
			assert(job && p.normal == boosted);
			return *job;
		};
		assert(take(1, enabled) > 1);
		assert((take(2, false) == 1) == enabled);
		workers[1]->release_priority();
		assert(take(0, true) > 1);
		for (auto& f : workers) f.reset();
		const auto stats = q.clear();
		assert(stats.lbp2_recurring == (enabled ? 3u : 0u));
		assert(stats.lbp2_promoted == (enabled ? 2u : 0u));
		assert(stats.lbp2_helpers == unsigned(enabled));
		assert(!stats.fight_extra && !stats.persistent && !stats.fight_peak);
	}
}

static void test_lbp3_priority()
{
	using namespace uwp_work;
	for (unsigned lane = 1; lane < draw_lanes; ++lane)
	for (unsigned depth : {0u, 1u, 12u, 15u, 16u})
	for (unsigned age : {99'999u, 100'000u, 3'462'000u})
	for (bool live : {false, true})
	for (bool optimizing : {false, true})
	for (bool pressure : {false, true})
	for (bool persistent : {false, true})
	for (bool opening : {false, true})
	{
		draw_priority p{};
		p.advancing = live;
		p.optimizing = optimizing;
		p.pressure = pressure;
		p.select(lane, depth, 4, age, 4'000'000, persistent, opening, false, true);
		const bool allowed = live && !optimizing && !pressure && lane < cold_lane && depth && depth < 16;
		assert(p.normal == (allowed && (opening || (persistent && age >= 100'000))));
	}

	lbp3_claims.snapshot(true);
	mk9_claims.snapshot(true);
	// A helper got the first material after idle before the primary.
	// A second worker cannot start another boost while it compiles.
	draw_queue<unsigned> q;
	draw_priority first, helper;
	first.advancing = helper.advancing = true;
	scene_frame = 20;
	auto pass = std::make_shared<draw_demand>();
	q.submit(0, 100, std::make_shared<draw_demand>(), 0);
	q.submit(0, 101, pass, 1);
	{
		draw_flight opener;
		assert(*q.take(1, 102, &first, &opener, true, false, true) == 0 && first.normal);
		++scene_frame;
		pass->observe(false);
		draw_flight other;
		assert(*q.take(0, 100'101, &helper, &other, true, false, true) == 1 && !helper.normal);
	}
	q.submit(1, 101'000, pass, 2);
	{
		draw_flight next;
		assert(*q.take(1, 201'000, &helper, &next, true, false, true) == 2 && helper.normal);
	}
	assert(!q.running() && !q.pending() && q.clear().promoted == 2);
	const std::array<std::uint32_t, 2> expected{2u | (1u << 16), 100'000u};
	assert(lbp3_claims.snapshot(false) == expected && lbp3_claims.snapshot(true) == expected);
	assert((lbp3_claims.snapshot(false) == std::array<std::uint32_t, 2>{}));
	assert((mk9_claims.snapshot(false) == std::array<std::uint32_t, 2>{}));

	// Match the peak 12-deep LBP3 burst. A once-per-frame material
	// must get a turn without displacing the oldest stale FIFO claim.
	for (bool lbp3 : {true, false})
	for (bool pressure : {false, true})
	for (unsigned age : {249'999u, 250'000u, 3'462'000u})
	{
		std::array<demand, 12> jobs;
		scene_frame = 10;
		for (unsigned i = 0; i < jobs.size(); ++i)
		{
			if (i == 1) scene_frame = 20;
			jobs[i] = std::make_shared<draw_demand>();
			q.submit(0, 199 + i, jobs[i], i);
		}
		++scene_frame;
		for (unsigned i = 1; i < jobs.size(); ++i) jobs[i]->observe(i > 1);
		std::array<bool, 12> done{};
		draw_priority p{};
		p.pressure = pressure;
		p.advancing = true;
		for (unsigned turn = 1; turn <= jobs.size(); ++turn)
		{
			draw_flight flight;
			auto job = q.take(1, 200 + age, &p, &flight, true, false, lbp3);
			assert(job && !done.at(*job));
			done[*job] = true;
			if (turn == 1) assert(*job > 1);
			if (turn == 2) assert((*job == 1) == (lbp3 && !pressure && age >= 250'000));
			if (turn == 4) assert(*job == 0);
		}
		assert(!q.pending() && !q.running() && q.clear().claimed == jobs.size());
		assert(lbp3_claims.snapshot(true)[1] == (lbp3 ? age : 0));
	}
}

static void test_fight_priority()
{
	using namespace uwp_work;
	static_assert(!fight_advancing(false, 0, 10, 10));
	static_assert(!fight_advancing(true, 10, 10, 10));
	static_assert(!fight_advancing(true, 10, 11, 10));
	static_assert(fight_advancing(true, 10, 11, 110));
	static_assert(!fight_advancing(true, 10, 11, 111));
	for (unsigned lane = 1; lane < draw_lanes; ++lane)
	for (unsigned age : {99'999u, 100'000u})
	for (bool pressure : {false, true})
	{
		draw_priority p{};
		p.advancing = true;
		p.pressure = pressure;
		p.select(lane, 9, 0, age, 1'000'000, true, false, true);
		assert(p.normal == (lane < cold_lane && age >= 100'000 && !pressure));
	}
	for (unsigned lane = 0; lane < draw_lanes; ++lane)
	for (bool mk9 : {false, true})
	for (bool advancing : {false, true})
	for (bool persistent : {false, true})
	for (bool pressure : {false, true})
	for (bool consecutive : {false, true})
	for (unsigned age : {249'999u, 250'000u, 86'206'000u})
	{
		draw_priority p{};
		p.advancing = advancing;
		p.optimizing = true;
		p.pressure = pressure;
		p.normal = consecutive;
		p.select(lane, 1, 0, age, 100'000'000, persistent, false, mk9);
		assert(p.normal == (mk9 && advancing && persistent && !pressure &&
			!consecutive && lane < cold_lane && age >= 250'000));
	}

	// A normal opening claim shares the slot with overdue helper work.
	// Once released, the next helper can receive it even if lane 0 is busy.
	mk9_claims.snapshot(true);
	scene_frame = 100;
	draw_queue<unsigned> q;
	draw_priority primary, helper;
	helper.advancing = true;
	std::optional<draw_flight> first{std::in_place};
	q.submit(0, 1, std::make_shared<draw_demand>(), 0);
	assert(*q.take(0, 2, &primary, &*first, true, true) == 0 && primary.normal);
	const auto claim = [&](unsigned id, unsigned lane, bool stale, bool mk9)
	{
		auto demand = std::make_shared<draw_demand>();
		q.submit(0, 3, demand, id);
		++scene_frame;
		demand->observe(false);
		if (stale) scene_frame += 2;
		draw_flight flight;
		assert(*q.take(lane, 500'003 + id, &helper, &flight, true, mk9) == id);
		return helper.normal;
	};
	assert(!claim(1, 1, false, true));
	first.reset();
	assert(!claim(2, 2, false, false));
	assert(claim(3, 2, false, true));
	assert(!claim(4, 2, false, true)); // forced low-priority turn
	assert(!claim(5, 2, true, true));
	assert(!q.running() && !q.pending());
	const auto totals = q.clear();
	assert(totals.promoted == 2 && totals.openings == 1 && totals.persistent == 3);
	assert(totals.persistent_promoted == 1 && totals.persistent_wait_us == 500'004);
	const std::array<std::uint32_t, 2> expected{3u | (1u << 16), 500'004u};
	assert(mk9_claims.snapshot(false) == expected && mk9_claims.snapshot(true) == expected);
	assert((mk9_claims.snapshot(false) == std::array<std::uint32_t, 2>{}));
	persistent_claims saturated;
	for (unsigned i = 0; i < 70'000; ++i) saturated.record(UINT64_MAX, true);
	assert((saturated.snapshot(true) == std::array<std::uint32_t, 2>{UINT32_MAX, UINT32_MAX}));
}

static void test_scene_resume()
{
	using namespace uwp_work;
	for (bool pressure : {false, true})
	for (bool advancing : {false, true})
	for (bool opening : {false, true})
	for (unsigned elapsed : {999'999u, 1'000'000u})
	{
		draw_priority p;
		p.normal = true;
		p.pressure = pressure;
		p.advancing = advancing;
		p.finished(15'520'000);
		p.select(2, 1, 1, 30, 15'520'000 + elapsed, false, opening, true);
		assert(p.normal == (opening && advancing && !pressure && elapsed == 1'000'000u));
	}
	for (bool pressure : {false, true})
	for (bool optimizing : {false, true})
	for (unsigned count : {10u, 11u, 104u})
	for (unsigned age : {999'999u, 1'000'000u})
	{
		draw_queue<unsigned> q;
		scene_frame = 42;
		std::vector<demand> requests;
		for (unsigned i = 0; i < count; ++i)
		{
			requests.emplace_back(std::make_shared<draw_demand>());
			q.submit(0, 20, requests.back(), i);
		}
		++scene_frame;
		for (auto& req : requests) req->observe(false);
		{
			std::array<draw_flight, 5> busy;
			for (unsigned i = 0; i < busy.size(); ++i)
			{
				draw_priority p;
				p.lbp2 = p.advancing = true;
				p.pressure = pressure;
				p.optimizing = optimizing;
				assert(q.take(i, 20 + age, &p, &busy[i], true));
				const bool concurrent = i == 3 && age == 1'000'000 && count >= 11;
				assert(p.normal == (!pressure && !optimizing && (i == 0 || concurrent)));
			}
		}
		assert(!q.running() && q.clear().fight_extra == 0);
	}
}

static void test_isolated_fight_start()
{
	using namespace uwp_work;
	// Both .30 MK9 windows peaked at a single queued job. Reproduce
	// the immediate 54 us dispatch and the ~30 ms dispatch under
	// optimizer load, before a second frame can request the material.
	for (unsigned lane : {0u, 1u})
	for (bool mk9 : {false, true})
	for (bool live : {false, true})
	for (bool pressure : {false, true})
	for (bool stale : {false, true})
	for (bool occupied : {false, true})
	for (bool alternate : {false, true})
	for (bool cooled : {false, true})
	for (unsigned depth : {1u, 2u})
	for (unsigned gap : {499'999u, 500'000u})
	for (unsigned age : {54u, 30'000u, 33'332u, 33'333u})
	{
		scene_frame = 100;
		draw_queue<unsigned> q;
		std::optional<draw_flight> other{std::in_place};
		q.submit(0, 1, std::make_shared<draw_demand>(), 0);
		assert(q.take(0, 2, nullptr, &*other, true, mk9));
		if (!occupied) other.reset();
		for (unsigned i = 0; i < depth; ++i)
			q.submit(0, 1 + gap, std::make_shared<draw_demand>(), i + 1);
		if (stale) scene_frame += 2;
		draw_priority p;
		p.advancing = live;
		p.optimizing = true;
		p.pressure = pressure;
		p.normal = !alternate;
		const auto now = 1 + gap + age;
		p.eligible = now + !cooled;
		const bool allowed = mk9 && live && !pressure && !stale && !occupied && alternate && cooled &&
			depth == 1 && gap >= 500'000 && age < 33'333;
		{
			draw_flight claim;
			assert(q.take(lane, now, &p, &claim, true, mk9));
			assert(p.normal == allowed);
		}
		other.reset();
		const auto stats = q.clear();
		assert(stats.promoted == unsigned(allowed) && stats.fight_isolated == unsigned(allowed));
		assert(stats.openings == unsigned(allowed) && !stats.fight_extra && !stats.persistent);
	}
}

static void test_early_repeat()
{
	using namespace uwp_work;
	struct pass
	{
		unsigned id;
		bool busy;
		bool uwp_inflight_shader() const { return busy; }
		void uwp_claim_shader(unsigned) { busy = true; }
	};
	// A claim 16.24 ms after submission, without a quiet opening or
	// a second frame. Neither a solo draw nor a FIFO turn does a scan.
	for (unsigned title : {1u, 2u, 3u, 4u, 5u, 6u})
	for (unsigned turn : {2u, 4u})
	for (unsigned depth : {1u, 3u, 4u})
	for (unsigned age : {16'240u, 33'332u, 33'333u})
	for (unsigned block = 0; block <= 9; ++block)
	{
		const bool mk9 = uwp_impact::tracked(title);
		draw_queue<pass> q;
		scene_frame = 1;
		draw_flight active;
		for (unsigned i = 1; i < turn; ++i)
		{
			q.submit(0, 1, std::make_shared<draw_demand>(), pass{0, false});
			draw_priority p;
			p.advancing = true;
			p.lbp2 = title == 2;
			draw_flight local;
			const bool hold = block == 9 && i == 1;
			assert(q.take(0, 2, hold ? &p : nullptr, hold ? &active : &local, true, mk9));
			if (hold) assert(p.normal);
		}
		auto demand = std::make_shared<draw_demand>();
		q.submit(0, 100'000, demand, pass{1, block == 1});
		demand->observe(false);
		if (block != 2) demand->observe(false);
		if (block == 3) ++scene_frame;
		for (unsigned i = 1; i < depth; ++i)
			q.submit(0, 100'000, std::make_shared<draw_demand>(), pass{i+1, false});
		draw_priority p;
		p.lbp2 = title == 2;
		p.pressure = block == 4;
		p.optimizing = block == 5;
		p.advancing = block != 6;
		p.normal = block == 7;
		if (block == 8) p.finished(100'000);
		draw_flight flight;
		const auto got = q.take(1, 100'000 + age, &p, &flight, true, mk9, title == 3);
		const bool allowed = !block && (mk9 || title == 2) && depth <= 3 && age < 33'333;
		assert(got && p.normal == allowed && (!allowed || got->id == 1));
		assert(q.pending() == depth - 1 && q.clear().early_repeats == unsigned(allowed));
	}
}

static void test_isolated_story()
{
	using namespace uwp_work;
	for (bool optimizing : {false, true})
	for (bool advancing : {false, true})
	for (bool pressure : {false, true})
	for (bool previous : {false, true})
	for (unsigned elapsed : {999'999u, 1'000'000u})
	for (unsigned depth : {1u, 2u})
	{
		draw_queue<unsigned> q;
		draw_priority p;
		p.lbp2 = true;
		p.advancing = advancing;
		p.optimizing = optimizing;
		p.pressure = pressure;
		p.normal = previous;
		if (previous) p.finished(10);
		for (unsigned i = 0; i < depth; ++i) q.submit(0, elapsed, std::make_shared<draw_demand>(), i);
		draw_flight flight;
		assert(q.take(1, elapsed + 10, &p, &flight, true));
		const bool rested = !optimizing && elapsed >= 1'000'000;
		const bool allowed = advancing && !pressure && (!previous || rested) && (!optimizing || depth == 1);
		assert(p.normal == allowed);
		const auto stats = q.clear();
		assert(stats.story_isolated == unsigned(allowed && optimizing) && !stats.fight_isolated);
	}
}

static void test_fight_followup()
{
	using namespace uwp_work;
	struct pass
	{
		bool shared;
		bool uwp_inflight_shader() const { return shared; }
		void uwp_claim_shader(unsigned) { shared = true; }
	};
	// The second request arrives either directly behind a slow opener
	// or after half a second with the first still inside the driver.
	for (bool mk9 : {false, true})
	for (bool advancing : {false, true})
	for (bool pressure : {false, true})
	for (bool optimizing : {false, true})
	for (bool busy : {false, true})
	for (bool stale : {false, true})
	for (unsigned gap : {0u, 499'999u, 500'000u})
	for (unsigned delay : {8'000u, 33'332u, 33'333u})
	{
		draw_queue<pass> q;
		scene_frame = 81;
		draw_flight opener, second;
		draw_priority first, next;
		first.advancing = true;
		q.submit(0, 100, std::make_shared<draw_demand>(), pass{false});
		assert(q.take(0, 100, &first, &opener, true, mk9) && first.normal);
		q.submit(1, 100 + gap, std::make_shared<draw_demand>(), pass{busy});
		if (stale) scene_frame += 2;
		next.advancing = advancing;
		next.optimizing = optimizing;
		next.pressure = pressure;
		assert(q.take(1, 100 + gap + delay, &next, &second, true, mk9));
		const bool allowed = mk9 && advancing && !pressure && !optimizing && !busy && !stale &&
			(gap == 0 || gap >= 500'000) && delay < 33'333;
		assert(next.normal == allowed);
		if (allowed)
		{
			// An early completion does not admit a third fresh claim.
			second.release_priority();
			draw_flight third;
			draw_priority last;
			last.advancing = true;
			q.submit(2, 100 + gap + delay, std::make_shared<draw_demand>(), pass{false});
			assert(q.take(2, 100 + gap + delay, &last, &third, true, true) && !last.normal);
		}
		const auto stats = q.clear();
		assert(stats.fight_followups == unsigned(allowed) && stats.fight_extra == unsigned(allowed));
	}
}

static void test_fight_loading()
{
	using namespace uwp_work;
	static_assert(!fight_loading(false, 10, 11, 111));
	static_assert(!fight_loading(true, 10, 10, 111));
	static_assert(!fight_loading(true, 10, 11, 10));
	static_assert(!fight_loading(true, 10, 11, 110));
	static_assert(fight_loading(true, 10, 11, 111));
	static_assert(fight_loading(true, 10, 11, 5'010));
	static_assert(!fight_loading(true, 10, 11, 5'011));
	struct pass
	{
		bool shared;
		bool uwp_inflight_shader() const { return shared; }
	};
	// Reproduce a stalled frame, an overdue queue, and three workers
	// returning while the other three are still compiling.
	for (bool mk9 : {false, true})
	for (bool loading : {false, true})
	for (bool pressure : {false, true})
	for (bool optimizing : {false, true})
	for (bool shared : {false, true})
	for (bool recurring : {false, true})
	for (unsigned age : {499'999u, 500'000u, 4'535'000u})
	for (unsigned depth : {3u, 4u, 17u})
	{
		draw_queue<pass> q;
		scene_frame = 81;
		std::array<draw_flight, 6> workers;
		for (unsigned i = 0; i < 3; ++i)
		{
			q.submit(i, 100, std::make_shared<draw_demand>(), pass{false});
			assert(q.take(i, 100, nullptr, &workers[i], true, mk9));
		}
		std::vector<demand> materials;
		for (unsigned i = 0; i < depth; ++i)
		{
			materials.emplace_back(std::make_shared<draw_demand>());
			q.submit(0, 200, materials.back(), pass{shared});
		}
		++scene_frame;
		if (recurring) for (auto& material : materials) material->observe(false);
		const bool allowed = mk9 && loading && !pressure && !optimizing && !shared && recurring && age >= 500'000;
		unsigned boosted = 0;
		for (unsigned lane = 3; lane < 6; ++lane)
		{
			draw_priority p;
			p.loading = loading;
			p.pressure = pressure;
			p.optimizing = optimizing;
			const bool qualifies = allowed && boosted < 2 && q.pending() >= 4;
			assert(q.take(lane, 200 + age, &p, &workers[lane], true, mk9));
			assert(p.normal == qualifies);
			boosted += p.normal;
		}
		const auto stats = q.clear();
		assert(stats.fight_drains == boosted && stats.fight_extra == unsigned(boosted == 2));
	}
}

static void test_fight_backlog()
{
	using namespace uwp_work;
	// Match the nine queued jobs in the crash window and cross both
	// thresholds used by the two borrowed workers in other titles.
	for (unsigned title : {0u, 2u, 3u, 4u, 5u, 6u})
	for (unsigned depth : {1u, 9u, 16u, 32u, 71u})
	{
		const bool mk9 = uwp_impact::tracked(title);
		assert(gameplay_workers(mk9) == (title >= 5 ? 6u : 8u));
		draw_queue<unsigned> q;
		std::array<std::optional<draw_flight>, cold_lane> busy;
		scene_frame = 9;
		for (unsigned i = 0; i < busy.size(); ++i)
		{
			q.submit(0, 100, std::make_shared<draw_demand>(), 10+i);
			assert(*q.take(i, 101, nullptr, &busy[i].emplace(), true, mk9) == 10+i);
		}
		std::array<demand, 71> passes;
		for (unsigned i = 0; i < depth; ++i)
		{
			passes[i] = std::make_shared<draw_demand>();
			q.submit(0, 200, passes[i], i);
		}
		++scene_frame;
		for (unsigned i = 0; i < depth; ++i) passes[i]->observe(false);
		std::array<unsigned, 71> seen{};
		for (unsigned lane : {7u, cold_lane})
		{
			draw_priority p;
			p.advancing = true;
			draw_flight extra;
			auto job = q.take(lane, 1'000'200, &p, &extra, true, mk9);
			assert(bool(job) == (!mk9 && depth >= minimum_queue(lane)));
			if (job) ++seen.at(*job);
			assert(q.running() == (job ? 7u : 6u));
		}
		if (mk9) assert(q.pending() == depth);
		busy[0].reset();
		while (q.pending())
		{
			draw_flight flight;
			auto rest = q.take(0, 1'000'200, nullptr, &flight, true, mk9);
			assert(rest && !seen.at(*rest)++);
		}
		for (unsigned i = 0; i < depth; ++i) assert(seen[i] == 1);
		for (auto& job : busy) job.reset();
		assert(!q.running() && q.clear().fight_peak == (mk9 ? 6u : 0u));
	}
}

static void test_live_materials()
{
	using namespace uwp_work;
	struct pass
	{
		bool busy;
		bool uwp_inflight_shader() const { return busy; }
	};
	for (unsigned title = 0; title <= 6; ++title)
	for (unsigned gate = 0; gate < 10; ++gate)
	{
		const bool fight = title == 5 || title == 6;
		draw_queue<pass> q;
		draw_flight first, other, last;
		scene_frame = 80;
		q.submit(0, 10, std::make_shared<draw_demand>(), pass{false});
		// An unpromoted primary is still working when the live draw arrives.
		draw_priority low;
		low.pressure = true;
		assert(q.take(0, 11, &low, &first, true, fight, title == 3) && !low.normal);
		auto demand = std::make_shared<draw_demand>();
		q.submit(1, 100, demand, pass{gate == 1});
		draw_priority helper;
		helper.shared_live = gate != 2;
		helper.advancing = gate != 3;
		helper.optimizing = gate == 4;
		helper.pressure = gate == 5;
		helper.lbp2 = title == 2;
		if (gate == 6) ++scene_frame;
		if (gate == 7)
			for (unsigned i = 0; i < 4; ++i) q.submit(1, 100, std::make_shared<draw_demand>(), pass{});
		if (gate == 8) helper.eligible = 1'000;
		assert(q.take(1, gate == 9 ? 33'433 : 101, &helper, &other, true, fight, title == 3));
		assert(helper.normal == (gate == 0));
		if (gate) continue;
		// Outside MK9, a second simultaneous visible worker must
		// not acquire an additional priority slot.
		auto extra = std::make_shared<draw_demand>();
		q.submit(1, 200, extra, pass{});
		++scene_frame;
		extra->observe(false);
		draw_priority repeat;
		repeat.shared_live = repeat.advancing = true;
		repeat.lbp2 = title == 2;
		assert(q.take(1, 300'200, &repeat, &last, true, fight, title == 3));
		assert(repeat.normal == fight);
	}
	for (unsigned age : {99'999u, 300'000u, 499'999u})
	for (bool independent : {false, true})
	for (bool visible : {false, true})
	for (bool pressed : {false, true})
	{
		draw_queue<pass> q;
		draw_flight opener, second, third;
		scene_frame = 100;
		draw_priority p;
		p.advancing = p.shared_live = true;
		q.submit(0, 1, std::make_shared<draw_demand>(), pass{});
		assert(q.take(0, 2, &p, &opener, true, true) && p.normal);
		const auto more = [&](draw_flight& flight)
		{
			auto item = std::make_shared<draw_demand>();
			q.submit(1, 10, item, pass{!independent});
			if (visible) { ++scene_frame; item->observe(false); }
			draw_priority helper;
			helper.advancing = helper.shared_live = true;
			helper.pressure = pressed;
			assert(q.take(1, 10 + age, &helper, &flight, true, true));
			return helper.normal;
		};
		assert(more(second) == (independent && visible && !pressed));
		assert(!more(third));
	}
}

static void test_live_backlog()
{
	using namespace uwp_work;
	struct pass
	{
		bool busy{};
		bool uwp_inflight_shader() const { return busy; }
	};
	// Hold the first promotion in the driver, then claim the last
	// recurring draw. At most two simultaneous MK9 slots.
	for (unsigned gate = 0; gate < 9; ++gate)
	for (bool previous : {false, true})
	{
		draw_queue<pass> q;
		draw_flight opener, second, extra;
		scene_frame = 100;
		draw_priority p;
		p.advancing = p.shared_live = true;
		q.submit(0, 1, std::make_shared<draw_demand>(), pass{});
		assert(q.take(0, 2, &p, &opener, true, true) && p.normal);
		const auto claim = [&](draw_flight& slot)
		{
			auto d = std::make_shared<draw_demand>();
			q.submit(1, 10, d, pass{gate == 1});
			if (gate != 2) { ++scene_frame; d->observe(false); }
			draw_priority next;
			next.shared_live = gate != 3;
			next.pressure = gate == 4;
			next.optimizing = gate == 5;
			next.advancing = gate != 6;
			next.normal = previous;
			if (previous) next.finished(999'999);
			assert(q.take(1, gate == 7 ? 1'000'009 : 1'000'010, &next, &slot, true, gate != 8));
			return next.normal;
		};
		assert(claim(second) == (gate == 0));
		assert(!claim(extra));
	}
	// Other titles can share a vacant primary in a larger burst.
	// A stale, dependent or once-only request cannot borrow it.
	for (unsigned gate = 0; gate < 7; ++gate)
	{
		draw_queue<pass> q;
		draw_flight low, promoted;
		scene_frame = 100;
		q.submit(0, 1, std::make_shared<draw_demand>(), pass{});
		assert(q.take(0, 2, nullptr, &low, true));
		auto repeated = std::make_shared<draw_demand>();
		q.submit(1, 100, repeated, pass{gate == 1});
		for (unsigned i = 0; i < 10; ++i)
			q.submit(1, 100, std::make_shared<draw_demand>(), pass{});
		if (gate != 2) { repeated->observe(false); repeated->observe(false); }
		if (gate == 3) ++scene_frame;
		draw_priority next;
		next.pressure = gate == 4;
		next.advancing = gate != 5;
		next.optimizing = gate == 6;
		next.shared_live = true;
		assert(q.take(1, 105, &next, &promoted, true));
		assert(next.normal == (gate == 0));
	}
}

static void test_fight_boost_limits()
{
	using namespace uwp_work;
	struct stage
	{
		bool busy;
		bool uwp_inflight_shader() const { return busy; }
		void uwp_claim_shader(unsigned) { busy = true; }
	};
	for (bool advancing : {false, true})
	for (bool optimizing : {false, true})
	for (bool pressure : {false, true})
	for (bool busy : {false, true})
	for (bool persistent : {false, true})
	for (unsigned age : {499'999u, 500'000u})
	{
		draw_queue<stage> q;
		// A helper can claim the opening boost once. Keep it occupied
		// throughout the second claim and simulate a busy shader pair.
		scene_frame = 8;
		q.submit(0, 100, std::make_shared<draw_demand>(), stage{false});
		draw_flight opener, other;
		draw_priority first, next;
		first.advancing = true;
		assert(q.take(1, 101, &first, &opener, true, true) && first.normal);
		std::array<demand, 3> jobs;
		for (auto& pass : jobs)
		{
			pass = std::make_shared<draw_demand>();
			q.submit(0, 102, pass, stage{busy});
		}
		++scene_frame;
		if (persistent) for (auto& pass : jobs) pass->observe(false);
		next.advancing = advancing;
		next.optimizing = optimizing;
		next.pressure = pressure;
		assert(q.take(2, 102 + age, &next, &other, true, true));
		const bool second = advancing && !optimizing && !pressure && !busy && persistent && age >= 500'000;
		assert(next.normal == second);
		const auto stats = q.clear();
		assert(stats.openings == 1 && stats.fight_extra == unsigned(second));
	}
}

static void test_fight_callback()
{
	using namespace uwp_work;
	// Two normal-priority compilers, one finishing Vulkan and entering
	// a slow cache write. The write still counts as a busy worker.
	for (unsigned finished : {0u, 1u})
	{
		draw_queue<unsigned> q;
		std::array<std::optional<draw_flight>, 4> workers;
		std::array<demand, 6> jobs;
		scene_frame = 20;
		for (unsigned i = 0; i < jobs.size(); ++i)
		{
			jobs[i] = std::make_shared<draw_demand>();
			q.submit(0, 100, jobs[i], i);
		}
		++scene_frame;
		for (auto& pass : jobs) pass->observe(false);
		const auto claim = [&](unsigned lane)
		{
			draw_priority p;
			p.advancing = true;
			assert(q.take(lane, 1'000'100, &p, &workers[lane].emplace(), true, true));
			return p.normal;
		};
		assert(claim(0) && claim(1));
		workers[finished]->release_priority();
		assert(q.running() == 2 && claim(2) && q.running() == 3);
		// Finishing the callback cannot release the successor's slot.
		workers[finished].reset();
		assert(q.running() == 2 && !claim(3));
		for (auto& f : workers) f.reset();
		assert(!q.running());
		const auto stats = q.clear();
		assert(stats.promoted == 3 && stats.fight_extra == 1 + finished);
	}
}

static void test_scene_drain()
{
	using namespace uwp_work;
	struct stage
	{
		unsigned id;
		bool busy;
		bool uwp_inflight_shader() const { return busy; }
	};
	for (unsigned game : {2u, 3u, 4u, 5u, 6u})
	for (bool optimizing : {false, true})
	for (unsigned depth : {2u, 15u, 16u})
	for (unsigned active : {2u, 3u})
	for (bool advancing : {false, true})
	for (bool pressure : {false, true})
	for (bool visible_head : {false, true})
	for (bool persistent : {false, true})
	for (bool busy : {false, true})
	for (unsigned age : {249'999u, 250'000u, 10'064'435u})
	{
		draw_queue<stage> q;
		const bool mk9 = uwp_impact::tracked(game);
		std::array<std::optional<draw_flight>, 3> workers;
		scene_frame = 10;
		for (unsigned i = 0; i < 3; ++i)
		{
			q.submit(0, 1, std::make_shared<draw_demand>(), stage{i, false});
			assert(q.take(i, 2, nullptr, &workers[i].emplace(), true, mk9));
			if (i >= active) workers[i].reset();
		}
		if (visible_head) scene_frame = 20;
		q.submit(0, 3, std::make_shared<draw_demand>(), stage{0, false});
		scene_frame = 20;
		std::array<demand, 16> jobs;
		for (unsigned i = 1; i < depth; ++i)
		{
			jobs[i] = std::make_shared<draw_demand>();
			q.submit(0, 100, jobs[i], stage{i, busy});
		}
		++scene_frame;
		if (persistent)
			for (unsigned i = 1; i < depth; ++i) jobs[i]->observe(i == depth - 1);
		const bool redirect = (mk9 || (game == 2 && !optimizing)) && active == 3 && depth < 16 && advancing && !pressure &&
			!visible_head && persistent && !busy && age >= 250'000;
		draw_priority p;
		p.advancing = advancing;
		p.pressure = pressure;
		p.lbp2 = game == 2;
		p.optimizing = optimizing;
		std::array<bool, 16> seen{};
		for (unsigned turn = 4; turn < 4 + depth; ++turn)
		{
			draw_flight f;
			auto job = q.take(3, 100 + age, &p, &f, true, mk9);
			assert(job && !seen.at(job->id));
			seen[job->id] = true;
			if (turn == 4 && depth < 16) assert(job->id == (redirect ? depth - 1 : 0));
			if (turn == 8 && redirect) assert(!job->id);
		}
		for (auto& f : workers) f.reset();
		assert(!q.running() && !q.pending());
		const auto stats = q.clear();
		assert(stats.fight_redirects == unsigned(redirect && mk9));
		assert(stats.lbp2_redirects == unsigned(redirect && game == 2));
	}
}

static void test_fight_renewal()
{
	using namespace uwp_work;
	struct stage
	{
		bool busy;
		bool uwp_inflight_shader() const { return busy; }
	};
	// A worker finishes the 5.23 s driver portion of a publication
	// while other workers remain busy. The next visible effect may
	// receive a second turn. Another renewal must never follow it.
	for (unsigned active : {2u, 3u, 5u})
	for (bool pressure : {false, true})
	for (bool optimizing : {false, true})
	for (bool advancing : {false, true})
	for (bool shared : {false, true})
	for (bool persistent : {false, true})
	for (unsigned wait : {499'999u, 500'000u, 12'429'571u})
	{
		draw_queue<stage> q;
		std::array<std::optional<draw_flight>, 5> workers;
		scene_frame = 19;
		for (unsigned i = 0; i < active; ++i)
		{
			q.submit(0, 3, std::make_shared<draw_demand>(), stage{false});
			assert(q.take(i, 4, nullptr, &workers[i].emplace(), true, true));
		}
		draw_priority p;
		p.advancing = true;
		{
			draw_flight first;
			auto demand = std::make_shared<draw_demand>();
			q.submit(0, 5, demand, stage{false});
			++scene_frame;
			demand->observe(false);
			assert(q.take(active, 600'005, &p, &first, true, true) && p.normal);
		}
		const auto now = 600'005u + 5'234'488u + wait;
		p.finished(now);
		p.pressure = pressure;
		p.optimizing = optimizing;
		p.advancing = advancing;
		auto target = std::make_shared<draw_demand>();
		q.submit(0, now - wait, target, stage{shared});
		++scene_frame;
		if (persistent) target->observe(false);
		const bool renew = active >= 3 && !pressure && !optimizing && advancing &&
			!shared && persistent && wait >= 500'000u;
		{
			draw_flight next;
			assert(q.take(active, now, &p, &next, true, true));
			assert(p.normal == renew && p.renewed == renew);
		}
		if (renew)
		{
			p.finished(now + 1'000'000);
			q.submit(0, now, target, stage{false});
			++scene_frame;
			target->observe(false);
			draw_flight third;
			assert(q.take(active, now + 1'000'001, &p, &third, true, true));
			assert(!p.normal && !p.renewed);
		}
		assert(q.clear().promoted == 1 + unsigned(renew));
	}
}

static void test_fight_concurrency(bool optimizing)
{
	using namespace uwp_work;
	// Hold each wave open until every worker has a job. A second
	// concurrent boost is allowed only without optimizer pressure.
	const unsigned limit = optimizing ? 1u : 2u;
	constexpr unsigned waves = 64, lanes = cold_lane;
	constexpr unsigned count = waves * lanes;
	draw_queue<unsigned> q;
	scene_frame = 230;
	std::array<demand, count> materials;
	for (unsigned i = 0; i < count; ++i)
	{
		materials[i] = std::make_shared<draw_demand>();
		q.submit(i % lanes, 100, materials[i], i);
	}
	++scene_frame;
	for (const auto& job : materials) job->observe(false);
	mk9_claims.snapshot(true);
	std::array<std::atomic<unsigned>, count> seen{};
	std::array<std::atomic<unsigned>, waves> boosts{};
	std::array<std::thread, lanes> workers;
	std::barrier sync(lanes);
	for (unsigned lane = 0; lane < lanes; ++lane)
	{
		workers[lane] = std::thread([&, lane]
		{
			draw_priority p;
			p.advancing = true;
			p.optimizing = optimizing;
			for (unsigned wave = 0; wave < waves; ++wave)
			{
				sync.arrive_and_wait();
				draw_flight flight;
				const auto now = 1'000'000u * (wave + 1);
				auto job = q.take(lane, now, &p, &flight, true, true);
				assert(job && !seen.at(*job).fetch_add(1));
				if (p.normal)
				{
					assert(boosts[wave].fetch_add(1) < limit);
					p.finished(now);
				}
				sync.arrive_and_wait();
				assert(boosts[wave] == limit);
			}
		});
	}
	for (auto& worker : workers) worker.join();
	for (const auto& found : seen) assert(found == 1);
	assert(!q.pending() && !q.running());
	const auto stats = q.clear();
	assert(stats.claimed == count && stats.persistent == count && stats.promoted == waves * limit);
	assert(stats.fight_peak == lanes && stats.fight_extra == waves * (limit - 1));
	assert(stats.persistent_promoted == waves * limit && stats.persistent_wait_us == waves * 1'000'000u - 100);
	const auto window = mk9_claims.snapshot(true);
	assert(window[0] == (count | (waves * limit << 16)) && window[1] == stats.persistent_wait_us);
}

static void test_claim_timing()
{
	using namespace uwp_work;
	struct timed_job
	{
		std::uint64_t& now;
		explicit timed_job(std::uint64_t& time) : now(time) { now += 23; }
		void uwp_claim_shader(unsigned) const { now += 37; }
	};
	std::uint64_t now = 100;
	const auto clock = [&] { return now; };
	draw_queue<timed_job> q;
	auto pass = std::make_shared<draw_demand>();
	pass->requested = now;
	q.submit(0, clock, pass, now);
	now += 7;
	draw_flight flight;
	assert(q.take(0, clock, nullptr, &flight, true, true));
	// Job construction precedes submission. Selection is part of queue time.
	assert(pass->claimed == 167 && pass->queue_us == 44);
	publication_peak peak;
	peak.observe(pass->requested, pass->claimed, pass->queue_us, 50, 240);
	assert((peak.read(true) == std::array<std::uint32_t, 4>{140, 23, 44, 50}));
}

static void test_fight_bursts()
{
	using namespace uwp_work;
	burst_snapshot(true);
	// A 71-job arena change. The stale job must still get its FIFO
	// turn. Passes 1..3 appear once per frame, the rest eight times.
	for (unsigned game : {0u, 1u, 2u, 3u, 4u, 5u, 6u})
	for (unsigned age : {499'999u, 500'000u, 999'999u, 1'000'000u, 66'492'000u})
	{
		draw_queue<unsigned> q;
		std::array<demand, 71> jobs;
		scene_frame = 10;
		for (unsigned i = 0; i < jobs.size(); ++i)
		{
			if (i == 1) scene_frame = 20;
			jobs[i] = std::make_shared<draw_demand>();
			q.submit(0, 100, jobs[i], i);
		}
		++scene_frame;
		for (unsigned i = 1; i < jobs.size(); ++i)
			for (unsigned hit = 0; hit < (i <= 3 ? 1u : 8u); ++hit) jobs[i]->observe(false);

		const bool mk9 = uwp_impact::tracked(game);
		const bool deadlines = mk9 && age >= 1'000'000;
		std::array<bool, 71> seen{};
		unsigned heavy = 4, light = 1;
		for (unsigned turn = 1; turn <= jobs.size(); ++turn)
		{
			draw_flight flight;
			auto job = q.take(turn % 4, 100 + age, nullptr, &flight, true, mk9, game == 3);
			assert(job && !seen.at(*job));
			seen[*job] = true;
			if (turn < 8)
			{
				const bool deadline = (turn == 4 && age >= 500'000) ||
					(deadlines && (turn == 2 || turn == 6));
				assert(*job == (deadline ? light++ : heavy++));
			}
			if (turn == 8)
			{
				assert(*job == 0);
				// Seven persistent, one stale, two extra deadline turns.
				const unsigned expected = !mk9 ? 0u : deadlines ? 0xb9020708u : 0xb9000008u;
				assert(burst_snapshot(false) == expected && burst_snapshot(true) == expected);
				assert(!burst_snapshot(false));
			}
		}
		// Only claims with at least 16 jobs still queued count.
		assert((burst_snapshot(true) & 255u) == (mk9 ? 48u : 0u));
		assert(!q.running() && !q.pending() && q.clear().claimed == jobs.size());
	}
	// Saturate each byte independently without corrupting its neighbor.
	for (unsigned i = 0; i < 300; ++i) note_burst(false, false);
	assert(burst_snapshot(false) == 0xb90000ffu);
	for (unsigned i = 0; i < 300; ++i) note_burst(true, false);
	assert(burst_snapshot(false) == 0xb900ffffu);
	for (unsigned i = 0; i < 300; ++i) note_burst(true, true);
	assert(burst_snapshot(true) == 0xb9ffffffu && !burst_snapshot(false));
}

static void test_fight_queue()
{
	using namespace uwp_work;
	// A stale job, a once-per-frame pass and ten heavily repeated passes.
	// Both helpers and primary workers should honor the same deadlines.
	for (auto game : {0u, 2u, 4u, 5u, 6u})
	for (auto age : {249'999u, 250'000u, 499'999u, 500'000u, 12'000'000u})
	{
		draw_queue<unsigned> q;
		std::array<demand, 12> jobs;
		scene_frame = 10;
		for (unsigned i = 0; i < jobs.size(); ++i)
		{
			if (i == 1) scene_frame = 20;
			jobs[i] = std::make_shared<draw_demand>();
			jobs[i]->requested = 100;
			q.submit(0, 199 + i, jobs[i], i);
		}
		++scene_frame;
		for (unsigned i = 1; i < jobs.size(); ++i) jobs[i]->observe(i > 1);
		std::array<bool, 12> done{};
		for (unsigned turn = 1; turn <= jobs.size(); ++turn)
		{
			draw_flight flight;
			const auto job = q.take(turn == 2 ? 2 : 0, 200 + age, nullptr, &flight, true, uwp_impact::tracked(game));
			assert(job && !done.at(*job));
			done[*job] = true;
			assert(jobs[*job]->claimed == 200 + age && jobs[*job]->queue_us == age + 1 - *job);
			if (turn == 1) assert(*job > 1);
			if (turn == 2) assert((*job == 1) == (game >= 5 && age >= 250'000));
			if (turn == 4) assert(*job == 0);
		}
		assert(!q.pending() && !q.running() && q.clear().claimed == jobs.size());
	}
	// A manual mailbox claim has no automatic queue timing. A backwards
	// clock reading cannot report negative time.
	draw_queue<unsigned> q;
	auto manual = std::make_shared<draw_demand>();
	q.push(manual, 1);
	assert(*q.take() == 1 && !manual->claimed && !manual->queue_us);
	auto fresh = std::make_shared<draw_demand>();
	q.submit(0, 101, fresh, 2);
	draw_flight flight;
	assert(*q.take(0, 100, nullptr, &flight, true, true) == 2);
	assert(fresh->claimed == 100 && !fresh->queue_us);
}

static void test_fight_handoff()
{
	using namespace uwp_work;
	draw_queue<unsigned> queue;
	for (unsigned step = 0; step < 3; ++step)
	{
		auto job = std::make_shared<draw_demand>();
		job->speculative = true;
		assert(!queue.submit(1, 0, job, 42u));
		if (!step)
		{
			assert(!job->adopt_or_cancel() && !queue.take_prediction());
			continue;
		}
		auto running = queue.take_prediction();
		assert(running && *running == 42 && !queue.has_prediction());
		if (step == 1) assert(job->adopt_or_cancel());
		assert(job->finish_prediction() == (step == 1));
		assert(!job->adopt_or_cancel() && !job->finish_prediction());
	}
	// Race the worker claim versus the renderer lookup. Both cannot
	// take ownership. A running job always has a publication callback.
	std::array<draw_demand, 512> requests;
	std::array<bool, 512> claimed{};
	std::barrier start(2);
	std::thread worker([&]
	{
		for (unsigned i = 0; i < requests.size(); ++i)
		{
			start.arrive_and_wait();
			claimed[i] = requests[i].begin_prediction();
		}
	});
	for (auto& job : requests)
	{
		start.arrive_and_wait();
		job.adopt_or_cancel();
	}
	worker.join();
	for (unsigned i = 0; i < requests.size(); ++i)
		assert(requests[i].finish_prediction() == claimed[i]);
	mk36_snapshot(true);
	mk36.scene(1536, 1408, 64, 128, 9, 2, 800, 70000);
	mk36.publish(249'999, 25'000);
	mk36.publish(250'000, 1'000'000);
	mk36.publish(1'000'000, 2'000'000);
	const std::array<std::uint32_t, 8> expected{1536u | 1408u << 16, 64u | 128u << 16,
		9u | 2u << 16, 800u | 65535u << 16, 3u | 2u << 16, 3025, 2u | 1u << 16, 1499};
	assert(mk36_snapshot(false) == expected && mk36_snapshot(true) == expected);
	for (auto value : mk36_snapshot(false)) assert(!value);
}

int main()
{
	test_fight_handoff();
	test_story_drain();
	test_lbp2_story();
	test_lbp3_priority();
	test_fight_priority();
	test_isolated_fight_start();
	test_isolated_story();
	test_early_repeat();
	test_scene_resume();
	test_fight_followup();
	test_fight_loading();
	test_fight_backlog();
	test_fight_boost_limits();
	test_live_materials();
	test_live_backlog();
	test_fight_callback();
	test_scene_drain();
	test_fight_renewal();
	test_fight_concurrency(true);
	test_fight_concurrency(false);
	test_claim_timing();
	test_pressure_release();
	test_fight_queue();
	test_fight_bursts();
	test_shallow_priority();
	test_attachment_state();
	test_preload_variants();
	test_strip_stage_identity();
	test_sustained_burst();
	test_live_ages();
	test_optimizer_titles();
	test_live_pressure();
	test_visible_queue();
	test_short_bursts();
	test_pair_hints();
	test_borrowed_workers();
	test_opening();
	test_predicted();
	for (unsigned lanes : {6u, 7u, 8u})
	{
		assert(!overlap_count(lanes, 1, true));
		const auto fifo = overlap_count(lanes, 4, false);
		const auto split = overlap_count(lanes, 4, true);
		assert(split < fifo && uwp_work::pair_conflicts > split);
	}
	test_pair_concurrency();
	test_changing_scene();
	test_independent_pairs();
	{
		uwp_work::graphics_call call;
		assert(uwp_work::graphics.snapshot(uwp_diagnostics::millis()).active == 1);
	}
	assert(uwp_work::graphics.snapshot(uwp_diagnostics::millis()).completed == 1);
}
