#include "uwp_graphics.h"
#include "uwp_rsx_transfer.h"

#include <array>
#include <cassert>
#include <thread>

int main()
{
	using namespace uwp_rsx;
	static_assert(display_path(0, true, true) == 1);
	static_assert(display_path(0, false, true) == 2);
	static_assert(display_path(0, true, false) == 3);
	static_assert(display_path(0, false, false) == 3);
	static_assert(display_path(3, true, true) == 3);
	static_assert(display_path(1, false, false) == 3);
	static_assert(display_path(2, true, true) == 2);

	dma_timing first{}, other{};
	uwp_graphics::frame frame{};
	constexpr int timeout = 2;
	unsigned calls = 0, reports = 0;
	std::uint64_t now = 0;
	auto clock = [&] { return now; };
	auto report = [&](unsigned n, int status)
	{
		++reports;
		assert(n == calls && status == (n == 2 ? 0 : timeout));
		now += 1'000; // Exclude retry logging from measured waits.
	};
	const auto result = timed_dma(timeout, [&]
	{
		now += ++calls == 1 ? 2'000'000 : 1'604'321;
		return calls == 1 ? timeout : 0;
	}, report, clock, &first.event);
	assert(!result && reports == 2 && calls == 2);
	first.event.record(17, 1);
	first.submit.record(20, 1);
	other.collect(frame);
	assert(!frame.dma_event_attempts && !frame.dma_submit_attempts);
	first.collect(frame);
	assert(frame.dma_event_us == 3'604'321 && frame.dma_event_attempts == 2);
	assert(frame.dma_submit_us == 20 && frame.dma_submit_attempts == 1);
	first.collect(frame);
	assert(!frame.dma_event_us && !frame.dma_event_attempts);
	assert(!frame.dma_submit_us && !frame.dma_submit_attempts);

	const auto count = [&](unsigned, int) { ++reports; };
	reports = 0;
	assert(timed_dma(timeout, [&] { now += 2'000'000; return timeout; }, count, clock, &first.submit) == timeout);
	assert(reports == dma_attempts);
	assert(timed_dma(timeout, [&] { now -= 1; return -1; }, count, clock, &first.event) == -1);
	assert(reports == dma_attempts + 1);
	first.collect(frame);
	assert(frame.dma_submit_us == 2'000'000 * dma_attempts && frame.dma_submit_attempts == dma_attempts);
	assert(!frame.dma_event_us && frame.dma_event_attempts == 1);
	assert(!timed_dma(timeout, [&] { now += std::uint64_t{UINT32_MAX} + 3; return 0; }, count, clock, &first.submit));
	assert(!timed_dma(timeout, [] { return 0; }, count, clock, nullptr));
	first.collect(frame);
	assert(frame.dma_submit_us == UINT32_MAX && frame.dma_submit_attempts == 1);
	assert(!frame.dma_event_attempts);

	// A concurrent frame drain must see the duration and attempts from
	// the same transfer. No session shares the producer's peak.
	std::array<std::thread, dma_attempts> producers;
	for (unsigned i = 0; i < dma_attempts; ++i)
		producers[i] = std::thread([&, i]
		{
			for (unsigned n = 1; n <= 10'000; ++n)
				first.submit.record(n * 10 + i + 1, i + 1);
		});
	unsigned max_wait = 0;
	auto drain = [&]
	{
		first.collect(frame);
		assert(frame.dma_submit_us % 10 == frame.dma_submit_attempts);
		assert(frame.dma_submit_attempts <= dma_attempts);
		if (frame.dma_submit_us > max_wait) max_wait = frame.dma_submit_us;
	};
	for (unsigned i = 0; i < 10'000; ++i) drain();
	for (auto& producer : producers) producer.join();
	drain();
	assert(max_wait == 100'000 + dma_attempts);
}
