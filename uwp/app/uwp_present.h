#pragma once

#include "uwp_gameplay.h"
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace uwp_present
{
	struct frame
	{
		std::uint32_t image, width, height;
		uwp_gameplay::submission source{};
	};

	// Single producer (RSX) and one outstanding readback. The producer keeps
	// ownership of the image until finish returns. No queue of stale frames.
	template <typename Result>
	class worker
	{
		std::mutex mutex;
		std::condition_variable changed;
		std::thread copier;
		frame pending{};
		Result result{};
		bool active = false, stopping = false;

	public:
		// The callback is bound once for the lifetime of the swapchain.
		template <typename Copy>
		explicit worker(Copy copy)
		{
			copier = std::thread([this, copy]
			{
				std::unique_lock lock(mutex);
				for (;;)
				{
					changed.wait(lock, [&] { return active || stopping; });
					if (!active) return;
					const frame job = pending;
					lock.unlock();
					const auto status = copy(job);
					lock.lock();
					result = status;
					active = false;
					changed.notify_one();
				}
			});
		}

		~worker()
		{
			{
				std::lock_guard lock(mutex);
				stopping = true;
			}
			changed.notify_one();
			copier.join();
		}

		// Call finish before posting another image or destroying its resources.
		void submit(frame job)
		{
			std::unique_lock lock(mutex);
			changed.wait(lock, [&] { return !active; });
			pending = job;
			active = true;
			lock.unlock();
			changed.notify_one();
		}

		Result finish()
		{
			std::unique_lock lock(mutex);
			changed.wait(lock, [&] { return !active; });
			return result;
		}
	};

	// A timeout or device failure must never expose partially written pixels.
	template <typename Wait, typename Copy>
	auto readback(Wait wait, Copy copy)
	{
		const auto status = wait();
		if (status == 0) copy();
		return status;
	}
}
