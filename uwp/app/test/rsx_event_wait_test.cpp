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
