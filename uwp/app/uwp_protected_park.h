#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_protected_park
{
	using word = std::uint32_t;
	using us = std::uint64_t;
	enum class path : word { ordinary, reactive, preventive, probe };

	// Allow for a ~90 ms scheduling slip and a 10 ms callback. Multi-port
	// mixing preserves the guest media clock, so even a higher configured
	// target does not imply a deeper queue. Require a live audible writer.
	// Single-port polling also needs an observed late return or wake.
	inline constexpr bool eligible(us queued, bool audible, bool multi, bool stressed_poll, bool full)
	{
		return queued < 100'000 && audible && !full && (multi || stressed_poll);
	}

	struct observations
	{
		std::atomic<us> parks{};
		std::atomic<word> worst{};

		void record(path kind, us slip, us queued)
		{
			if (kind == path::preventive)
				parks.fetch_add(1 + (us{slip >= 2'000} << 32), std::memory_order_relaxed);
			if (slip < 2'000) return;

			// Keep the depth and wait type from the same wake as the peak.
			const auto late = static_cast<word>((std::min)(slip / 10, us{65535}));
			const auto depth = static_cast<word>((std::min)(queued / 100, us{16383}));
			const word event = (late << 16) | (static_cast<word>(kind) << 14) | depth;
			auto old = worst.load(std::memory_order_relaxed);
			while (late > (old >> 16) && !worst.compare_exchange_weak(old, event, std::memory_order_relaxed)) {}
		}

		std::array<word, 2> read(bool consume)
		{
			const auto get = [consume](auto& value)
			{
				return consume ? value.exchange(0, std::memory_order_relaxed) : value.load(std::memory_order_relaxed);
			};
			const us pair = get(parks);
			const auto count = [](word value) { return (std::min)(value, 65535u); };
			return {count(static_cast<word>(pair)) | (count(static_cast<word>(pair >> 32)) << 16), get(worst)};
		}
	};
	inline observations stats;
}
