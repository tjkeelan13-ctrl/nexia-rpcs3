#pragma once

#include "uwp_lbp_online.h"
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace uwp_pacing
{
	using us = std::uint64_t;
	using word = std::uint32_t;
	inline std::atomic<bool> standard{}, active{};
	inline std::atomic<word> read_peak{};

	inline void begin(std::string_view id, std::string_view title)
	{
		read_peak = 0;
		active = !standard.load() && uwp_lbp::supported(id, title);
	}

	// The renderer can complete the flip (and clear the label) synchronously.
	// A new interrupt only asks for another loop iteration. Only the actual
	// guest value satisfies the semaphore.
	enum class step { complete, retry, monitor, sleep };
	struct wait_policy
	{
		us refill_at{}, credit{};

		step next(us now, us age, word sleep_us, bool hardware, bool flip,
			bool ready, bool interrupted)
		{
			if (ready) return step::complete;
			if (interrupted) return step::retry;
			if (!sleep_us || age < 1000) return step::monitor;

			// Extend the upstream cache-line wait on short, guest-written
			// labels only. Limit extra CPU residency to 4 ms per 33 ms.
			// Flips can use the event directly. Honor custom sleep intervals.
			if (!hardware || flip || sleep_us != 200 || age >= 4000) return step::sleep;
			if (now >= refill_at)
			{
				refill_at = now + 33'333;
				credit = 4000;
			}
			if (!credit) return step::sleep;
			credit -= 100;
			return step::monitor;
		}
	};

	// Measurements belong to the interval ending at the next submission.
	// An async flip may submit an image inside on_semaphore_acquire_wait.
	// Split the in-progress wait there instead of charging it to the next frame.
	struct wait_stats
	{
		us count{}, longest{}, flip{}, service{}, slept{}, sleeps{}, longest_sleep{};
		us signals{}, released{};
		bool hardware{};
	};
	struct timings
	{
		us fifo{}, jump{}, semaphore{};
		word longest_read{};
		bool enabled{};
		wait_stats waits{};
	};

	struct wait_clock
	{
		us start{}, service_start{};
		bool waiting{}, flip{}, servicing{}, hardware{};

		void enter(us now, bool display, bool hw)
		{
			start = now;
			waiting = true;
			flip = display;
			hardware = hw;
			servicing = false;
		}

		void service(us now)
		{
			servicing = true;
			service_start = now;
		}

		void resumed(timings& result, us now)
		{
			if (servicing && now > service_start) result.waits.service += now - service_start;
			servicing = false;
		}

		void split(timings& result, us now)
		{
			if (!waiting || now <= start) return;
			if (servicing)
			{
				resumed(result, now);
				service(now);
			}
			auto& w = result.waits;
			const us elapsed = now - start;
			result.semaphore += elapsed;
			++w.count;
			w.longest = std::max(w.longest, elapsed);
			if (flip) w.flip += elapsed;
			w.hardware |= hardware;
			start = now;
		}

		void leave(timings& result, us now)
		{
			split(result, now);
			waiting = servicing = false;
		}

		void woke(timings& result, us duration, bool signaled)
		{
			auto& w = result.waits;
			w.slept += duration;
			++w.sleeps;
			w.longest_sleep = std::max(w.longest_sleep, duration);
			w.signals += signaled;
		}
	};
	inline thread_local timings work{};
	inline thread_local wait_clock clock{};
	inline thread_local wait_policy policy{};

	inline timings snapshot(us now)
	{
		clock.split(work, now);
		auto report = work;
		work.waits = {};
		report.longest_read = read_peak.exchange(0, std::memory_order_relaxed);
		report.enabled = active.load(std::memory_order_relaxed);
		return report;
	}

	inline void record_read(us duration)
	{
		if (duration < 2000) return;
		const word elapsed = duration > UINT32_MAX ? UINT32_MAX : static_cast<word>(duration);
		auto prev = read_peak.load(std::memory_order_relaxed);
		while (prev < elapsed && !read_peak.compare_exchange_weak(prev, elapsed, std::memory_order_relaxed)) {}
	}
}
