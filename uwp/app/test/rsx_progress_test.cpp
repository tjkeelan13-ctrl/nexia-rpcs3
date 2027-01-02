#include "uwp_rsx_progress.h"

#include <cassert>
#include <latch>
#include <optional>
#include <thread>

int main()
{
	namespace events = uwp_rsx_progress;
	using events::retry_scope;
	using events::stage;
	constexpr std::uint64_t blank = 2 | 1024 | 2048;
	constexpr std::uint64_t flip = 8 | 16;
	static_assert(events::classify(2 | 2048, blank, flip) == 1);
	static_assert(events::classify(16, blank, flip) == 2);
	static_assert(events::classify(1ull << 63, blank, flip) == 4);
	static_assert(events::classify(1024 | 8 | 32, blank, flip) == 7);

	events::delivered();
	{
		retry_scope blocked(10, 1);
		assert(events::read(9).age_ms == 0);
		assert(events::read(UINT64_MAX).age_ms == UINT32_MAX);
		blocked.mark(stage::port_send);
		assert(events::read(11).stages == 8);
		blocked.again();
		auto first = events::read(14);
		assert(first.active == 1 && first.retries == 2 && first.sent == 1);
		assert(first.age_ms == 4 && first.kinds == 1 && first.stages == 1);

		// Two other producers can enter and leave without overwriting the
		// older retry, even if one reports exactly the same event class.
		blocked.mark(stage::check_state);
		std::latch ready(2), finish(1);
		auto produce = [&](unsigned kind)
		{
			retry_scope extra(20, kind);
			extra.mark(stage::relock);
			ready.count_down();
			finish.wait();
		};
		std::thread one(produce, 2), two(produce, 1);
		ready.wait();
		auto during = events::read(30);
		assert(during.active == 3 && during.retries == 4 && during.age_ms == 20);
		assert(during.kinds == 3 && during.stages == 6);
		finish.count_down();
		one.join();
		two.join();
		auto after = events::read(40);
		assert(after.active == 1 && after.kinds == 1 && after.stages == 4 && after.age_ms == 30);
		// Early return or cancellation must not count as a successful send.
	}
	auto idle = events::read(50);
	assert(idle.active == 0 && idle.kinds == 0 && idle.stages == 0 && idle.age_ms == 0);
	assert(idle.retries == 4 && idle.sent == 1);

	// Track overflow in the count without clobbering another producer.
	{
		std::array<std::optional<retry_scope>, 66> all;
		for (auto& waiter : all)
			waiter.emplace(0, 4);
		all.back()->mark(stage::port_send);
		all.back()->again();
		auto full = events::read(20);
		assert(full.active == 66 && full.retries == 71 && full.kinds == 4 && full.age_ms == 20);
		all.front().reset();
		all.front().emplace(20, 1);
		assert(events::read(20).kinds == 5);
	}
	assert(events::read(60).active == 0);
}
