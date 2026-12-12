#include "uwp_present.h"
#include "uwp_frame_timing.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <future>

int main()
{
	using namespace std::chrono_literals;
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
			}, [&] { copied.set_value(); });
		});
		worker.submit({2, 1920, 1080});
		assert(entered.get_future().wait_for(2s) == std::future_status::ready);
		assert(delivered.wait_for(0s) == std::future_status::timeout);
		signal.set_value();
		assert(delivered.wait_for(2s) == std::future_status::ready);
		assert(worker.finish() == 0);
	}

	// Exercise reuse, errors and shutdown with one job in flight.
	unsigned completed = 0, published = 0;
	for (unsigned round = 0; round < 8; ++round)
	{
		uwp_present::worker<int> worker([&](uwp_present::frame job)
		{
			assert(job.image == completed % 3);
			const int status = completed % 4 == 1 ? 2 : completed % 4 == 2 ? -4 : 0;
			++completed;
			return uwp_present::readback([&] { return status; }, [&] { ++published; });
		});
		for (unsigned i = 0; i < 256; ++i)
		{
			worker.submit({(round * 256 + i) % 3, 1280, 720});
			if (i != 255)
				assert(worker.finish() == (i % 4 == 1 ? 2 : i % 4 == 2 ? -4 : 0));
		}
	}
	assert(completed == 2048 && published == 1024);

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
