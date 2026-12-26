#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace uwp_rsx_progress
{
	struct snapshot
	{
		std::uint32_t active{}, retries{}, sent{}, age_ms{}, kinds{}, stages{};
	};

	enum class stage : std::uint32_t { delay = 1, relock = 2, check_state = 4, port_send = 8 };

	// A single notification can carry several classes of event. Keep only
	// their presence, never the original flags or any event payload.
	constexpr std::uint32_t classify(std::uint64_t flags, std::uint64_t blank, std::uint64_t flip) noexcept
	{
		return (flags & blank ? 1u : 0u) | (flags & flip ? 2u : 0u) | (flags & ~(blank | flip) ? 4u : 0u);
	}

	namespace detail
	{
		using slot = std::atomic<std::uint64_t>;
		using counter = std::atomic<std::uint32_t>;
		static_assert(slot::is_always_lock_free && counter::is_always_lock_free);
		inline std::array<slot, 64> waiting{};
		inline counter overflow{}, retries{}, sent{};
		inline slot retired_pair_ms{};
	}

	inline snapshot read(std::uint64_t now) noexcept;

	constexpr bool paired(unsigned active, unsigned kinds, unsigned age_ms)
	{
		return active >= 2 && (kinds & 5u) == 5u && age_ms >= 250;
	}

	inline void reset_pressure() noexcept
	{
		detail::retired_pair_ms.store(0, std::memory_order_relaxed);
	}

	inline bool recently_paired(std::uint64_t now) noexcept
	{
		const auto end = detail::retired_pair_ms.load(std::memory_order_relaxed);
		return end && now >= end && now - end <= 1500;
	}

	inline void remember_pair(std::uint64_t now) noexcept
	{
		const auto events = read(now);
		if (paired(events.active, events.kinds, events.age_ms))
			detail::retired_pair_ms.store(now, std::memory_order_relaxed);
	}

	inline void delivered() noexcept
	{
		detail::sent.fetch_add(1, std::memory_order_relaxed);
	}

	// One slot per busy send, held across all its retries. A single atomic
	// keeps the original start time and class consistent with the stage
	// even if a different producer immediately reuses the slot.
	class retry_scope
	{
		detail::slot* owned{};
		const std::uint64_t prefix;
		mutable unsigned repeats{};

	public:
		retry_scope(std::uint64_t now, std::uint32_t kinds) noexcept
			: prefix((now << 8) | ((kinds & 7u) << 4))
		{
			detail::retries.fetch_add(1, std::memory_order_relaxed);
			for (auto& slot : detail::waiting)
			{
				std::uint64_t empty = 0;
				if (slot.compare_exchange_strong(empty, prefix | static_cast<unsigned>(stage::delay),
					std::memory_order_relaxed))
				{
					owned = &slot;
					return;
				}
			}
			// Additional producers still count, without blocking for a slot.
			detail::overflow.fetch_add(1, std::memory_order_relaxed);
		}

		retry_scope(const retry_scope&) = delete;
		retry_scope& operator=(const retry_scope&) = delete;

		void mark(stage current) const noexcept
		{
			if (owned)
				owned->store(prefix | static_cast<unsigned>(current), std::memory_order_relaxed);
		}

		void again() const noexcept
		{
			detail::retries.fetch_add(1, std::memory_order_relaxed);
			++repeats;
			mark(stage::delay);
		}

		~retry_scope()
		{
			if (owned)
			{
				// The RSX thread may itself be one of the two blocked
				// producers. Its next label wait can start after both
				// sends retire. Only inspect sustained retry bursts.
				if (repeats >= 8)
				{
					using namespace std::chrono;
					remember_pair(static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count()));
				}
				owned->store(0, std::memory_order_relaxed);
			}
			else
				detail::overflow.fetch_sub(1, std::memory_order_relaxed);
		}
	};

	// The watchdog samples without coordinating producers. Only retries
	// and sent are cumulative; use unsigned deltas between samples.
	inline snapshot read(std::uint64_t now) noexcept
	{
		snapshot result{};
		result.retries = detail::retries.load(std::memory_order_relaxed);
		result.sent = detail::sent.load(std::memory_order_relaxed);
		result.active = detail::overflow.load(std::memory_order_relaxed);
		for (const auto& slot : detail::waiting)
		{
			const auto value = slot.load(std::memory_order_relaxed);
			if (!value)
				continue;
			++result.active;
			result.kinds |= (value >> 4) & 7u;
			result.stages |= value & 15u;
			const auto start = value >> 8;
			const auto age = now > start ? now - start : 0;
			if (age > result.age_ms)
				result.age_ms = age > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(age);
		}
		return result;
	}
}
