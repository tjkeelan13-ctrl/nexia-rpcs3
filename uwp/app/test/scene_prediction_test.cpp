#include "uwp_scene_prediction.h"
#include "uwp_shader_cache.h"
#include "uwp_rsx_transfer.h"
#include "uwp_graphics.h"
#include <cassert>
#include <cstdio>
#include <memory>

using plan = uwp_shader::scene_plan;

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

int main()
{
	test_preload();
	test_revisit();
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
