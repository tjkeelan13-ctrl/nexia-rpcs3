#pragma once

#include "uwp_gameplay.h"
#include "uwp_rsx_transfer.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace uwp_present
{
	// A wait can cross timeout slices. Cover the whole readback through
	// publication so the shell never mistakes a retry for a new idle frame.
	inline std::atomic<unsigned> pending_readbacks{};

	// Only consulted for a previously presented serial. While its
	// replacement is underway, keep the compositor's copy instead of
	// uploading stale pixels into the same busy adapter. A safety refresh
	// still probes Present for device loss if the readback stops progressing.
	// A burst of effect compilation can also hold up the next frame
	// *before* it reaches readback. Only defer a duplicate image, and
	// retain the same five-second device-health probe in both cases.
	inline constexpr bool hold_picture(std::chrono::steady_clock::duration age, bool playing, bool pending,
		bool compiling_effect = false)
	{
		return age < std::chrono::seconds(1) ||
			(playing && (pending || compiling_effect) && age < std::chrono::seconds(5));
	}

	struct frame
	{
		std::uint32_t image, width, height;
		uwp_gameplay::submission source{};
	};

	// Three swapchain images, at most two ordered readbacks. The RSX thread
	// alone releases images. The worker can read one while another waits
	// behind it, leaving the third available for recording immediately.
	template <typename Result>
	class worker
	{
		std::mutex mutex;
		std::condition_variable changed;
		std::thread copier;
		std::array<frame, 2> jobs{};
		unsigned head{}, count{}, complete{};
		Result failure{};
		bool stopping = false;

	public:
		template <typename Copy>
		explicit worker(Copy copy)
		{
			copier = std::thread([this, copy]
			{
				std::unique_lock lock(mutex);
				for (;;)
				{
					changed.wait(lock, [&] { return complete < count || stopping; });
					if (complete == count) return;
					const frame job = jobs[(head + complete) % jobs.size()];
					lock.unlock();
					const auto status = copy(job);
					lock.lock();
					if (status != Result{})
					{
						// Quarantine this image and any later job until the
						// renderer drains and recreates the swapchain.
						failure = status;
						changed.notify_all();
						return;
					}
					++complete;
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
			changed.notify_all();
			copier.join();
		}

		template<typename Release, typename Clock>
		Result submit(frame job, bool allow_overlap, Release recycle, Clock now)
		{
			const auto start = now();
			std::unique_lock lock(mutex);
			const unsigned limit = allow_overlap ? 2 : 1;
			changed.wait(lock, [&] { return failure != Result{} || count - complete < limit; });
			if (failure != Result{}) return failure;
			while (complete)
			{
				recycle(jobs[head].image);
				head = (head + 1) % jobs.size();
				--complete;
				--count;
			}
			job.source.graphics.queued = count != 0;
			job.source.graphics.handoff_us = now() - start;
			jobs[(head + count) % jobs.size()] = job;
			++count;
			lock.unlock();
			changed.notify_one();
			return {};
		}

		Result finish()
		{
			std::unique_lock lock(mutex);
			changed.wait(lock, [&] { return failure != Result{} || complete == count; });
			return failure;
		}
	};

	// A readback queued behind heavy GPU work can take longer than one fence wait.
	// Retry only a timeout (not device loss or another error), without releasing
	// the image or copying pixels. Keep the total wait bounded to five slices.
	inline constexpr unsigned readback_wait_attempts = 5;
	template <typename Wait, typename Result>
	auto wait_for_readback(Wait wait, Result timeout)
	{
		for (unsigned attempt = 1; ; ++attempt)
		{
			const auto status = wait();
			if (status != timeout || attempt == readback_wait_attempts)
				return status;
		}
	}

	// A timeout or device failure must never expose partially written pixels.
	template <typename Wait, typename Copy>
	auto readback(Wait wait, Copy copy)
	{
		uwp_rsx::activity busy(pending_readbacks);
		const auto status = wait();
		if (status == 0) copy();
		return status;
	}
}
