#include "uwp_compile_work.h"
#include "uwp_spu_startup_report.h"
#include "uwp_diagnostics.h"

#include <array>
#include <cassert>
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
			while (auto job = queue.take(lane, 1))
			{
				shader_pairs::lease claim(draw_pairs, lane);
				++built.at(job->index);
				std::this_thread::yield();
				if (job->index % 3) claim.complete();
			}
		});
	}
	for (auto& thread : workers) thread.join();
	for (const auto& once : built) assert(once == 1);
	assert(pair_conflicts <= built.size() && pair_duplicates <= pair_conflicts);
}

int main()
{
	test_live_ages();
	test_live_pressure();
	test_visible_queue();
	test_pair_hints();
	for (unsigned lanes : {6u, 7u})
	{
		assert(!overlap_count(lanes, 1, true));
		const auto fifo = overlap_count(lanes, 4, false);
		const auto split = overlap_count(lanes, 4, true);
		assert(split < fifo && uwp_work::pair_conflicts > split);
	}
	test_pair_concurrency();
	{
		uwp_work::graphics_call call;
		assert(uwp_work::graphics.snapshot(uwp_diagnostics::millis()).active == 1);
	}
	assert(uwp_work::graphics.snapshot(uwp_diagnostics::millis()).completed == 1);
}
