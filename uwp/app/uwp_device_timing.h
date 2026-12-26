#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace uwp_device_timing
{
	using word = std::uint32_t;
	using instant = std::uint64_t;
	using sample = std::array<word, 6>;

	// Host demand only. A late request can be covered by previously
	// submitted buffers. OnBufferStart isn't a speaker timestamp.
	enum metric : unsigned { accepted, late, interval_us, callback_us, queued_us, rejected };
	inline std::array<std::atomic<word>, 6> counters{};
	inline std::atomic<word> requests{};
	static_assert(std::atomic<word>::is_always_lock_free && std::atomic<instant>::is_always_lock_free);

	inline instant now() noexcept
	{
		return static_cast<instant>(std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	inline void peak(metric field, instant duration) noexcept
	{
		const auto n = duration > UINT32_MAX ? UINT32_MAX : static_cast<word>(duration);
		auto& dst = counters[field];
		auto prior = dst.load(std::memory_order_relaxed);
		while (prior < n && !dst.compare_exchange_weak(prior, n, std::memory_order_relaxed)) {}
	}

	// One frame reader. Each counter is independent, so a callback at a
	// frame boundary can put its count and duration in adjacent frames.
	inline sample take() noexcept
	{
		sample result{};
		for (unsigned i = 0; i < result.size(); ++i)
		{
			if (counters[i].load(std::memory_order_relaxed))
				result[i] = counters[i].exchange(0, std::memory_order_relaxed);
		}
		return result;
	}

	template<unsigned Slots>
	struct voice
	{
		// Only the start callback can run independently of the existing
		// backend mutex. Its stamp belongs to this voice and slot only.
		std::array<std::atomic<instant>, Slots> submission{};
		instant previous{}, period{};

		void reset() noexcept
		{
			previous = period = 0;
			for (auto& stamp : submission) stamp.store(0, std::memory_order_relaxed);
		}

		void sending(unsigned index, instant stamp) noexcept
		{
			submission[index].store(stamp, std::memory_order_release);
		}

		void failed(unsigned index) noexcept
		{
			submission[index].store(0, std::memory_order_relaxed);
			counters[rejected].fetch_add(1, std::memory_order_relaxed);
		}

		void sent(instant entry, instant end, word frames, word rate) noexcept
		{
			counters[accepted].fetch_add(1, std::memory_order_relaxed);
			if (end >= entry) peak(callback_us, end - entry);
			if (period && entry >= previous)
			{
				const instant elapsed = entry - previous;
				peak(interval_us, elapsed);
				if (elapsed > period + 2'000)
					counters[late].fetch_add(1, std::memory_order_relaxed);
			}
			previous = entry;
			period = rate ? (static_cast<instant>(frames) * 1'000'000 + rate - 1) / rate : 0;
		}

		template<class Taken>
		void started(void* context, const Taken& taken, instant start) noexcept
		{
			for (unsigned i = 0; i < Slots; ++i)
			{
				if (context != &taken[i]) continue;
				const auto stamp = submission[i].exchange(0, std::memory_order_acquire);
				if (stamp && start >= stamp) peak(queued_us, start - stamp);
				break;
			}
		}
	};
}
