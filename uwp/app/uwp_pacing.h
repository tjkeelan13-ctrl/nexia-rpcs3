#pragma once

#include "uwp_lbp_online.h"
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

	// A timed OS wait on the Xbox can last one or more scheduler ticks.
	// Keep the normal 64-command cadence while busy. After sleeping, revisit
	// pending flips, ZCULL reports and DMA before waiting for another command.
	// Always run that work in the outer RSX loop, never inside a method.
	struct idle_policy
	{
		us next_check{};

		bool refresh(us now, bool slept, bool pending)
		{
			if (!slept && (!pending || now < next_check)) return false;
			next_check = now + 100; // minimum ZCULL tick, in microseconds
			return true;
		}
	};

	// The polling period is bounded both by an incoming PUT and by a
	// short timeout. After 1 ms the normal OS backoff frees the CPU.
	inline constexpr unsigned monitor_us(us idle, bool hardware, bool waiting_for_put)
	{
		return hardware && waiting_for_put && idle < 1000 ? 40 : 0;
	}

	// Reserve the extra sub-millisecond timer precision for short guest
	// usleeps. Keep thread-control waits and explicit timer tuning unchanged.
	inline std::atomic<word> precise_users{};
	struct timer_slot
	{
		bool acquired = false;
		timer_slot(bool enabled, us duration, us margin)
		{
			if (!enabled || duration <= margin || duration > 1100 || margin != 500) return;
			word count = precise_users.load(std::memory_order_relaxed);
			if (count < 2)
				acquired = precise_users.compare_exchange_strong(count, count + 1, std::memory_order_relaxed);
		}
		~timer_slot()
		{
			if (acquired) precise_users.fetch_sub(1, std::memory_order_relaxed);
		}
		timer_slot(const timer_slot&) = delete;
		timer_slot& operator=(const timer_slot&) = delete;
	};

	// One RSX writer. A copy travels with the submitted image. None of the
	// observations retain filenames, guest addresses, or command contents.
	struct timings
	{
		us fifo{}, jump{}, semaphore{}, checks{}, pending{};
		word longest_read{};
		bool enabled{};
	};
	inline thread_local timings work{};
	inline thread_local idle_policy policy{};

	inline timings snapshot()
	{
		auto report = work;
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
