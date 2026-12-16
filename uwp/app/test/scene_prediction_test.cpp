#include "uwp_scene_prediction.h"
#include "uwp_shader_cache.h"
#include "uwp_rsx_transfer.h"
#include <cassert>
#include <cstdio>
#include <memory>

using plan = uwp_shader::scene_plan;
int main()
{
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
	assert(playback.pending() && playback.rank(3) == 64 && playback.rank(67) == 0);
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
	std::puts("Modeled 622 resident pipelines, 174 retired, 64/64 upcoming states retained vs 0/64 in adverse age order");
}
