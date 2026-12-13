#include "uwp_pacing.h"
#include <cassert>
#include <thread>

// Model an idle FIFO with a report due just after a service pass. Only
// simulate polling opportunities, never present these as Xbox frame times.
static unsigned service_delay(unsigned sleep_us, unsigned ready_us, bool responsive)
{
	uwp_pacing::idle_policy policy;
	unsigned cycles = 0;
	for (unsigned now = 0; now <= 128 * sleep_us; now += sleep_us)
	{
		if ((cycles++ & 63) == 0 && now >= ready_us) return now - ready_us;
		if (responsive && policy.refresh(now, true, true)) cycles = 0;
	}
	assert(false);
	return 0;
}

int main()
{
	using namespace uwp_pacing;
	begin("BCUS98148", "LittleBigPlanet");
	assert(active);
	begin("BCUS98245", "LittleBigPlanet 2");
	assert(active);
	begin("BCUS98362", "LittleBigPlanet 3");
	assert(active);
	standard = true;
	begin("BCUS98148", "LittleBigPlanet");
	assert(!active);
	standard = false;
	begin("BCUS98148", "LittleBigPlanet Karting");
	assert(!active);
	begin("", "LittleBigPlanet");
	assert(!active);

	for (unsigned tick : {200u, 500u, 1000u, 1600u, 2000u})
	{
		assert(service_delay(tick, 1, false) == 64 * tick - 1);
		for (unsigned ready = 1; ready <= 64 * tick; ready += 13)
			assert(service_delay(tick, ready, true) < tick);
	}
	idle_policy check;
	assert(!check.refresh(1, false, false));
	assert(check.refresh(1, false, true));
	assert(!check.refresh(100, false, true));
	assert(check.refresh(101, false, true));
	assert(check.refresh(102, true, false));
	assert(!check.refresh(300, false, false));
	static_assert(monitor_us(999, true, true) == 40 && monitor_us(1000, true, true) == 0);
	static_assert(!monitor_us(500, false, true) && !monitor_us(500, true, false));

	assert(!timer_slot(false, 700, 500).acquired);
	assert(!timer_slot(true, 500, 500).acquired);
	assert(!timer_slot(true, 1101, 500).acquired);
	assert(!timer_slot(true, 700, 300).acquired);
	{
		timer_slot first(true, 501, 500), second(true, 1100, 500);
		assert(first.acquired && second.acquired);
		std::thread extra([] { assert(!timer_slot(true, 800, 500).acquired); });
		extra.join();
		assert(precise_users == 2);
	}
	assert(!precise_users);
	record_read(1999);
	assert(!snapshot().longest_read);
	std::thread reader([] { record_read(21'000); });
	record_read(2'000);
	reader.join();
	work.fifo = 1234;
	const auto measured = snapshot();
	assert(measured.longest_read == 21'000 && measured.fifo == 1234);
	assert(!snapshot().longest_read && snapshot().fifo == 1234);
	record_read(UINT64_MAX);
	assert(snapshot().longest_read == UINT32_MAX);
	record_read(3000);
	begin("BCUS98148", "LittleBigPlanet");
	assert(snapshot().enabled && !snapshot().longest_read);
}
