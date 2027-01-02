#include "uwp_scene_prediction.h"
#include "uwp_shader_cache.h"
#include "uwp_rsx_transfer.h"
#include "uwp_graphics.h"
#include <cassert>
#include <cstdio>
#include <memory>

using plan = uwp_shader::scene_plan;

static void test_link_schedule()
{
	uwp_shader::link_schedule q;
	for (unsigned test = 0; test < 5; ++test)
	{
		q.begin(test == 1 ? 127 : test == 2 ? 8193 : 2156, test == 3 ? 1 : test == 4 ? 33 : 8, test != 0);
		assert(q.keys.empty() && q.index(6) == 6);
		q.prepare(128, 1000);
		q.finish(1000);
		assert(uwp_shader::lbp2_preload.read()[0] == 0);
	}
	// Simulate file drops on the read pass, leaving only valid slots.
	constexpr unsigned n = 2156;
	q.begin(n + 12, 8, true);
	for (unsigned i = 0; i < n; ++i) q.keys[i] = {i / 6, i / 2};
	q.prepare(n, 1299);
	std::vector<bool> seen(n);
	for (unsigned i = 0; i < n; ++i)
	{
		const auto slot = q.index(i);
		assert(slot < n && !seen[slot]);
		seen[slot] = true;
	}
	const auto during = uwp_shader::lbp2_preload.read();
	assert(during[0] == 129 && during[1] == (n | (n / 2 << 16)));
	assert((during[2] & 0xffffu) == n / 2 && (during[2] >> 16) < n / 2);
	assert((during[3] >> 16) < (during[3] & 0xffffu));
	q.finish(182276);
	assert(q.keys.empty() && q.index(11) == 11);
	assert(uwp_shader::lbp2_preload.read()[0] == (129 | (18227u << 16)));

	// Neither a fully independent set nor a single shared pair can
	// improve. Preserve the original worker order in both cases.
	for (bool repeated : {false, true})
	{
		q.begin(n, 8, true);
		for (unsigned i = 0; i < n; ++i) q.keys[i] = {repeated ? 1u : i, repeated ? 2u : 2 * i};
		q.prepare(n, 700000);
		for (unsigned i = 0; i < n; ++i) assert(q.index(i) == i);
		q.finish(900000);
		const auto stats = uwp_shader::lbp2_preload.read();
		assert(stats[0] == UINT32_MAX && stats[1] >> 16 == (repeated ? 1 : n));
		assert(stats[2] == (repeated ? (n - 1) * 65537u : 0u));
	}
	// Long batches of the same vertex stage defeat a nearby scan.
	// A 1,381-job cache with a partial final row exercises each side
	// of the opening/cold boundary and both empty partitions.
	constexpr unsigned jobs = 1381;
	for (unsigned warm : {0u, 1u, 817u, 1380u, jobs})
	{
		q.begin(jobs, 8, true);
		for (unsigned i = 0; i < jobs; ++i)
		{
			q.keys[i] = {i / 50, i / 2};
			q.hints[i] = i;
		}
		q.prepare(jobs, 1, [&](auto i) { return i >= warm; });
		std::vector<bool> used(jobs);
		for (unsigned i = 0; i < jobs; ++i)
		{
			const auto pos = q.index(i);
			assert(pos < jobs && !used[pos] && (pos < warm) == (i < warm));
			used[pos] = true;
		}
		const auto stats = uwp_shader::lbp2_preload.read();
		assert((stats[2] >> 16) <= (stats[2] & 65535u));
		assert((stats[3] >> 16) <= (stats[3] & 65535u));
		if (!warm || warm == jobs)
			assert((stats[3] & 65535u) == 1353 && !(stats[3] >> 16));
		q.finish(10);
	}
	uwp_shader::lbp2_preload.reset();
}

static void test_preload()
{
	plan fresh;
	assert(fresh.retention(11, true, false) < fresh.retention(12, false, false));
	assert(fresh.retention(12, false, false) < fresh.retention(13, true, true));
	std::vector<plan::stamp> unusable{{0, 1}, {-1, 2}, {42, 3}, {42, 4}, {75, 0}};
	fresh.seed(unusable);
	assert(!fresh.inferred() && !fresh.known(3));
	// A real use outranks file chronology. Duplicates and timestamp ties
	// have deterministic order even when worker completion is reversed.
	std::vector<plan::stamp> stamps{{20, 25}, {10, 17}, {0, 42}, {20, 18}, {15, 17}, {30, 19}};
	fresh.seed(stamps);
	assert(!fresh.previous() && fresh.inferred() == 4 && !fresh.recorded());
	assert(fresh.rank(17) > fresh.rank(18) && fresh.rank(18) > fresh.rank(25));
	assert(!fresh.known(42) && !fresh.pending() && fresh.save().empty());
	fresh.observe(17);
	assert(!fresh.pending() && fresh.rank(18));
	fresh.observe(18);
	assert(fresh.next([](auto) { return true; }) == 25);
	fresh.observe(19);
	const auto history = fresh.save();
	assert(history.size() == 5 && history[1] == 17 && history[2] == 18 && history[3] == 19);
	plan replay;
	assert(replay.restore(history) && !replay.known(25));
	std::reverse(stamps.begin(), stamps.end());
	replay.seed(stamps);
	assert(replay.previous() == 3 && replay.inferred() == 1 && replay.rank(19) > replay.rank(25));
	replay.observe(17);
	replay.observe(18);
	assert(replay.save().empty());
	plan bounded;
	std::vector<plan::stamp> over(plan::capacity + 1);
	over[0] = {1, 1};
	over[1] = {2, 2};
	bounded.seed(over);
	assert(!bounded.inferred());
}

static void test_large_preload()
{
	// Synthetic state sharing at the observed size. The date order has
	// no influence on the order in which workers acquire the recipe lock.
	std::vector<plan::stamp> files;
	for (unsigned i = 1; i <= 1697; ++i) files.emplace_back(i, i);
	plan startup;
	startup.enabled = true;
	startup.seed(files);
	for (unsigned i = 1; i <= 1697; ++i)
		assert(startup.postpone_preload(i, i % 97, i % 233) == (i > 1024));
	assert(!startup.postpone_preload(2048, 1, 1));
	startup.finish_preload();
	assert(startup.postponed == 673 && !startup.postpone_preload(1697, 1, 1));
	assert(startup.save().empty());

	// Deferred recipes stay in the predicted sequence and normal gameplay
	// can promote them into the next launch's guaranteed set.
	startup.observe(1023);
	startup.observe(1024);
	assert(startup.next([](auto) { return true; }) == 1025);
	startup.observe(1697);
	plan replay;
	replay.enabled = true;
	assert(replay.restore(startup.save()));
	replay.seed(files);
	assert(!replay.postpone_preload(1696, 1, 1));
	assert(!replay.postpone_preload(1695, 2, 1));
	assert(!replay.postpone_preload(1694, 1, 2));
	assert(replay.postpone_preload(1693, 2, 2));
	assert(!replay.postpone_preload(1697, 2, 2));
	assert(!replay.postpone_preload(1, 1, 1));

	// A smaller cache, duplicate files, inactive historical keys, an
	// incomplete survey or unusable dates must retain full preloading.
	plan old;
	for (unsigned i = 2000; i <= 3600; ++i) old.observe(i);
	auto check_all = [&](std::vector<plan::stamp> entries, bool enabled, bool complete)
	{
		plan run;
		run.enabled = enabled;
		assert(run.restore(old.save()));
		run.seed(entries, complete);
		for (const auto& file : entries)
			assert(!run.postpone_preload(file.second, 1, 1));
		run.finish_preload();
		assert(!run.postponed);
	};
	check_all(files, false, true);
	check_all(files, true, false);
	auto copied = files;
	for (auto& file : copied) file.first = 42;
	check_all(copied, true, true);
	copied.front().first = 41;
	check_all(copied, true, true);
	files.resize(1152);
	check_all(files, true, true);
	files.resize(1697, {1, 1});
	check_all(files, true, true);
}

static void test_opening_first()
{
	constexpr unsigned count = 3137;
	plan saved, p;
	uwp_shader::link_schedule q;
	q.begin(count + 7, 8, true);
	std::vector<plan::stamp> files;
	for (unsigned i = 1; i <= count; ++i)
	{
		saved.observe(i);
		files.emplace_back(10 + i, i);
		// Simulate disk workers completing in reverse order. Cold
		// variants arrive first and share both stages with the opening.
		q.hints[count - i] = i;
		q.keys[count - i] = {i % 521, i % 1201};
	}
	p.enabled = true;
	assert(p.restore(saved.save()));
	p.seed(files, true, true);
	q.prepare(count, 100, [&](plan::id key) { return p.later_variant(key); });
	std::vector<bool> seen(count);
	for (unsigned i = 0; i < count; ++i)
	{
		const auto slot = q.index(i);
		assert(slot < count && !seen[slot]);
		seen[slot] = true;
		const unsigned token = static_cast<unsigned>(q.hints[slot]);
		assert((token <= 1792) == (i < 1792));
		assert(p.postpone_preload(token, token % 521, token % 1201) == (i >= 1792));
	}
	q.finish(200);
	p.finish_preload();
	assert(p.postponed == count - 1792 && !p.later_variant(count));
	assert(q.hints.empty() && q.index(1) == 1);
}

static void test_eligible_link_survey()
{
	// A large listing can fit after excluding stage-only strips and
	// merging duplicate hints. The link schedule itself stays complete.
	constexpr unsigned listed = 4300, candidates = 3719, unique = 3652;
	plan history;
	for (unsigned i = 1; i <= unique; ++i) history.observe(i);
	const auto saved = history.save();
	for (unsigned mode = 0; mode < 6; ++mode)
	{
		plan run;
		run.enabled = true;
		if (mode != 3) assert(run.restore(saved));
		std::vector<plan::stamp> stamps(listed);
		uwp_shader::link_schedule q;
		q.begin(listed, 8, true);
		for (unsigned i = 0; i < candidates; ++i)
		{
			stamps[i].first = mode == 0 ? candidates - i : 100;
			q.keys[i] = {i % 100, i % 1100};
		}
		if (mode == 4) stamps.front().first = 0;
		run.seed_links(stamps, q.hints, candidates, mode != 2, [&](unsigned i)
		{
			return static_cast<plan::id>(mode == 5 && i == 0 ? unique + 1 : unique - i % unique);
		});
		assert(stamps.size() == unique + (mode == 5));
		q.prepare(candidates, 20, [&](plan::id key) { return run.later_variant(key); });
		std::vector<bool> seen(candidates), claimed(unique + 2);
		for (unsigned i = 0; i < candidates; ++i)
		{
			const auto slot = q.index(i);
			assert(slot < candidates && !seen[slot]);
			seen[slot] = true;
			const auto key = q.hints[slot];
			assert(key == (mode == 5 && !slot ? unique + 1 : unique - slot % unique));
			if (claimed[key]) continue;
			claimed[key] = true;
			const bool defer = run.postpone_preload(key, key % 100, key % 1100);
			assert(defer == (mode < 2 && key > 1792));
		}
		run.finish_preload();
		assert(run.postponed == (mode < 2 ? unique - 1792 : 0u));
	}
	plan over;
	over.enabled = true;
	std::vector<plan::stamp> many(listed, {1, 0});
	std::vector<plan::id> tokens(listed);
	over.seed_links(many, tokens, listed, true, [](unsigned i) { return i + 1; });
	assert(!over.inferred() && !over.postpone_preload(4000, 7, 8));
}

static void test_level_refill()
{
	// .42 launched 2,680 links and deferred 972. Simulate a reordered
	// cache with the first 888 later states introducing unique stages.
	constexpr unsigned count = 3652, opening = 2680;
	plan history;
	std::vector<plan::stamp> files;
	for (unsigned i = 1; i <= count; ++i)
	{
		history.observe(i);
		files.emplace_back(i, i);
	}
	for (bool levels : {false, true})
	{
		plan p;
		p.levels = levels;
		p.enabled = true;
		assert(p.restore(history.save()));
		p.seed(files, true, true);
		for (unsigned i = 1; i <= opening; ++i)
			assert(!p.postpone_preload(i, i, i));
		for (unsigned i = count; i > opening; --i)
			assert(p.postpone_preload(i, i % 31 + 1, i % 127 + 1));
		p.finish_preload();
		assert(p.postponed == 972 && p.level_queue() == levels);
		assert(!p.pending());
		p.observe(1);
		assert(!p.pending());
		p.observe(2);
		unsigned warmed = 0;
		for (unsigned j = 0; j < 250 && p.pending(); ++j)
		{
			unsigned probes = 0;
			const auto id = p.next([&](auto i) { ++probes; return i > opening; });
			assert(probes <= 8);
			if (id) assert(id == opening + ++warmed);
		}
		assert(!p.pending() && warmed == (levels ? 192u : 0u));
		// A real sequence change can still reach later states.
		p.observe(3010);
		assert(!p.pending());
		p.observe(3011);
		assert(p.next([](auto) { return true; }) == 3012);
	}
}

static void test_story_history()
{
	plan saved;
	std::vector<plan::stamp> files;
	for (unsigned i = 1; i <= 2856; ++i)
	{
		saved.observe(i);
		files.emplace_back(2857 - i, i);
	}
	for (bool complete : {false, true})
	for (bool story : {false, true})
	{
		plan p;
		p.enabled = true;
		assert(p.restore(saved.save()));
		p.seed(files, complete, story);
		for (unsigned i = 1; i <= 2856; ++i)
		{
			const bool unique = i == 2010 || i == 2250;
			assert(p.postpone_preload(i, i == 2010 ? 8000 : i % 200, i == 2250 ? 9000 : i % 500)
				== (complete && story && i > 1792 && !unique));
		}
		p.finish_preload();
		assert(p.postponed == (complete && story ? 1062u : 0u));
		if (p.postponed)
		{
			assert(p.retention(22, false, false) > p.retention(300, false, false));
			assert(p.retention(800, false, false) > p.retention(2050, false, false));
			assert(p.retention(2050, true, true) > p.retention(800, false, false));
			p.observe(1791);
			p.observe(1792);
			assert(p.next([](auto){ return true; }) == 1793);
		}
	}
	for (unsigned i = 2857; i <= plan::capacity; ++i) saved.observe(i);
	plan full;
	full.enabled = true;
	assert(full.restore(saved.save()) && full.previous() == plan::capacity);
	full.seed(files, true, true);
	assert(!full.postpone_preload(1, 1, 2));
	assert(full.postpone_preload(2050, 1, 2));
	using uwp_shader::prediction_limit;
	static_assert(prediction_limit(true, 1152, 2304, 1664, 1280, 512) == 2176);
	static_assert(prediction_limit(true, 1152, 2304, 1663, 1280, 512) == 1152);
	static_assert(prediction_limit(true, 1152, 2304, 1664, 1281, 512) == 1152);
	static_assert(prediction_limit(true, 1152, 2304, 1664, 1280, 511) == 1152);
	static_assert(prediction_limit(true, 512, 2304, 2048, 1280, 600) == 512);
	static_assert(prediction_limit(false, 1152, 2304, 2048, 1280, 600) == 1152);
}

static void test_revisit()
{
	// A route can be replayed in one launch, with no timestamp hints.
	plan session;
	for (unsigned i = 1; i <= 100; ++i) session.observe(i);
	auto original = session.save();
	assert(!session.pending());
	session.observe(1, true);
	assert(!session.pending());
	session.observe(2, true);
	unsigned probes = 0;
	while (session.pending())
		assert(!session.next([&](auto) { ++probes; return false; }));
	assert(probes == plan::ahead && session.rank(100));
	session.retired(1, false); // behind
	session.retired(80, false); // outside the speculative window
	assert(!session.pending());
	session.retired(9, false);
	session.retired(5, false);
	session.retired(10, false);
	assert(session.pending());
	assert(session.next([](auto) { return true; }) == 5);
	// A short restart can go back fewer than eight positions.
	session.observe(1, true);
	assert(!session.pending());
	session.observe(2, true);
	assert(session.next([](auto) { return true; }) == 3);
	assert(original == session.save() && session.recorded() == 100);
}

static void test_route_jump()
{
	plan session;
	std::vector<plan::stamp> stamps;
	for (unsigned i = 1; i <= 900; ++i) stamps.emplace_back(i, i);
	session.seed(stamps);
	for (unsigned i = 1; i <= 500; ++i) session.observe(i);
	assert(session.pending() && session.rank(501) == plan::retain);
	const auto next = [&] { return session.next([](auto) { return true; }); };

	// One old overlay (even if repeated) must not retarget a pressure trim.
	session.observe(2, true);
	session.observe(2, true);
	assert(!next() && !session.rank(3) && session.rank(501) == plan::retain);
	session.observe(501);
	assert(next() == 502);
	// A single distant forward match is also provisional.
	session.observe(800);
	assert(!next() && session.rank(502) == plan::retain && !session.rank(801));
	session.observe(502);
	assert(next() == 503);

	// A genuine restart and subsequent level jump need two matches each.
	session.observe(1, true);
	assert(!next() && session.rank(503) == plan::retain);
	session.observe(2, true);
	assert(next() == 3 && !session.rank(503));
	session.observe(500, true);
	session.observe(505);
	assert(next() == 506);
	// A long unrelated burst invalidates both old and proposed routes.
	session.observe(2, true);
	for (unsigned i = 901; i <= 908; ++i) session.observe(i);
	session.observe(3, true);
	assert(!next());
	session.observe(4, true);
	assert(next() == 5);
}

static void test_return_during_trim()
{
	// A constructed sequence with 671 preloads. A single returned material
	// interrupts the transition. Compare the old cursor position after the
	// interruption with a real, corroborated restart under identical limits.
	struct item { std::atomic<std::uint64_t> uwp_last_use{}; unsigned id{}; };
	auto trial = [](bool restart)
	{
		plan route;
		std::vector<plan::stamp> stamps;
		std::unordered_map<unsigned, std::unique_ptr<item>> live;
		for (unsigned i = 1; i <= 671; ++i)
		{
			stamps.emplace_back(i, i);
			auto& p = live[i] = std::make_unique<item>();
			p->id = i;
			p->uwp_last_use = (i >= 350 && i <= 500) || i <= 2 ? 59'000'000 : i;
		}
		route.seed(stamps);
		for (unsigned i = 1; i <= 500; ++i) route.observe(i);
		if (restart) route.observe(1, true);
		route.observe(2, true);
		uwp_shader::pipeline_expiry policy;
		auto trim = [&](unsigned limit, unsigned batch)
		{
			return policy.collect(live, limit, batch ? 30'000'000 : 10'000'000, 60'000'000,
				live.at(2).get(), live.at(500).get(), batch, [&](const item& p)
				{
					return route.retention(p.id, p.id <= 500, p.id <= 2);
				}).size();
		};
		assert(trim(512, 0) == 223 && trim(256, 48) == 48 && trim(192, 48) == 48);
		assert(live.size() == 352);
		unsigned upcoming = 0;
		for (unsigned i = 501; i <= 671; ++i) upcoming += live.contains(i);
		return upcoming;
	};
	assert(trial(false) == 171 && trial(true) == 0);
}

static void test_superseded_prediction()
{
	uwp_work::draw_queue<unsigned> queue;
	auto hint = std::make_shared<uwp_work::draw_demand>();
	hint->speculative = true;
	assert(!queue.submit(1, 0, hint, 41u));
	hint->superseded.store(true, std::memory_order_release);
	assert(queue.submit(0, 1, std::make_shared<uwp_work::draw_demand>(), 42u) == 1);
	assert(!queue.take_prediction());
	auto visible = queue.take();
	assert(visible && *visible == 42);
	assert(!queue.take_prediction() && !queue.has_prediction());
	assert(hint.use_count() == 1);
	// Cancellation belongs to one request. It cannot discard a later one
	// or invalidate a worker that won the race and started compiling.
	auto fresh = std::make_shared<uwp_work::draw_demand>();
	fresh->speculative = true;
	assert(!queue.submit(1, 2, fresh, 43u));
	auto claimed = queue.take_prediction();
	fresh->superseded.store(true, std::memory_order_release);
	assert(claimed && *claimed == 43 && fresh.use_count() == 1);
	assert(!queue.submit(1, 3, hint, 44u));
	queue.clear();
	assert(hint.use_count() == 1 && !queue.has_prediction());
}

static void test_pressure_trim()
{
	// Adverse synthetic case with the observed resident and trim counts.
	// Only the first 200 cached PSOs were used by the intro. Make the next
	// 200 the oldest by publication time, then publish 200 unrelated jobs.
	uwp_graphics::pipeline_budget budget;
	const auto limit = budget.normal(true, 512, 1, 1280, [](auto& cap)
	{
		cap = 5120ull << 20;
		return (5120ull - 1203) << 20;
	}, true);
	assert(limit == 512 && budget.free_mib == 1203);
	assert(!uwp_shader::predict_when_idle(budget.free_mib, 1280, 0, false, false, false, 448, limit));
	struct item { std::atomic<std::uint64_t> uwp_last_use{}; unsigned id{}; bool visited{}; };
	auto trial = [&](bool protect)
	{
		plan order;
		std::vector<plan::stamp> stamps;
		for (unsigned i = 671; i; --i) stamps.emplace_back(i, i);
		order.seed(stamps);
		assert(order.inferred() == 671 && !order.previous());
		std::unordered_map<unsigned, std::unique_ptr<item>> entries;
		for (unsigned i = 1; i <= 871; ++i)
		{
			auto& it = entries[i] = std::make_unique<item>();
			it->id = i;
			it->visited = i <= 200 || i > 671;
			if (it->visited) order.observe(i);
			it->uwp_last_use = i > 671 ? 59'000'000 : it->visited ? 20'000'000 : i;
		}
		assert(order.recorded() == 400 && !order.pending() && !order.rank(201));
		assert(order.retention(201, false, false) < order.retention(1, true, true));
		uwp_shader::pipeline_expiry policy;
		auto retired = policy.collect(entries, limit, 10'000'000, 60'000'000,
			entries.at(870).get(), entries.at(871).get(), 0,
			[&](const item& it) { return protect ? order.retention(it.id, it.visited, false) : 0u; });
		assert(retired.size() == 423 && entries.size() == 448);
		for (const auto& it : retired) order.retired(it->id, !it->visited);
		unsigned kept = 0;
		for (unsigned i = 201; i <= 400; ++i) kept += entries.contains(i);
		assert(order.unseen_retired == (protect ? 223u : 423u));
		return kept;
	};
	assert(trial(false) == 0 && trial(true) == 200);
}

static void test_fight_preload()
{
	plan history;
	for (unsigned i = 1; i <= 400; ++i) history.observe(i);
	const auto saved = history.save();
	std::vector<plan::stamp> files;
	for (unsigned i = 1; i <= 1200; ++i) files.emplace_back(i, i);
	// Neither a cold launch nor a short or stale history is evidence
	// that a material is dispensable. Partial listings are ineligible.
	for (unsigned trial = 0; trial < 5; ++trial)
	{
		plan p;
		p.enabled = p.fight = true;
		if (trial)
		{
			plan old;
			for (unsigned i = 1; i <= (trial == 1 ? 255u : 400u); ++i) old.observe(i + (trial == 2 ? 2000 : 0));
			assert(p.restore(old.save()));
		}
		auto list = files;
		if (trial == 4) list[42].first = 0;
		p.seed(list, trial != 3);
		for (unsigned i = 1; i <= 1200; ++i)
			assert(!p.later_variant(i) && !p.postpone_preload(i, 7, 9));
		p.finish_preload();
		assert(!p.postponed);
	}
	plan p;
	p.enabled = p.fight = true;
	assert(p.restore(saved));
	p.seed(files);
	for (unsigned i = 1; i <= 464; ++i)
		assert(!p.later_variant(i) && !p.postpone_preload(i, 7, 9));
	assert(p.later_variant(465));
	assert(!p.postpone_preload(465, 7, 10));
	assert(!p.postpone_preload(466, 8, 9));
	assert(!p.postpone_preload(467, 8, 10)); // distinct pair of existing stages
	for (unsigned i = 1200; i >= 468; --i)
		assert(p.postpone_preload(i, 7, 9) == (i > 1200 - 192));
	p.finish_preload();
	assert(p.postponed == 192 && !p.pending());
	p.observe(1);
	p.observe(2);
	unsigned next = 1200 - p.postponed + 1, scans = 0;
	while (p.pending())
	{
		unsigned calls = 0;
		const auto token = p.next([&](auto key) { ++calls; return key >= next; });
		assert(calls <= 8 && ++scans < 300);
		if (token) { assert(token == next); ++next; }
	}
	assert(next == 1201);
}

int main()
{
	test_fight_preload();
	test_eligible_link_survey();
	static_assert(uwp_shader::prediction_limit(true, 1152, 2112, 1664, 1280, 896) == 1984);
	test_story_history();
	test_level_refill();
	test_opening_first();
	test_link_schedule();
	{
		uwp_shader::progress_gate gate;
		assert(!gate.due(0, 50, 0, false) && gate.due(1, 50, 1, false));
		assert(!gate.due(2, 50, 100000, false) && gate.due(3, 50, 100001, false));
		assert(gate.due(4, 50, 100002, true) && !gate.due(4, 50, 200003, true));
		assert(gate.due(50, 50, 100003, false));
		uwp_shader::progress_gate batch;
		unsigned updates = 0;
		for (unsigned n = 1; n <= 2221; ++n) updates += batch.due(n, 2221, 16000ull * n, false);
		assert(updates == 319 && batch.last == 2221);
		uwp_shader::progress_gate expensive;
		assert(expensive.due(1, 100, 1, false));
		expensive.presented(20'000);
		assert(!expensive.due(2, 100, 240'000, false));
		assert(expensive.due(3, 100, 240'001, false));
		expensive.presented(UINT64_MAX);
		assert(!expensive.due(4, 100, 540'000, false));
		assert(expensive.due(5, 100, 540'001, false));
		assert(expensive.due(6, 100, 540'002, true));
		assert(expensive.due(7, 100, 12, false)); // clock reset
		for (unsigned i = 0; i < 8; ++i) expensive.presented(1'000);
		assert(!expensive.due(8, 100, 100'011, false));
		assert(expensive.due(9, 100, 100'012, false));
		assert(expensive.due(100, 100, 100'013, false));
		uwp_shader::progress_gate loaded;
		updates = 0;
		for (unsigned n = 1; n <= 2221; ++n)
		{
			if (!loaded.due(n, 2221, 16'000ull * n, false)) continue;
			loaded.presented(48'800);
			++updates;
		}
		assert(updates == 118 && loaded.last == 2221);
		assert(!uwp_shader::in_disk_link);
		{
			uwp_shader::link_scope task;
			{ uwp_shader::link_scope nested; }
			assert(uwp_shader::in_disk_link);
		}
		assert(!uwp_shader::in_disk_link);
		uwp_shader::launch_cost stats{};
		stats.entering(); stats.entering();
		stats.completed(50'000, true);
		stats.completed(49'999, false);
		stats.progress_us = 3579;
		stats.presented = 2;
		stats.combined = 70000;
		stats.unsupported = 1;
		const auto s = stats.read();
		assert(s[0] == 65538 && s[1] == 99 && s[2] == 131073 && s[3] == 196610);
		assert(s[4] == 50'000 && s[5] == 131071 && !stats.active);
		stats.reset();
		assert(stats.read() == decltype(s){});
	}
	test_preload();
	test_large_preload();
	test_revisit();
	test_route_jump();
	test_return_during_trim();
	test_superseded_prediction();
	test_pressure_trim();
	plan study;
	for (unsigned i = 1; i <= 622; ++i)
	{
		study.observe(i);
		study.observe(i);
	}
	const auto history = study.save();
	assert(history.size() == 624 && study.recorded() == 622);
	plan playback;
	assert(playback.restore(history) && playback.previous() == 622);
	assert(!playback.restore(history) && !playback.pending());
	assert(!playback.known(750) && playback.known(622));
	playback.observe(1);
	assert(!playback.pending());
	playback.observe(2);
	assert(playback.pending() && playback.rank(3) == plan::retain && playback.rank(3 + plan::retain) == 0);
	assert(playback.next([](auto id) { return id == 6; }) == 6);
	unsigned probes = 0;
	assert(!playback.next([&](auto) { ++probes; return false; }) && probes == 8);
	playback.observe(500);
	assert(!playback.pending());
	playback.observe(505);
	assert(playback.next([](auto) { return true; }) == 506);
	for (unsigned i = 701; i <= 708; ++i) playback.observe(i);
	assert(!playback.pending() && !playback.rank(509));
	playback.observe(30);
	playback.observe(33);
	assert(playback.pending() && playback.rank(34));
	plan branch;
	assert(branch.restore(playback.save()));
	assert(branch.previous() == 630 && branch.known(622) && branch.known(705));
	plan short_run;
	assert(short_run.restore(history));
	short_run.observe(1);
	assert(short_run.save().empty());
	short_run.observe(2);
	assert(short_run.save().empty());

	// The previous route is learned from the RSX, irrespective of preload
	// order. Use a synthetic eviction where every upcoming state is old.
	plan sequence;
	assert(sequence.restore(history));
	sequence.observe(1);
	sequence.observe(2);
	struct program { std::atomic<std::uint64_t> uwp_last_use{}; unsigned id{}; };
	auto trial = [&](bool protect)
	{
		std::unordered_map<unsigned, std::unique_ptr<program>> items;
		for (unsigned i = 1; i <= 622; ++i)
		{
			auto& p = items[i] = std::make_unique<program>();
			p->uwp_last_use = i;
			p->id = i;
		}
		uwp_shader::pipeline_expiry expiry;
		auto retired = expiry.collect(items, 512, 1, 1'000'000, items.at(1).get(), items.at(2).get(), 0,
			[&](const program& p) { return protect ? sequence.rank(p.id) : 0u; });
		assert(retired.size() == 174 && items.size() == 448);
		unsigned hits = 0;
		for (unsigned i = 3; i <= 66; ++i) hits += items.contains(i);
		return hits;
	};
	assert(trial(false) == 0 && trial(true) == 64);
	plan full;
	for (unsigned i = 1; i <= plan::capacity + 15; ++i) full.observe(i);
	assert(full.save().size() * sizeof(plan::id) == plan::max_bytes);
	assert(full.recorded() == plan::capacity);
	auto damaged = history;
	plan invalid;
	assert(!invalid.restore({}));
	for (unsigned i = 0; i < history.size(); ++i)
	{
		damaged[i] ^= 1;
		assert(!invalid.restore(damaged));
		damaged[i] ^= 1;
	}
	damaged.pop_back();
	assert(!invalid.restore(damaged));
	assert(!invalid.previous());
	using uwp_shader::predict_when_idle;
	assert(predict_when_idle(1344,1280,0,false,false,false,511,512));
	assert(!predict_when_idle(1343,1280,0,false,false,false,511,512));
	assert(!predict_when_idle(1400,1400,0,false,false,false,511,512));
	assert(!predict_when_idle(1792,1280,0,false,false,false,512,512));
	assert(!predict_when_idle(1792,1280,1,false,false,false,511,512));
	assert(!predict_when_idle(1792,1280,0,true,false,false,511,512));
	assert(!predict_when_idle(1792,1280,0,false,true,false,511,512));
	assert(!predict_when_idle(1792,1280,0,false,false,true,511,512));

	uwp_rsx::blit_batch blits;
	blits.begin("OTHER", true);
	assert(!blits.record(2048, 1024, 4, true));
	assert(!blits.record(2048, 1024, 4, false));
	assert(blits.record(1, 1, 4, true));
	blits.submitted();
	assert(!blits.record(4096, 1024, 4, true));
	blits.next_frame();
	assert(blits.record(4096, 1024, 4, true));
	blits.begin("OTHER", false);
	assert(!blits.record(4096, 1024, 4, true));
	std::puts("Synthetic 671 preloads + 200 publications, 423 retired at 1203 MiB free, 200/200 upcoming states retained vs 0/200 in adverse age order");
}
