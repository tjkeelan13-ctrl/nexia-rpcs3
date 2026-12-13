#include "uwp_recovery.h"
#include <cassert>
int main()
{
	using namespace uwp_recovery;
	static_assert(parse("bad") == mode::lbp && parse("Off") == mode::off && parse(label(mode::all)) == mode::all);
	for (const char* title : {"LittleBigPlanet™", "LittleBigPlanet 2", "LittleBigPlanet™3", "LittleBigPlanet Game of the Year Edition"})
		assert(enabled(mode::lbp, "BCUS98148", title, true, false, 100'000));
	assert(!enabled(mode::lbp, "BCUS98148", "LittleBigPlanet Karting", true, false, 100'000));
	assert(!enabled(mode::off, "BCUS98148", "LittleBigPlanet", true, false, 100'000));
	assert(!enabled(mode::all, "BCUS98148", "Other", false, false, 100'000));
	assert(!enabled(mode::all, "BCUS98148", "Other", true, true, 100'000));
	assert(!enabled(mode::all, "BCUS98148", "Other", true, false, 50'000));
	assert(enabled(mode::all, "BCUS98148", "Other", true, false, 75'000));
	assert(!enabled(mode::all, "", "XMB", true, false, 100'000));
	static_assert(after_mix(1, 2) == 1 && after_mix(2, 2) == 1 && after_mix(1, 1) == 0 && after_mix(0, 0) == 0);
	stream_grace grace;
	assert(!grace.defer(2, 6'000, 5'333, 100'000));
	grace.finish(3);
	// A speech channel can be late even with the same number of quiet
	// ports as before. Never wait for the third, consistently unused port.
	assert(!grace.defer(4, 6'000, 5'333, 100'000));
	assert(!grace.defer(2, 5'333, 5'333, 49'999));
	assert(grace.defer(6, 5'333, 5'333, 50'000));
	assert(grace.defer(6, 6'000, 5'333, 80'000));
	auto arrived = grace.finish(3);
	assert(arrived.attempted && arrived.recovered);
	assert(grace.defer(3, 6'332, 5'333, 80'000));
	assert(!grace.defer(3, 6'333, 5'333, 80'000));
	auto missed = grace.finish(0);
	assert(missed.attempted && !missed.recovered);
	assert(!grace.defer(3, 6'000, 5'333, 80'000));
	assert(!grace.finish(3).attempted);
	for (unsigned i = 1; i < 32; ++i)
	{
		assert(!grace.defer(3, 5'333, 5'333, 80'000));
		grace.finish(3);
	}
	assert(grace.defer(3, 5'333, 5'333, 80'000));
	for (unsigned i = 0; i < 8; ++i)
	{
		grace.finish(0);
		assert(grace.bridge(80'000, 5'333));
	}
	grace.finish(1);
	assert(!grace.bridge(55'332, 5'333));
	assert(!grace.bridge(100'000, 5'333));
	grace.finish(1);
	assert(grace.bridge(55'333, 5'333));
	grace.finish(1);
	for (unsigned i = 0; i < 21; ++i)
	{
		grace.finish(0);
		assert(grace.bridge(150'000 - 5333 * i, 5333) == (i < 18));
	}
	assert(grace.cooldown > 32);
	grace.finish(3);
	assert(!grace.defer(4, 5333, 5333, 120'000, true));
	assert(!grace.defer(1, 5333, 5333, 70'332, true));
	assert(grace.defer(1, 7998, 5333, 120'000, true));
	assert(grace.defer(1, 7999, 5333, 120'000, true));
	assert(grace.defer(1, 26664, 5333, 100'000, true));
	assert(!grace.defer(1, 26665, 5333, 100'000, true));
	auto late_voice = grace.finish(3);
	assert(late_voice.rescued && late_voice.extended && late_voice.returned);
	assert(late_voice.extension == 26664 - 5333);
	assert(!grace.defer(3, 8000, 5333, 120'000, true, true));
	for (unsigned i = 0; i < 16; ++i) grace.finish(3);
	assert(grace.defer(3, 10665, 5333, 120'000, true, true));
	assert(grace.defer(3, 47996, 5333, 80'000, true, true));
	assert(!grace.defer(3, 47997, 5333, 80'000, true, true));
	assert(!grace.finish(0).rescued);
	for (bool pressure : {false, true})
	{
		stream_grace g;
		g.finish(3);
		assert(!g.defer(1, 5333, 5333, 150'000, true, false, pressure ? 0 : 1, pressure));
		assert(g.finish(2).advanced);
	}
	{
		stream_grace g;
		g.finish(3);
		assert(g.defer(1, 5333, 5333, 130'000, true, false, 2));
		assert(g.defer(1, 8500, 5333, 120'000, false));
		assert(g.defer(1, 11165, 5333, 120'000, true));
		assert(!g.defer(1, 11166, 5333, 120'000, true));
		const auto result = g.finish(2);
		assert(result.extended && !result.returned && !result.recovered);
		assert(!g.defer(1, 5333, 5333, 120'000, true));
		g = {};
		g.finish(3);
		assert(g.defer(3, 5333, 5333, 71'000, true, true));
		assert(!g.defer(3, 17000, 5333, 60'332, true, true));
	}

	block_clock refill;
	for (unsigned i = 0; i < 32; ++i) refill.borrowed(5333, true);
	assert(refill.skipped == 5333 * 18);
	assert(refill.period(1000, 5333, 80'000, 150'000, false) == 5333);
	assert(refill.ready_period(5333, 80'000, 150'000) == 4445);
	assert(refill.ready_period(5333, 130'000, 150'000) == 5333);
	refill.accept(4445);
	assert(refill.skipped == 5333 * 18 - 888);
	refill.borrowed(5333, false);
	assert(!refill.skipped);
	refill.borrowed(5333, true);
	refill.period(5445, 5333, 140'000, 150'000);
	assert(!refill.skipped);

	block_clock mixer;
	assert(mixer.period(1, 5333, 100'000, 100'000) == 5333);
	assert(mixer.period(1, 5333, 0, 100'000) == 5333); // polling tags
	assert(mixer.period(5434, 5333, 100'000, 100'000) == 5233);
	assert(mixer.period(300'000, 5333, 0, 100'000) == 4445);
	assert(mixer.debt == 95'994 - 622);
	const auto debt = mixer.debt;
	assert(mixer.ready_period(5333, 75'000, 100'000) == 4445);
	assert(mixer.ready_period(5333, 30'000, 100'000) == 3557);
	assert(mixer.ready_period(5333, 31'000, 100'000) == 3557);
	assert(mixer.debt == debt && mixer.due == 304'445);
	mixer.accept(3557);
	assert(mixer.debt == debt - 888 && mixer.due == 303'557);
	mixer.accept(3557);
	assert(mixer.debt == debt - 888);
	assert(mixer.period(304'445, 5333, 10'000, 100'000) == 4445);
	assert(mixer.period(308'890, 5333, 10'000, 100'000, false) == 5333);
	assert(!mixer.debt && !mixer.recovery_step);
	assert(mixer.ready_period(5333, 0, 100'000) == 5333);
	assert(mixer.period(314'223, 5333, 200'000, 100'000) == 6399);
	reserve r;
	r.restart(100'000, 91'000, true);
	assert(r.update(1, 90'000, 98'999, 1.f) == 1.f && r.target == 100'000);
	float rate = r.update(5001, 0, 99'000, 1.f);
	assert(r.target == 150'000 && rate == 0.98f && r.update(5050, 0, 99'000, rate) == rate);
	for (unsigned i = 1; i < 80; ++i)
	{
		const float next = r.update(5001 + 5333 * i, i < 30 ? 0 : 150'000, 99'000, rate);
		assert(next >= .88f && next <= 1.f && next - rate <= .01001f && rate - next <= .02001f);
		rate = next;
	}
	assert(rate == 1.f);
	r.restart(100'000, 110'000, false);
	assert(r.target == 150'000);
	r.restart(100'000, 110'000, true);
	assert(r.target == 100'000);
	for (unsigned i = 0; i < 80; ++i)
		assert(r.update(1 + 5333 * i, i % 2 ? 77'000 : 100'000, 110'000, 1.f) == 1.f);
	r.update(500'000, 90'000, 110'000, 1.f, 29'999);
	assert(r.target == 100'000);
	r.update(530'000, 60'000, 110'000, 1.f, 30'000);
	assert(r.target == 150'000);
	r.restart(200'000, 0, true);
	r.update(1, 0, 20'000, 1.f);
	assert(r.target == 200'000);
}
