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
	assert(!grace.defer(2, 8'001, 5'333, 49'999));
	assert(grace.defer(6, 8'001, 5'333, 50'000));
	assert(grace.defer(6, 9'000, 5'333, 80'000));
	auto arrived = grace.finish(3);
	assert(arrived.attempted && arrived.recovered);
	assert(grace.defer(3, 13'331, 5'333, 80'000));
	assert(!grace.defer(3, 13'332, 5'333, 80'000));
	auto missed = grace.finish(0);
	assert(missed.attempted && !missed.recovered);
	assert(!grace.defer(3, 6'000, 5'333, 80'000));
	assert(!grace.finish(3).attempted);
	reserve r;
	r.restart(100'000, 91'000, true);
	assert(r.update(1, 90'000, 98'999, 1.f) == 1.f && r.target == 100'000);
	float rate = r.update(2, 0, 99'000, 1.f);
	assert(r.target == 150'000 && rate == 0.99f && r.update(50, 0, 99'000, rate) == rate);
	for (unsigned i = 1; i < 80; ++i)
	{
		const float next = r.update(2 + 5333 * i, i < 30 ? 0 : 150'000, 99'000, rate);
		assert(next >= .88f && next <= 1.f && std::abs(next - rate) <= .01001f);
		rate = next;
	}
	assert(rate == 1.f);
	r.restart(100'000, 110'000, false);
	assert(r.target == 150'000);
	r.restart(100'000, 110'000, true);
	assert(r.target == 100'000);
	r.restart(200'000, 0, true);
	r.update(1, 0, 20'000, 1.f);
	assert(r.target == 200'000);
}
