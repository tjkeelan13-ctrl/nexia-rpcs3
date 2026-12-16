#include "rpcs3/Emu/Cell/lv2/sys_rsx_event_wait.hpp"
#include <cassert>
#include <mutex>
#include <thread>

namespace
{
	struct context
	{
		int id() const { return 42; }
		struct { int rsx_event_port; } fw;
	};
}

int main()
{
	using sys_rsx_internal::wait_for_event_space;
	using sys_rsx_internal::dedicated_blank;
	constexpr auto primary = 4ull, secondary = 8ull, blank_mask = primary | secondary | (secondary << 1);
	static_assert(dedicated_blank(true, primary, blank_mask));
	static_assert(dedicated_blank(true, secondary, blank_mask));
	static_assert(dedicated_blank(true, primary | (secondary << 1), blank_mask));
	static_assert(!dedicated_blank(false, primary, blank_mask));
	static_assert(!dedicated_blank(true, 0, blank_mask));
	static_assert(!dedicated_blank(true, 1, blank_mask));
	static_assert(!dedicated_blank(true, primary | 1, blank_mask));
	static_assert(!dedicated_blank(true, primary | (1ull << 32), blank_mask));
	sys_rsx_internal::blank_pressure pressure;
	for (unsigned i = 0; i < 512; ++i)
	{
		assert(pressure.retry_us(false) == 100);
		assert(pressure.retry_us(true) == (i < 2 ? 100u : i < 8 ? 500u : 1000u));
	}
	// A skipped sequence can make several seconds' worth of ticks due.
	// Count every event and pace only the overdue groups.
	unsigned yields = 0;
	for (unsigned i = 300; i; --i)
	{
		assert(!pressure.yield_after_tick(false, 5'000'000, 16'666));
	}
	for (unsigned i = 300; i; --i)
		yields += pressure.yield_after_tick(true, i * 16'666ull, 16'666);
	assert(yields == 73);
	assert(!pressure.yield_after_tick(true, 0, 16'666));
	assert(!pressure.yield_after_tick(true, 5'000'000, 0));
	// A short stall never starts catch-up. Returning on time discards
	// the partial burst, even when a second long stall follows.
	for (unsigned pass = 0; pass < 2; ++pass)
	{
		for (unsigned i = 0; i < 3; ++i)
			assert(!pressure.yield_after_tick(true, 8 * 16'666, 16'666));
		assert(!pressure.yield_after_tick(true, 8 * 16'666 - 1, 16'666));
	}
	// The next notification after any long wait starts with urgent retries.
	sys_rsx_internal::blank_pressure next_event;
	assert(next_event.retry_us(true) == 100 && next_event.retry_us(true) == 100);
	assert(next_event.retry_us(true) == 500);
	std::mutex mutex;
	std::unique_lock guard(mutex);
	context first{{9}}, second{{10}};
	context* live = &first;
	context* ctx = live;
	bool full = true;
	auto lock_again = [](auto& lock) { lock.lock(); return true; };
	auto find = [&](int id) { assert(id == 42 && guard.owns_lock()); return live; };

	// The consumer on another thread needs the very same mutex to free a queue slot.
	auto wait = [&]()
	{
		assert(!ctx && !guard.owns_lock());
		std::thread consumer([&]() { std::lock_guard held(mutex); full = false; });
		consumer.join();
	};
	assert(wait_for_event_space(ctx, &guard, wait, lock_again, find));
	assert(!full && ctx == &first && guard.owns_lock());

	// Losing a context or recycling its ID must not deliver an old event to a new port.
	for (context* replacement : {static_cast<context*>(nullptr), &second})
	{
		ctx = &first;
		live = &first;
		assert(!wait_for_event_space(ctx, &guard, [&]() { live = replacement; }, lock_again, find));
		assert(!ctx && guard.owns_lock());
	}

	// Aborting during reacquisition and calls with no owned lock.
	ctx = &first;
	assert(!wait_for_event_space(ctx, &guard, []() {}, [](auto&) { return false; }, find));
	assert(!ctx && !guard.owns_lock());
	ctx = &first;
	int waits = 0;
	for (auto* lock : {&guard, static_cast<decltype(guard)*>(nullptr)})
	{
		assert(wait_for_event_space(ctx, lock, [&]() { ++waits; }, lock_again, find));
		assert(!guard.owns_lock() && ctx == &first);
	}
	assert(waits == 2);
}
