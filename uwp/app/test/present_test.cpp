#include "uwp_present.h"
#include "uwp_gpu_submit.h"
#include "uwp_shell_recovery.h"
#include "uwp_frame_timing.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <future>
#include <thread>

static void test_shell_recovery()
{
	using namespace uwp_shell_recovery;
	static_assert(probe::allowed(5, true, true, false, true));
	static_assert(probe::allowed(6, true, true, false, true));
	static_assert(!probe::allowed(4, true, true, false, true));
	static_assert(!probe::allowed(5, false, true, false, true));
	static_assert(!probe::allowed(5, true, false, false, true));
	static_assert(!probe::allowed(6, true, true, true, true));
	static_assert(!probe::allowed(6, true, true, false, false));
	static_assert(probe::memory_ok(true, true, 4, 0x07d4002cu));
	static_assert(!probe::memory_ok(true, false, 4, 0x07d4002cu));
	static_assert(!probe::memory_ok(true, true, 3, 0x07d4002cu));
	static_assert(!probe::memory_ok(true, true, 4, 0x07d3002cu));
	static_assert(!probe::memory_ok(true, true, 4, 0u));

	constexpr session game{3, 0, 4};
	probe lost{game, 200};
	assert(lost.check({renderer::original, 4, 203, 0, true}, 100) == decision::observe);
	assert(lost.check({renderer::original, 4, 204, 1, true}, 1499) == decision::replace);
	assert(lost.check({renderer::original, 4, 204, 0, true}, 1500) == decision::reject);
	assert(lost.check({renderer::original, 4, 205, 0, false}, 200) == decision::reject);
	assert(lost.check({renderer::original, 5, 209, 0, true}, 100) == decision::reject);
	assert(lost.check({renderer::original, 4, 1, 0, true}, 100) == decision::reject);
	assert(lost.check({renderer::original, 4, 209, 0, true, true}, 100) == decision::reject);
	for (unsigned code : {2u, 3u, 5u})
		assert(lost.check({renderer::original, 4, 204, code, true}, 100) == decision::reject);

	// MK9 recorded VK_ERROR_DEVICE_LOST and DXGI_ERROR_DEVICE_REMOVED.
	// Present can fail first, between the callbacks, or after RSX resumed.
	// Never count old frames or clear the sticky VK result in any ordering.
	for (int ordering = 0; ordering < 4; ++ordering)
	{
		probe both{game, 200};
		replacement core;
		core.resumed(); // An unrelated replacement is not a loss.
		assert(core.state == renderer::original);
		if (ordering == 0)
			assert(both.check({core.state, 4, 201, 0, true}, 4) == decision::observe);
		if (ordering <= 1)
			assert(both.check({core.state, 4, 207, 4, true, false, true}, 8) == decision::observe);
		core.lost();
		assert(core.state == renderer::rebuilding);
		if (ordering <= 2)
		{
			assert(both.check({core.state, 5, 212, 4, true, true, true}, 3000) == decision::observe);
			assert(both.check({core.state, 5, 212, 4, true, false, true}, 3800) == decision::observe);
		}
		core.resumed();
		const unsigned start = ordering == 3 ? 0u : 4000u;
		assert(core.state == renderer::ready);
		assert(both.check({core.state, 5, 212, 4, true, false, true}, start) == decision::observe);
		assert(both.check({core.state, 5, 215, 4, true, false, true}, start + 500) == decision::observe);
		const sample live{core.state, 5, 216, 4, true, false, true};
		assert(!live.presentable(game) && live.presentable(both.target));
		assert(both.check(live, start + 1499) == decision::replace);
		assert(both.check(live, start + 1500) == decision::reject);
		assert(both.check({core.state, 6, 216, 4, true, false, true}, start + 1000) == decision::reject);
		core.lost();
		core.resumed();
		assert(core.state == renderer::repeated);
		assert(both.check({core.state, 5, 216, 4, true}, start + 1100) == decision::reject);
	}
	assert(lost.check({renderer::original, 4, 212, 4, true}, 1500) == decision::reject);
	assert(lost.check({renderer::rebuilding, 5, 212, 4, true, true}, 15000) == decision::observe);
	assert(lost.check({renderer::rebuilding, 5, 212, 4, true, true}, 30000) == decision::reject);
	assert(lost.check({renderer::rebuilding, 5, 212, 4, false, true}, 3000) == decision::reject);
	assert(lost.check({renderer::ready, 5, 212, 4, true}, 29998) == decision::observe);
	assert(lost.check({renderer::ready, 5, 216, 4, true}, 30000) == decision::reject);

	// The .33 failure occurred on a fence completion after 17,563 frames.
	static_assert(replacement::eligible(5, renderer::rebuilding, 17563, 4, 0x07d4027e, true));
	static_assert(!replacement::eligible(5, renderer::original, 17563, 4, 0x07d4027e, true));
	static_assert(!replacement::eligible(5, renderer::rebuilding, 0, 4, 0x07d4027e, true));
	static_assert(!replacement::eligible(5, renderer::rebuilding, 17563, 4, 0x07cc027e, true));
	static_assert(!replacement::eligible(2, renderer::rebuilding, 17563, 4, 0x07d4027e, true));
	replacement adapter;
	unsigned waits{}, refreshes{};
	auto active = [] { return true; };
	auto wait = [&] { ++waits; };
	auto refresh = [&] { return ++refreshes == 1; };
	adapter.rediscover(-2, active, wait, refresh);
	assert(!waits && !refreshes && adapter.discovery == 1);
	adapter.rediscover(0, [&] { return waits < 3; }, wait, refresh);
	assert(waits == 3 && !refreshes);
	adapter.rediscover(0, active, wait, refresh);
	assert(waits == 53 && refreshes == 1 && adapter.discovery == 3);
	adapter.rediscover(-3, active, wait, refresh);
	assert(waits == 103 && refreshes == 2 && adapter.discovery == 4);
	adapter.reset();
	assert(!adapter.discovery && !adapter.first_result);
	const sample rebuild{renderer::rebuilding, 5, 212, 4, true, true, true};
	probe long_cache{game, 200};
	assert(long_cache.check(rebuild, 0, 971) == decision::observe);
	assert(long_cache.check(rebuild, 1000, 0) == decision::observe);
	auto stalled = long_cache;
	assert(stalled.check(rebuild, 30000, 5) == decision::reject);
	for (unsigned i = 1; i <= 9; ++i)
		assert(long_cache.check(rebuild, i * 10000, i * 100) == decision::observe);
	stalled = long_cache;
	assert(stalled.check(rebuild, 120000, 900) == decision::reject);
	auto busy = long_cache;
	for (unsigned i = 10; i < 15; ++i)
		assert(busy.check(rebuild, i * 10000, i * 100) == decision::observe);
	assert(busy.check(rebuild, 150000, 1500) == decision::reject);
	assert(long_cache.check({renderer::ready, 5, 212, 4, true}, 91000) == decision::observe);
	assert(long_cache.check({renderer::ready, 5, 216, 4, true}, 91500) == decision::replace);

	handoff ui;
	assert(!ui.claim());
	ui.request({3, 0, 9});
	assert(ui.claim() && ui.target.epoch == 9 && !ui.claim());
	ui.complete(false);
	assert(ui.poll(false) == phase::failed);
	ui.request({3, 0, 10});
	assert(ui.poll(true) == phase::failed && !ui.claim());
	ui.request({3, 0, 11});
	assert(ui.claim() && ui.poll(true) == phase::failed);
	ui.complete(true); // UI raced the timeout. The display must not resume.
	assert(ui.poll(false) == phase::failed);

	// The panel replacement must be visible to the display before
	// it can use the new chain. No concurrent ownership of resources.
	unsigned resource = 1;
	ui.request({3, 0, 12});
	std::thread tick([&]
	{
		assert(ui.claim() && ui.target.epoch == 12 && resource == 1);
		resource = 2;
		ui.complete(true);
	});
	while (ui.poll(false) != phase::ready) std::this_thread::yield();
	assert(resource == 2 && !ui.claim());
	tick.join();
}

int main()
{
	test_shell_recovery();
	// Only the LBP2 frame/resize group bypasses a healthy offloader.
	// The existing fault-mode fallback takes priority for every title.
	static_assert(!uwp_vk::submit_inline(true, false, true));
	static_assert(!uwp_vk::submit_inline(true, true, false));
	static_assert(uwp_vk::submit_inline(true, true, true));
	static_assert(uwp_vk::submit_inline(false, false, false));
	static_assert(uwp_vk::submit_inline(false, true, true));

	// A timeout can arrive late. Recheck for a signal or real device
	// loss, but keep an unsignalled fence in the timeout path.
	for (int status : {0, 1, -4})
	{
		unsigned polls = 0;
		auto poll = [&] { ++polls; return status; };
		assert(uwp_vk::recheck_timeout(0, 1, 2, poll) == 0);
		assert(uwp_vk::recheck_timeout(-4, 1, 2, poll) == -4);
		assert(polls == 0);
		assert(uwp_vk::recheck_timeout(2, 1, 2, poll) == (status == 1 ? 2 : status));
		assert(polls == 1);
		unsigned slices = 0;
		assert(uwp_vk::wait_accepted(0, 1, 2, [&] { return slices ? status : 1; },
			[&] { ++slices; return 2; }) == (status == 1 ? 2 : status));
		assert(slices == uwp_vk::wait_slices);
	}
	// No live buffer may retire just because a recovery was requested.
	for (int initial : {0, 2, -2, -4})
	{
		for (int retry : {0, 2, -2, -4})
		{
			const int expected = initial == 2 ? retry : initial;
			unsigned retries = 0, recoveries = 0, drains = 0;
			const int status = uwp_vk::finish_pending(initial, 2, -4,
				[&] { ++retries; return retry; },
				[&](int result) { assert(result == expected); ++recoveries; },
				[&] { assert(recoveries == 1); ++drains; });
			assert(status == expected);
			assert(retries == (initial == 2));
			assert(recoveries == (status != 0));
			assert(drains == (status != 0 && status != -4));
		}
	}

	// A failed graphics batch must not allow a following readback submit
	// or a wait on the rejected batch's fence. Earlier submissions must
	// remain independently waitable even after an error.
	for (const int rejection : {-1, -2, -4, -13})
	{
		// A failed fence reset happens outside vkQueueSubmit. Never
		// resubmit that fence, even if another thread reports a fault.
		uwp_vk::submission_gate<int> reset_failed;
		reset_failed.reject(rejection);
		reset_failed.reject(-99);
		assert(reset_failed.issue([] { assert(false); return 0; }) == rejection);

		uwp_vk::submission_gate<int> gpu;
		unsigned issued = 0, polled = 0, blocked = 0;
		const int previous = gpu.issue([&] { ++issued; return 0; });
		const int failed = gpu.issue([&] { ++issued; return rejection; });
		assert(gpu.issue([&] { ++issued; return 0; }) == rejection && issued == 2);
		auto poll = [&] { ++polled; return 1; };
		auto wait = [&] { return ++blocked > 3 ? 0 : 2; };
		assert(uwp_vk::wait_accepted(failed, 1, 2, poll, wait) == rejection);
		assert(!polled && !blocked);
		assert(!uwp_vk::wait_accepted(previous, 1, 2, poll, wait));
		assert(blocked == 4 && polled == 128);
		uwp_vk::submission_gate<int> replacement;
		assert(!replacement.issue([&] { ++issued; return 0; }) && issued == 3);
		assert(uwp_vk::wait_accepted(0, 1, 2, [] { return 0; }, wait) == 0);
		assert(uwp_vk::wait_accepted(0, 1, 2, [=] { return rejection; }, wait) == rejection);
		assert(blocked == 4);
		assert(uwp_vk::wait_accepted(0, 1, 2, poll, [=] { return rejection; }) == rejection);
	}
	using namespace std::chrono_literals;
	// A 3.984 s readback must not submit the same image a second time.
	// Once a readback releases, normal idle refresh resumes immediately.
	static_assert(uwp_present::hold_picture(999ms, false, false));
	static_assert(!uwp_present::hold_picture(1000ms, false, true));
	static_assert(!uwp_present::hold_picture(1000ms, true, false));
	static_assert(uwp_present::hold_picture(1000ms, true, true));
	static_assert(uwp_present::hold_picture(3984ms, true, true));
	static_assert(uwp_present::hold_picture(4999ms, true, true));
	static_assert(!uwp_present::hold_picture(5000ms, true, true));
	static_assert(uwp_present::hold_picture(1000ms, true, false, true));
	static_assert(uwp_present::hold_picture(4999ms, true, false, true));
	static_assert(!uwp_present::hold_picture(1000ms, false, false, true));
	static_assert(!uwp_present::hold_picture(5000ms, true, false, true));
	static_assert(!uwp_present::hold_picture(5000ms, true, true, true));
	const auto now = [] { return std::uint64_t{123}; };
	const auto ignore = [](unsigned) {};
	// The first image must arrive on its own, only after its fence. Simulate a
	// busy GPU while the producer proceeds, then end with no subsequent frame.
	std::promise<void> entered, signal, copied;
	auto ready = signal.get_future();
	auto delivered = copied.get_future();
	{
		uwp_present::worker<int> worker([&](uwp_present::frame job)
		{
			assert(job.image == 2 && job.width == 1920 && job.height == 1080);
			return uwp_present::readback([&]
			{
				entered.set_value();
				ready.wait();
				return 0;
			}, [&] { assert(uwp_present::pending_readbacks == 1); copied.set_value(); });
		});
		assert(!worker.submit({2, 1920, 1080}, true, ignore, now));
		assert(entered.get_future().wait_for(2s) == std::future_status::ready);
		assert(uwp_present::pending_readbacks == 1);
		assert(delivered.wait_for(0s) == std::future_status::timeout);
		signal.set_value();
		assert(delivered.wait_for(2s) == std::future_status::ready);
		assert(worker.finish() == 0);
		assert(!uwp_present::pending_readbacks);
	}

	// Recording the next frame must not require the first fence to signal.
	// The third handoff has to wait for a free slot. A single copier must
	// preserve image order and only return fully copied images to the RSX.
	for (const bool overlap : {false, true})
	{
		std::promise<void> started, release, posting;
		auto gate = release.get_future();
		std::atomic<unsigned> delivered_count{};
		unsigned recycled = 0;
		uwp_present::worker<int> worker([&](uwp_present::frame job)
		{
			assert(job.image == delivered_count && job.source.time == 100 + job.image);
			if (job.image == 0)
			{
				assert(!job.source.graphics.queued);
				started.set_value();
				gate.wait();
			}
			if (job.image == 1) assert(job.source.graphics.queued == overlap);
			++delivered_count;
			return 0;
		});
		auto recycle = [&](unsigned i)
		{
			assert(i == recycled && i < delivered_count);
			++recycled;
		};
		assert(!worker.submit({0, 1280, 720, {100}}, overlap, recycle, now));
		assert(started.get_future().wait_for(2s) == std::future_status::ready);
		if (overlap) assert(!worker.submit({1, 1280, 720, {101}}, true, recycle, now));
		auto blocked = std::async(std::launch::async, [&]
		{
			posting.set_value();
			return worker.submit({overlap ? 2u : 1u, 1280, 720, {overlap ? 102u : 101u}}, overlap, recycle, now);
		});
		posting.get_future().wait();
		assert(blocked.wait_for(5ms) == std::future_status::timeout);
		release.set_value();
		assert(!blocked.get() && recycled >= 1);
		assert(!worker.finish() && delivered_count == (overlap ? 3u : 2u));
	}

	// A transient timeout must keep the image quarantined until its fence
	// signals; do not poison the worker or reorder later frames.
	{
		unsigned calls = 0, copied = 0;
		uwp_present::worker<int> worker([&](uwp_present::frame job)
		{
			assert(job.image == copied);
			return uwp_present::readback([&]
			{
				return uwp_present::wait_for_readback([&]
				{
					assert(copied == job.image);
					++calls;
					return job.image == 0 && calls < 3 ? 2 : 0;
				}, 2);
			}, [&] { ++copied; });
		});
		assert(!worker.submit({0, 1280, 720}, true, ignore, now));
		assert(!worker.submit({1, 1280, 720}, true, ignore, now));
		assert(worker.finish() == 0 && calls == 4 && copied == 2);
	}
	// A genuinely stuck fence has a finite budget and a device error is
	// propagated immediately; neither case may expose unfinished pixels.
	for (const int failure : {2, -4})
	{
		unsigned calls = 0;
		const auto status = uwp_present::readback([&]
		{
			return uwp_present::wait_for_readback([&] { ++calls; return failure; }, 2);
		}, [] { assert(false); });
		assert(status == failure);
		assert(!uwp_present::pending_readbacks);
		assert(calls == (failure == 2 ? uwp_present::readback_wait_attempts : 1u));
	}
	// A device error after an initial timeout must not be retried.
	{
		unsigned calls = 0;
		assert(uwp_present::wait_for_readback([&] { return ++calls == 1 ? 2 : -4; }, 2) == -4);
		assert(calls == 2);
	}

	// Failure in the first job must stop the second from publishing,
	// wake blocked producers and keep both images quarantined.
	for (int failure : {2, -4})
	{
		std::promise<void> release;
		auto gate = release.get_future();
		unsigned attempts = 0;
		uwp_present::worker<int> worker([&](uwp_present::frame job)
		{
			assert(job.image == 0);
			++attempts;
			gate.wait();
			return uwp_present::readback([&]{ return failure; }, []{ assert(false); });
		});
		auto forbidden = [](unsigned){ assert(false); };
		assert(!worker.submit({0, 1280, 720}, true, forbidden, now));
		assert(!worker.submit({1, 1280, 720}, true, forbidden, now));
		release.set_value();
		assert(worker.submit({2, 1280, 720}, true, forbidden, now) == failure);
		assert(worker.finish() == failure && attempts == 1);
	}

	// Check wraparound, mode changes and shutdown draining both slots.
	unsigned completed = 0;
	for (unsigned round = 0; round < 8; ++round)
	{
		unsigned recycled = completed;
		uwp_present::worker<int> worker([&](uwp_present::frame job)
		{
			assert(job.image == completed % 3);
			++completed;
			return 0;
		});
		for (unsigned i = 0; i < 256; ++i)
		{
			assert(!worker.submit({(round * 256 + i) % 3, 1280, 720}, i % 7 != 0,
				[&](unsigned index) { assert(index == recycled % 3); ++recycled; }, now));
		}
	}
	assert(completed == 2048);

	uwp_timing::meter meter;
	meter.frame(1);
	// Separate maxima for the wait and copy must not be attributed to the worst gap.
	meter.frame(551'901, 0, 0, 32'000, 1'440);
	for (unsigned i = 1; i <= 90; ++i)
		meter.frame(551'901 + i * 50'000, 0, 0, 40'000, 2'000);
	assert(meter.recent.slow == 1 && meter.recent.longest == 551'900);
	assert(meter.recent.fence_us == 32'000 && meter.recent.copy_us == 1'440);
	meter.gap();
	meter.frame(50'000'000, 1, 2, 30'000, 1'000);
	assert(meter.current.count == 1 && meter.current.longest == 50'000 && meter.current.fence_us == 40'000);
}
