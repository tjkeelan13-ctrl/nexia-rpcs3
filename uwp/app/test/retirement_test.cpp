#include "uwp_retirement.h"
#include "uwp_quit_progress.h"
#include "uwp_output.h"
#include "uwp_graphics.h"
#include "uwp_shader_cache.h"
#include "uwp_scene_prediction.h"
#include <memory>
#include "uwp_compile_work.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <thread>

static void test_shutdown()
{
	namespace quit = uwp_quit_progress;
	static_assert(quit::complete == 16);
	struct pool
	{
		quit::stage step;
		bool alive = true;
		void destroy()
		{
			assert(alive && quit::read().position == step);
			alive = false;
		}
	};
	struct chain
	{
		pool& owner;
		quit::stage step;
		bool fences_alive = true;
		void destroy()
		{
			assert(!owner.alive && fences_alive && quit::read().position == step);
			fences_alive = false;
		}
	};
	pool a{quit::primary_pool}, b{quit::secondary_pool};
	chain primary{a, quit::primary_fences}, secondary{b, quit::secondary_fences};
	quit::clear();

	// Delay an in-flight write across both pool releases. Its bytes must
	// survive mutation of the producer's data and the queue close.
	struct descriptor { unsigned fragment_program_hash, vertex_program_hash; };
	uwp_shader::write_queue<descriptor> queue;
	std::array<unsigned char, 16> code{};
	code.fill(42);
	if (!queue.submit({1,2}, code.data(), 16, code.data(), 16)) std::abort();
	code.fill(0);
	std::atomic<bool> started{}, resume{};
	std::thread writer([&]
	{
		queue.run([&](bool fragment, unsigned hash, const void* bytes, std::size_t size)
		{
			started.store(true);
			while (!resume.load()) std::this_thread::yield();
			assert(hash == (fragment ? 1u : 2u) && size == 16);
			return static_cast<const unsigned char*>(bytes)[0] == 42;
		}, [](const descriptor&) { return true; });
	});
	while (!started.load()) std::this_thread::yield();
	queue.close();
	quit::release_idle_chain(a, primary, quit::primary_pool, quit::primary_fences);
	assert(!primary.fences_alive && b.alive && secondary.fences_alive);
	quit::release_idle_chain(b, secondary, quit::secondary_pool, quit::secondary_fences);
	assert(!secondary.fences_alive);
	resume.store(true);
	writer.join();
	assert(queue.report().saved == 1);
	quit::clear();
}

static void test_primary_window()
{
	constexpr std::size_t count = 512;
	uwp_vk::retirement<count> work;
	static_assert(work.window == 16 && work.reserve == 64);
	std::size_t current = 0;
	for (unsigned round = 0; round < 4; ++round)
	{
		// A slow swap at 0 pins the whole younger prefix even if all the
		// other fences complete. A short burst must not wait or march
		// through a different part of the spare pool every time.
		for (std::size_t i = 1; i <= 75; ++i)
		{
			current = work.next_primary(current);
			assert(current == i);
			work.visit([&](std::size_t slot) { return slot != 0 || i == 75; });
		}
		for (std::size_t i = 0; i <= 1024; ++i)
		{
			current = work.next_primary(current);
			assert(current == i % work.window);
			work.visit([](std::size_t) { return true; });
		}
	}
	assert(work.touched == 76 && work.peak_depth == 75 && !work.saturated);

	// A long uniform backlog should never spread recordings across all
	// 512 slots just because it is a little larger than the hot ring.
	for (unsigned lag : {0u, 14u, 15u, 16u, 63u, 64u, 73u, 200u})
	{
		uwp_vk::retirement<count> ring;
		std::array<unsigned, count> retirement{};
		std::size_t slot = 0;
		for (unsigned step = 1; step < 4096; ++step)
		{
			retirement[slot] = step + lag;
			slot = ring.next_primary(slot);
			assert(!retirement[slot]);
			ring.visit([&](std::size_t i)
			{
				if (retirement[i] > step) return false;
				retirement[i] = 0;
				return true;
			});
		}
		assert(ring.touched == (std::max)(ring.window, std::size_t(lag + 2)));
		assert(ring.peak_depth == lag + 1 && !ring.saturated);
	}

	// Model swap references in submission order independently of slot
	// numbers. Exercise long GPU backlogs, hard syncs and out-of-order
	// completions, including saturation when the oldest slot is a spare.
	std::array<unsigned, count> ready{};
	std::deque<std::size_t> queued;
	unsigned waits = 0, spare_waits = 0;
	for (unsigned step = 1; step <= 12'000; ++step)
	{
		while (!queued.empty() && !ready[queued.front()])
			queued.pop_front();
		queued.push_back(current);
		const auto previous = current;
		current = work.next_primary(previous);
		assert(current < count && current != previous);
		if (queued.size() == count)
		{
			assert(current == queued.front() && ready[current]);
			++waits;
			spare_waits += current >= 64;
			ready[current] = 0; // caller's normal wait and reset
			queued.pop_front();
		}
		assert(!ready[current]);
		assert(std::find(queued.begin(), queued.end(), current) == queued.end());
		const auto phase = step % 2400;
		ready[previous] = step + (phase < 120 ? 80 : phase < 1500 ? 600 : step % 11);
		if (phase > 1600 && step % 31 == 0) ready[previous] = step;
		work.visit([&](std::size_t slot)
		{
			assert(slot != current && ready[slot]);
			if (ready[slot] > step) return false;
			ready[slot] = 0;
			return true;
		});
	}
	assert(waits && spare_waits);
	assert(work.peak_depth == count && work.touched == count && work.saturated == waits);
	namespace quit = uwp_quit_progress;
	quit::record_primary_usage(work);
	quit::mark(quit::primary_pool, 0, 100);
	const auto status = quit::read(111);
	assert((status.position & 255u) == 18 && status.since_ms == 11);
	assert(((status.position >> 8) & 1023u) == 512 && ((status.position >> 18) & 1023u) == 512);
	assert((status.position >> 28) == 15);
	quit::mark(quit::primary_fences, 0, 200);
	assert(quit::read(201).position == quit::primary_fences);
	quit::mark(quit::complete, 0, 210);
	const auto done = quit::read(222);
	assert((done.position & 255u) == 16 && (done.position >> 8) == (status.position >> 8));
	assert(done.peak_position == 18 && done.peak_ms == 100);
	quit::clear();
	assert(!quit::primary_usage.load());
}

static void test_first_retention()
{
	uwp_graphics::pipeline_budget b;
	const auto cap = [&](unsigned free, unsigned video, unsigned normal = 1152, bool automatic = true)
	{
		b.free_mib = free;
		return b.retention(automatic, normal, 1280, video);
	};
	assert(cap(3500, 1000) == 1152);
	b.keep_lbp1 = true;
	assert(cap(2303, 600) == 1152 && cap(2400, 511) == 1152);
	assert(cap(2304, 512) == 1664 && cap(1664, 384) == 1664);
	assert(cap(1663, 384) == 1152 && !b.retained);
	assert(cap(3000, 600) == 1664 && cap(3000, 383) == 1152);
	assert(cap(3000, 600) == 1664 && cap(3000, 600, 512) == 512);
	assert(cap(3000, 600, 750, false) == 750 && !b.retained);
	assert(cap(0, 1000) == 1152 && cap(3000, 0) == 1152);
}

static void test_story_dip()
{
	uwp_graphics::pipeline_budget b;
	b.keep_lbp2 = true;
	const auto step = [&](unsigned free, unsigned video, unsigned cap = 1024)
	{
		b.free_mib = free;
		return b.retention(true, cap, 1280, video, 2530);
	};
	assert(step(1428, 913) == 1024); // no speculative admission
	assert(step(3000, 1100, 1152) == 2688);
	assert(step(1535, 913) == 2560);
	assert(step(1428, 913) == 2432);
	assert(b.retirement_batch(true, 1024, 0) == 4);
	assert(b.retirement_batch(true, 1024, 512) == 48);
	assert(step(1535, 913) == 2432);
	assert(step(1407, 913) == 1024);
	assert(step(1428, 913) == 1024);
	assert(step(3000, 1100) == 2688 && step(1428, 895) == 1024);
	assert(step(3000, 1100) == 2688 && step(1428, 913, 512) == 512);
	assert(!b.retirement_batch(true, 512, 0));
}

static void test_long_sessions()
{
	// Replay the measured launch, the smallest observed free heaps, and
	// two forced drops. No re-admission during a marginal recovery.
	for (bool story : {true, false})
	{
		uwp_graphics::pipeline_budget b;
		b.keep_lbp2 = story;
		b.keep_lbp1 = !story;
		const unsigned links = story ? 2530 : 1860;
		const unsigned expected = story ? 2688 : 2112;
		const auto step = [&](unsigned free, unsigned video, unsigned count, bool pressure = false)
		{
			b.free_mib = free;
			return b.retention(true, pressure ? 512u : 1152u, 1280, video, count);
		};
		assert(step(3000, 1400, 0) < expected);
		assert(step(3000, 1400, links) == expected);
		assert(step(story ? 1562 : 1720, story ? 1050 : 1237, links) == expected);
		assert(step(story ? 1535 : 1663, 1100, links) < expected);
		assert(step(1800, 1100, links) < expected);
		if (story) assert(step(3000, 1400, expected + 1) > expected);
		else assert(step(3000, 1400, expected + 1) < expected);
		assert(step(3000, 1400, links) == expected);
		assert(step(3000, 895, links) < expected);
		assert(step(3000, 1400, links, true) == 512 && b.retained == 0);
		assert(step(3000, 1400, links) == expected);
		assert(b.retention(false, 850, 1280, 1200, links) == 850 && !b.retained);
	}
}

static void test_large_story_launch()
{
	uwp_graphics::pipeline_budget b;
	b.keep_lbp2 = true;
	std::uint64_t clock = 1;
	const auto step = [&](unsigned free, unsigned video, unsigned links, bool pressure = false)
	{
		clock += 500'000;
		const auto normal = b.normal(true, 512, clock, 1280, [&](auto& cap)
		{
			cap = 5120ull << 20;
			return (5120ull - free) << 20;
		}, pressure);
		return b.retention(true, normal, 1280, video, links);
	};

	// .37 launch. Exercise the real eviction path at the measured
	// minimum free memory in the first game window, then walk down
	// through the headroom thresholds with all programs still linked.
	for (unsigned n = 0; n <= 3526; ++n)
		assert(step(3375, 1536, n) >= n);
	const auto cap = step(2480, 1487, 3526);
	assert(cap == 3712);
	assert(uwp_shader::prediction_limit(true, 1152, cap, 2480, 1280, 1487) == 2432);
	assert(b.retirement_batch(true, 1152, 0) == 12);
	struct program { std::atomic<std::uint64_t> uwp_last_use{}; };
	std::unordered_map<unsigned, std::unique_ptr<program>> old, live;
	for (unsigned i = 0; i < 3526; ++i)
	{
		old[i] = std::make_unique<program>();
		live[i] = std::make_unique<program>();
	}
	uwp_shader::pipeline_expiry before, after;
	for (unsigned i = 0; i < 250; ++i)
	{
		const auto now = 240'000'000ull + i * 33'333;
		before.collect(old, 2560, 10'000'000, now, old.at(0).get(), old.at(1).get(), 4);
		assert(after.collect(live, cap, 10'000'000, now, live.at(0).get(), live.at(1).get(), 12).empty());
	}
	assert(old.size() == 2558 && live.size() == 3526);
	assert(step(1653, 1052, 3526) == cap);
	assert(step(1598, 1043, 3526) == 3328);
	assert(step(1530, 1033, 3526) == 3072);
	assert(step(1653, 1052, 3526) == 3072);
	assert(step(1471, 1033, 3526) == 2432);
	assert(step(1407, 1033, 3526) <= 1152);
	assert(step(2559, 1400, 3526) <= 2688);
	assert(step(2560, 1023, 3526) <= 2688);
	assert(step(2560, 1024, 3526) == cap);
	assert(step(2560, 895, 3526) <= 2560);
	assert(step(2560, 383, 3526) <= 1152);
	assert(step(3100, 1400, UINT32_MAX) == 4096);
	assert(step(3100, 1400, 3526, true) == 512 && !b.retained);
	assert(!b.retirement_batch(true, 512, 0));
	assert(b.retention(false, 777, 1280, 1280, 3526) == 777 && !b.retained);
	b.keep_lbp2 = false;
	assert(step(3100, 1400, 3526) == 1152);
}

static void test_level_pressure()
{
	// .42 replay. Compare caps against .42 with the same room and
	// launch costs. No prediction can rely on soft retention headroom.
	uwp_graphics::pipeline_budget before, after;
	before.keep_lbp2 = after.keep_lbp2 = true;
	using uwp_shader::prediction_limit;
	const auto step = [&](unsigned free, unsigned video, unsigned normal, bool levels)
	{
		auto& b = levels ? after : before;
		b.free_mib = free;
		const auto retained = b.retention(true, normal, 1280, video, 2680, false, levels);
		const auto idle = prediction_limit(true, normal, retained, free, 1280, video, false, levels ? 2680 : 0);
		const auto cap = b.protect_launch(true, normal, retained, 1280, video, 2680, 1817, levels);
		return std::pair{cap, idle};
	};
	assert(step(2727, 1487, 1152, false) == std::make_pair(2688u, 2560u));
	assert(step(2727, 1487, 1152, true) == std::make_pair(3072u, 2872u));
	assert(step(2304, 1024, 1152, true) == std::make_pair(3000u, 2872u));
	assert(step(2303, 1024, 1152, true).second <= 2432);
	assert(step(2304, 1023, 1152, true).second <= 2432);
	assert(step(1488, 1139, 1024, false) == std::make_pair(2680u, 1024u));
	assert(step(1488, 1139, 1024, true) == std::make_pair(2680u, 1024u));
	assert(step(1356, 1024, 768, false).first == 1312);
	assert(step(1356, 1024, 768, true).first == 2048);
	assert(step(1344, 1042, 768, false).first == 1024);
	assert(step(1344, 1042, 768, true) == std::make_pair(2048u, 768u));
	assert(step(1344, 1023, 768, true).first == 1024);
	assert(step(1344, 1042, 768, true).first == 1024); // cannot regrow on marginal recovery
	assert(step(1343, 1042, 512, true) == std::make_pair(512u, 512u));
	assert(!after.costly_set);
	assert(step(2727, 1487, 1152, true).first == 3072);
	assert(step(2727, 1487, 512, true) == std::make_pair(512u, 512u));
	assert(!after.costly_set);
	assert(after.retention(false, 777, 1280, 1487, 2680, false, true) == 777);
}

static void test_costly_launch()
{
	// LBP2 .38 linked 3,607 programs, 2,012 with at least 50 ms
	// of driver time. Replay one conservative heap sample per window
	// through the .38 and .39 paths, starting at a roomy admission.
	struct program { std::atomic<std::uint64_t> uwp_last_use{}; };
	std::unordered_map<unsigned, std::unique_ptr<program>> old, live;
	for (unsigned i = 0; i < 3607; ++i)
	{
		old[i] = std::make_unique<program>();
		live[i] = std::make_unique<program>();
	}
	uwp_shader::pipeline_expiry before, after;
	uwp_graphics::pipeline_budget b;
	b.keep_lbp2 = true;
	std::uint64_t now = 60'000'000;
	const auto sample = [&](unsigned free, unsigned video, unsigned base, unsigned next)
	{
		const auto normal = b.normal(true, 512, now, 1280, [&](auto& cap)
		{
			cap = 5120ull << 20;
			return (5120ull - free) << 20;
		});
		const auto admission = b.retention(true, normal, 1280, video, 3607);
		const auto idle = uwp_shader::prediction_limit(true, normal, admission, free, 1280, video);
		assert(admission == base);
		const auto cap = b.protect_launch(true, normal, admission, 1280, video, 3607, 2012);
		assert(cap == next && b.retained == (base == normal ? 0u : base));
		assert(idle <= 2432 && (free >= 1664 || idle == normal));
		const auto batch = b.retirement_batch(true, normal, 0);
		for (unsigned i = 0; i < 250; ++i, now += 33'333)
		{
			before.collect(old, base, 10'000'000, now, old.at(0).get(), old.at(1).get(), batch);
			after.collect(live, cap, 10'000'000, now, live.at(0).get(), live.at(1).get(), batch);
		}
		assert(old.size() <= base && live.size() <= next && live.size() >= old.size());
	};
	sample(3100, 1100, 3840, 3840);
	sample(1487, 943, 3072, 3607);
	assert(live.size() == 3607 && old.size() == 3067);
	sample(1443, 927, 2432, 3328);
	sample(1441, 1151, 2432, 3328);
	assert(live.size() == 3327 && old.size() == 2431);
	sample(1423, 1148, 2432, 2848);
	sample(1405, 1069, 1024, 2464);
	assert(live.size() >= 2441 && old.size() <= 1024);
	sample(1404, 1063, 1024, 2464);
	sample(1379, 1040, 1024, 1792);
	sample(1375, 1181, 768, 1696);
	sample(1487, 1040, 768, 1696); // rising margin alone cannot re-admit
	assert(live.size() >= 1673);
	sample(1343, 1040, 512, 512);
	assert(!b.costly_set && old.size() == 448 && live.size() == 448);

	// Simulate immediate demand for memory, custom limits, elevated
	// reserves and inexpensive titles. A late release cannot turn into
	// a new admission, even when expensive programs were kept before.
	for (unsigned reason = 0; reason < 7; ++reason)
	{
		b.free_mib = 2600;
		assert(b.protect_launch(true, 1152, 2048, 1280, 1100, 1900, 475) == 2048);
		b.free_mib = 1490;
		assert(b.protect_launch(true, 1024, 1024, 1280, 896, 1900, 475) == 1900);
		const auto limit = reason == 0 ? 512u : reason == 1 ? 777u : 1024u;
		assert(b.protect_launch(reason != 1, limit, limit, reason == 2 ? 1536 : 1280,
			reason == 3 ? 895 : 896, reason == 4 ? 1023 : 1900,
			reason == 5 ? 474 : reason == 6 ? 0 : 475) == limit);
		assert(!b.costly_set);
		assert(b.protect_launch(true, 1024, 1024, 1280, 896, 1900, 475) == 1024);
	}
}

static void test_lbp3_retention()
{
	uwp_graphics::pipeline_budget b;
	const auto limit = [&](unsigned free, unsigned video, unsigned normal = 1152, bool automatic = true)
	{
		b.free_mib = free;
		return b.retention(automatic, normal, 1280, video);
	};
	assert(limit(3000, 1000) == 1152);
	b.keep_lbp3 = true;
	assert(limit(2047, 900) == 1152 && limit(2500, 511) == 1152);
	assert(limit(2048, 512) == 1472 && limit(1536, 256, 1024) == 1472);
	assert(limit(1535, 256, 1024) == 1024 && !b.retained);
	assert(limit(3000, 800) == 1472 && limit(3000, 255) == 1152 && !b.retained);
	assert(limit(3000, 800) == 1472 && limit(3000, 800, 512) == 512 && !b.retained);
	assert(limit(3000, 800, 777, false) == 777 && !b.retained);
	assert(limit(0, 800) == 1152 && limit(3000, 0) == 1152);

	// After a warm launch the .26 route used 3,460 MiB and the
	// renderer reported 1,030 live objects plus 384 retirements.
	b.free_mib = 3000;
	assert(b.retention(true, 1152, 1280, 800) == 1472);
	const auto normal = b.normal(true, 512, 1, 1280, [](auto& cap)
	{
		cap = 5120ull << 20;
		return 3460ull << 20;
	});
	assert(normal == 768); // prediction ceiling is independent
	const auto warm = b.retention(true, normal, 1280, 539);
	assert(warm == 1472);
	struct program { std::atomic<std::uint64_t> uwp_last_use{}; };
	std::unordered_map<unsigned, std::unique_ptr<program>> live;
	for (unsigned i = 0; i < 1414; ++i) live[i] = std::make_unique<program>();
	uwp_shader::pipeline_expiry expiry;
	const auto* current = live.at(0).get();
	const auto* previous = live.at(1).get();
	assert(expiry.collect(live, warm, 10'000'000, 60'000'000, current, previous, 24).empty());
	assert(b.retention(true, normal, 1536, 539) == normal);
	assert(expiry.collect(live, normal, 10'000'000, 60'100'000, current, previous, 24).size() == 24);
}

static void test_lbp2_retention()
{
	uwp_graphics::pipeline_budget budget;
	std::uint64_t time = 1;
	const auto probe = [&](unsigned free, unsigned gpu, unsigned reserve = 1280, bool pressure = false)
	{
		time += 500'000;
		const auto normal = budget.normal(true, 512, time, reserve, [&](auto& cap)
		{
			cap = 5120ull << 20;
			return (5120ull - free) << 20;
		}, pressure);
		assert(normal <= 1152); // unchanged prediction limit
		return budget.retention(true, normal, reserve, gpu);
	};
	const auto standard = probe(3774, 1536);
	assert(standard == 1152); // unselected title
	budget.keep_lbp2 = true;
	assert(probe(3774, 1536) == 2560);
	assert(budget.retention(false, 512, 1280, 1536) == 512 && !budget.retained);
	assert(budget.retention(false, 4096, 1280, 1536) == 4096);
	assert(budget.retention(false, 0, 1280, 1536) == 0);

	// .16's startup and gameplay low points, allowing another 256 MiB
	// for objects now kept live. Exercise the real automatic batch trim.
	const auto startup = probe(2763, 1487);
	const auto playing = probe(1820 - 256, 1536 - 473);
	assert(startup == 2304 && playing == startup);
	struct program { std::atomic<std::uint64_t> uwp_last_use{}; };
	std::unordered_map<unsigned, std::unique_ptr<program>> live;
	decltype(live) baseline;
	for (unsigned i = 0; i < 2160; ++i)
	{
		live[i] = std::make_unique<program>();
		baseline[i] = std::make_unique<program>();
	}
	uwp_shader::pipeline_expiry expiry;
	uwp_shader::pipeline_expiry prior;
	const auto* current = live.at(0).get();
	const auto* previous = live.at(1).get();
	// With 2,160 synthetic idle objects and the old 24 per flip trim,
	// reproduce the observed 1,008 retirements. Compare identical flips.
	for (unsigned i = 0; i < 45; ++i)
	{
		const auto now = 58'000'000u + i * 33'333u;
		prior.collect(baseline, standard, 10'000'000, now, baseline.at(0).get(), baseline.at(1).get(), 24);
		assert(expiry.collect(live, playing, 10'000'000, now, current, previous, 24).empty());
	}
	assert(baseline.size() == 1152 && live.size() == 2160);
	assert(probe(1536, 512) == 2304);
	const auto reduced = probe(1535, 512);
	assert(reduced == 1664);
	assert(expiry.collect(live, reduced, 10'000'000, 60'000'001, current, previous, 24).size() == 24);
	assert(probe(1472, 384) == 1664);
	assert(probe(1471, 384) <= 1152 && !budget.retained);
	assert(probe(2559, 1536) == 1664);
	assert(probe(2560, 1536) == 2304);
	assert(probe(2560, 511) == 1664);
	assert(probe(2560, 383) <= 1152 && !budget.retained);
	assert(probe(2560, 0) <= 1152);
	assert(probe(2560, 1536) == 2304);
	assert(probe(2560, 1536, 2560) == 512);
	assert(probe(2560, 1536) == 2304);
	const auto emergency = probe(2560, 1536, 1280, true);
	assert(emergency == 512 && !budget.retained);
	assert(expiry.collect(live, emergency, 10'000'000, 60'000'002, current, previous).size() == 2160 - 24 - 448);
	assert(live.at(0).get() == current && live.at(1).get() == previous);
	assert(probe(1820, 1536) <= 1152);
	assert(probe(3000, 1536) == 2560);
	assert(probe(0, 1536) == 512);

	// .29 loaded ~2,424 objects, then crossed from 1,589 MiB to
	// 1,518 MiB free in the middle of a level change. Replay the same
	// budgets without forcing a fence or raising idle admission.
	assert(probe(2815, 1351) == 2304);
	assert(probe(2816, 767) == 2304);
	assert(probe(2816, 768) == 2560);
	const auto loading = probe(1947, 1293);
	const auto first = probe(1589, 1159);
	const auto low = probe(1518, 1061);
	assert(loading == 2560 && first == 2304 && low == 2048);
	assert(probe(1543, 1062) == 2048);
	assert(probe(1472, 768) == 2048);
	assert(probe(1472, 767) == 1664);
	assert(probe(1471, 1536) <= 1152);
	assert(probe(2816, 1536) == 2560);
	assert(probe(1792, 1536) == 2560 && probe(1791, 1536) == 2304);
	assert(probe(1518, 1061) == 2048);
	assert(probe(1518, 1061, 1280, true) == 512 && !budget.retained);

	const auto replay = [&](unsigned count, unsigned cap)
	{
		decltype(live) programs;
		uwp_shader::pipeline_expiry sweep;
		for (unsigned i = 0; i < count; ++i) programs[i] = std::make_unique<program>();
		for (unsigned i = 0; i < 40; ++i)
			sweep.collect(programs, cap, 10'000'000, 60'000'000u + i * 33'333u,
				programs.at(0).get(), programs.at(1).get(), 24);
		return count - programs.size();
	};
	assert(replay(2424, 2304) == 120 && !replay(2424, loading));
	// The last 24-program batch can finish slightly below the cap.
	assert(replay(first, 1664) == 648 && replay(first, low) == 264);
}

static void test_fight_retention()
{
	uwp_graphics::pipeline_budget b{};
	const auto cap = [&](unsigned free, unsigned video, unsigned normal = 1152, unsigned links = 1200)
	{
		b.free_mib = free;
		return b.retention(true, normal, 1280, video, links, true);
	};
	assert(cap(3000, 0) == 1152 && cap(0, 900) == 1152);
	assert(cap(2047, 800) == 1152 && cap(2048, 639) == 1152);
	assert(cap(2048, 640) == 1536 && cap(1536, 384, 768) == 1536);
	assert(cap(1535, 384, 768) == 768 && !b.retained);
	assert(cap(3000, 900, 1152, 1500) == 1792);
	assert(cap(3000, 900, 1152, 2048) == 2048);
	assert(cap(3000, 383, 1152, 2048) == 1152 && !b.retained);
	assert(cap(3000, 900, 512) == 512 && !b.retained);
	assert(b.retention(false, 777, 1280, 900, 1900, true) == 777 && !b.retained);
	assert(b.retention(true, 1152, 1280, 900, 1900) == 1152);
	using uwp_shader::prediction_limit;
	static_assert(prediction_limit(false, 1152, 1536, 2048, 1280, 640, true) == 1408);
	static_assert(prediction_limit(false, 1152, 1536, 2048, 1281, 640, true) == 1152);
	static_assert(prediction_limit(false, 1152, 1536, 2048, 1280, 639, true) == 1152);
	static_assert(prediction_limit(false, 512, 1536, 2048, 1280, 640, true) == 512);
	// A loaded arena followed by fresh combat effects. Under ample
	// headroom keep all of them. Under pressure retire idle entries.
	struct program { std::atomic<std::uint64_t> uwp_last_use{}; };
	std::unordered_map<unsigned, std::unique_ptr<program>> live;
	for (unsigned i = 0; i < 1280; ++i) live[i] = std::make_unique<program>();
	uwp_shader::pipeline_expiry expiry;
	const auto* current = live.at(0).get();
	const auto* previous = live.at(1).get();
	assert(expiry.collect(live, cap(2500, 900), 10'000'000, 60'000'000, current, previous, 24).empty());
	assert(expiry.collect(live, cap(2500, 900, 512), 10'000'000, 60'020'000, current, previous).size() == 1280 - 448);
	assert(live.at(0).get() == current && live.at(1).get() == previous);
}

int main()
{
	test_fight_retention();
	test_shutdown();
	test_primary_window();
	test_first_retention();
	test_story_dip();
	test_large_story_launch();
	test_costly_launch();
	test_level_pressure();
	test_long_sessions();
	test_lbp3_retention();
	test_lbp2_retention();
	using cache = uwp_shader::driver_cache;
	const auto hash = [](std::string_view path, auto& digest)
	{
		assert(path == "D:/cache/ABCD12345/ppu-x/shaders_cache/dzn_pipeline_cache.bin");
		digest.fill(0x9a);
		return true;
	};
	const std::string original = "D:/cache/ABCD12345/ppu-x/shaders_cache/dzn_pipeline_cache.bin";
	const auto local = cache::path("Q:/rpcs3/", original, hash);
	assert(local == "Q:/rpcs3/driver-cache/9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a9a.bin");
	assert(cache::path("", original, hash).empty() && cache::path("Q:/", "", hash).empty());
	assert(cache::path("Q:/", original, [](auto, auto&) { return false; }).empty());
	static_assert(cache::fits(cache::max_file, cache::max_total - cache::max_file, cache::reserve + cache::max_file));
	static_assert(!cache::fits(1, cache::max_total - 4095, UINT64_MAX));
	static_assert(!cache::fits(1, 0, cache::reserve + 4095));
	static_assert(!cache::fits(1, UINT64_MAX, UINT64_MAX));
	static_assert(!cache::fits(0, 0, UINT64_MAX) && !cache::fits(cache::max_file + 1, 0, UINT64_MAX));
	for (unsigned test = 0; test < 8; ++test)
	{
		unsigned attempts = 0;
		const bool newer = test & 4;
		const auto restore = [&](const std::string& path, std::uint64_t limit)
		{
			const bool legacy = path == original;
			assert(path == local || legacy);
			assert(limit == (legacy ? cache::legacy_limit : cache::max_file));
			assert(legacy == (attempts == 0 ? newer : !newer));
			++attempts;
			return test & (legacy ? 2 : 1);
		};
		assert(cache::restore(local, original, newer, restore) == bool(test & 3));
		assert(attempts == ((test & (newer ? 2 : 1)) ? 1u : 2u));
	}

	// Sustained pressure only, per-renderer budget, and balanced waiters
	// through success, early stop and nested compiler lifetimes.
	uwp_graphics::optimizer_relief relief{};
	{
		uwp_work::optimizer_wait a;
		a.begin();
		a.begin();
		assert(uwp_work::memory_waiters == 1 && uwp_work::memory_stalls == 1);
		{
			uwp_work::optimizer_wait b;
			b.begin();
			assert(uwp_work::memory_waiters == 2);
		}
		assert(uwp_work::memory_waiters == 1);
	}
	assert(uwp_work::memory_waiters == 0 && uwp_work::memory_stalls == 2);
	// Background work can make steady progress while three other workers
	// wait. Only a sustained complete stop can trigger bounded reclamation.
	assert(!relief.target(false, 512, 4, 10));
	assert(!relief.target(true, 512, 4, 400'000));
	assert(!relief.target(false, 512, 4, 800'000));
	assert(!relief.target(true, 512, 4, 900'000));
	assert(!relief.target(true, 512, 5, 2'400'000));
	assert(!relief.target(true, 512, 5, 3'899'999));
	assert(relief.target(true, 512, 5, 3'900'000) == 256);
	assert(!relief.target(true, 512, 5, 8'899'999));
	assert(!relief.target(true, 512, 5, 8'900'000));
	assert(relief.target(true, 512, 5, 10'400'000) == 192);
	assert(!relief.target(true, 512, 5, 20'000'000));
	assert(!relief.target(true, 512, 5, 22'000'000));
	uwp_graphics::optimizer_relief fresh{};
	assert(!fresh.target(true, 0, 1, 1));
	assert(!fresh.target(true, 256, 1, 900'000));
	assert(!fresh.target(true, 512, 1, 1'000'000));
	assert(fresh.target(true, 512, 1, 2'500'000) == 256);
	uwp_graphics::pipeline_budget budget{};
	unsigned probes = 0;
	std::uint64_t used = 3107, cap = 5120;
	const auto sample = [&](auto& value)
	{
		++probes;
		value = cap << 20;
		return used << 20;
	};
	assert(budget.normal(false, 512, 0, 1280, sample) == 512);
	assert(budget.normal(true, 256, 0, 1280, sample) == 256);
	assert(budget.normal(true, 0, 0, 1280, sample) == 0 && !probes);
	assert(budget.normal(true, 512, 1, 1280, sample) == 1024);
	used = 3500;
	assert(budget.normal(true, 512, 500'000, 1280, sample) == 1024 && probes == 1);
	assert(budget.normal(true, 512, 500'001, 1280, sample) == 1024 && probes == 2);
	used = 3727;
	assert(budget.normal(true, 512, 1'000'001, 1280, sample) == 1024);
	used = 3745;
	assert(budget.normal(true, 512, 1'500'001, 1280, sample) == 768);
	used = 3780;
	assert(budget.normal(true, 512, 2'000'001, 1280, sample) == 512);
	used = 3500;
	assert(budget.normal(true, 512, 2'500'001, 1280, sample) == 768);
	used = 2656;
	assert(budget.normal(true, 512, 3'000'001, 1280, sample) == 1152);
	assert(budget.normal(true, 512, 3'000'002, 1280, sample, true) == 512);
	assert(budget.normal(true, 512, 3'000'003, 1280, sample) == 512);
	used = 3107;
	assert(budget.normal(true, 512, 3'500'001, 2048, sample) == 512);
	used = 0;
	assert(budget.normal(true, 512, 4'000'001, 1280, sample) == 512);
	cap = 4096;
	used = 100;
	assert(budget.normal(true, 512, 4'500'001, 1280, sample) == 512);

	static_assert(cache::keep_baseline(32u << 20, 1408, 1280));
	static_assert(!cache::keep_baseline(33u << 20, 2048, 1280));
	static_assert(!cache::keep_baseline(1, 1407, 1280));
	static_assert(!cache::keep_baseline(1, 2048, 2048));
	std::size_t written = 0, pieces = 0;
	const auto pass = [&](std::size_t offset, std::size_t length)
	{
		assert(offset == written && length && length <= cache::chunk);
		written += length;
		++pieces;
		return length;
	};
	const auto never = [] { return false; };
	assert(cache::write_snapshot(2 * cache::chunk + 1, pass, never));
	assert(pieces == 3 && written == 2 * cache::chunk + 1);
	assert(!cache::write_snapshot(0, pass, never));
	assert(!cache::write_snapshot(cache::legacy_limit + 1, pass, never));
	assert(!cache::write_snapshot(6, [](auto, auto n) { return n - 1; }, never));
	pieces = written = 0;
	assert(!cache::write_snapshot(2 * cache::chunk, pass, [&] { return pieces == 1; }));
	assert(written == cache::chunk);
	pieces = written = 0;
	assert(!cache::write_snapshot(1, pass, [&] { return pieces == 1; }));

	struct program { std::atomic<std::uint64_t> uwp_last_use{}; };
	std::unordered_map<unsigned, std::unique_ptr<program>> pipelines;
	for (unsigned i = 0; i < 723; ++i) pipelines[i] = std::make_unique<program>();
	auto* current = pipelines.at(0).get();
	auto* previous = pipelines.at(1).get();
	pipelines[2].reset();
	pipelines[3]->uwp_last_use = 55'000'000;
	uwp_shader::pipeline_expiry expiry;
	assert(expiry.collect(pipelines, 768, 10'000'000, 60'000'000, current, previous).empty());
	assert(expiry.collect(pipelines, 256, 30'000'000, 60'000'000, current, previous, 48).size() == 48);
	assert(pipelines.at(0).get() == current && pipelines.at(1).get() == previous && !pipelines.at(2) && pipelines.at(3));
	assert(expiry.collect(pipelines, 512, 10'000'000, 60'000'000, current, previous).size() == 674 - 448);
	// A pressure trim still releases the full batch even if all eligible
	// victims are predicted. Ignore pending, recently used and bound PSOs.
	{
		uwp_shader::scene_plan plan;
		std::vector<uwp_shader::scene_plan::stamp> files;
		struct entry { std::atomic<std::uint64_t> uwp_last_use{}; unsigned id{}; };
		std::unordered_map<unsigned, std::unique_ptr<entry>> live;
		for (unsigned i = 1; i <= 300; ++i)
		{
			files.emplace_back(i, i);
			auto& p = live[i] = std::make_unique<entry>();
			p->uwp_last_use = i > 256 ? 45'000'000 : i;
			p->id = i;
		}
		live[301].reset();
		plan.seed(files);
		uwp_shader::pipeline_expiry policy;
		auto evicted = policy.collect(live, 256, 30'000'000, 60'000'000,
			live.at(255).get(), live.at(256).get(), 48,
			[&](const entry& p) { return plan.retention(p.id, false, false); });
		assert(evicted.size() == 48 && live.size() == 253);
		assert(!live.at(301) && live.at(255) && live.at(256) && live.at(257));
		for (const auto& p : evicted) assert(p->id >= 207 && p->id <= 254 && plan.rank(p->id));
	}
	// 500 resident programs plus the observed 192-job burst fit in a
	// 512-entry resident budget until the compilers actually publish.
	{
		decltype(pipelines) burst;
		for (unsigned i = 0; i < 692; ++i)
		{
			if (i < 500) burst[i] = std::make_unique<program>();
			else burst[i].reset();
		}
		uwp_shader::pipeline_expiry policy;
		assert(policy.collect(burst, 512, 10'000'000, 60'000'000, current, previous).empty());
		for (unsigned i = 500; i < 520; ++i)
		{
			burst[i] = std::make_unique<program>();
			burst[i]->uwp_last_use = 60'001'000;
		}
		assert(policy.collect(burst, 512, 10'000'000, 60'100'000, current, previous).empty());
		assert(policy.collect(burst, 512, 10'000'000, 60'250'000, current, previous).size() == 520 - 448);
		assert(!burst.at(600) && burst.at(500));
		assert(policy.collect(burst, 256, 10'000'000, 60'260'000, current, previous, 48).size() == 48);
	}
	using uwp_output::choose;
	using uwp_output::paired_glass;
	static_assert(paired_glass("BCUS98148"));
	static_assert(!paired_glass("BCUS98372"));
	static_assert(!paired_glass("BCUS98362"));
	static_assert(!paired_glass(""));
	static_assert(choose(false,false).height == 1080 && !choose(false,false).direct);
	static_assert(choose(true,true).width == 1920 && !choose(true,true).direct);
	static_assert(choose(true,false).width == 1280 && choose(true,false).direct);
	static_assert(choose(true,false).height == 720);

	// Differential test of the Xbox primary chain against .30's 511-buffer
	// pass. Keep out-of-order completions, hard sync and wrapping pending work.
	constexpr unsigned count = 512;
	uwp_vk::retirement<count> work;
	std::array<unsigned, count> reference{}, actual{};
	unsigned old_checks = 0, new_checks = 0;
	for (unsigned step = 1; step <= 24'000; ++step)
	{
		const unsigned prev = (step - 1) % count, current = step % count;
		actual[prev] = reference[prev] = step + (step % 1009 == 0 ? 525 : (step % 7));
		actual[current] = reference[current] = 0;
		work.advance(prev, current);
		// A hard sync may complete the current recording before moving on.
		if (step % 13 == 0) reference[prev] = actual[prev] = 0;
		for (unsigned i = 0; i < count; ++i)
		{
			if (i == current) continue;
			++old_checks;
			if (reference[i] <= step) reference[i] = 0;
		}
		work.visit([&](std::size_t i)
		{
			++new_checks;
			assert(i != current);
			if (actual[i] > step) return false;
			actual[i] = 0;
			return true;
		});
		assert(reference == actual);
	}
	std::printf("24,000 switches: %u vs %u buffer checks, identical outstanding work\n", old_checks, new_checks);
	assert(new_checks < old_checks / 50);
}
