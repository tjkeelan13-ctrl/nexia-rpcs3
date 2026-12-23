#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_pad_activity
{
	// Six port bits per byte. No device ID, user number, individual
	// buttons, coordinates or input history enter the report.
	enum event : unsigned { attached, polled, active, passed, missing, failed, captured, held };
	inline std::atomic<std::uint64_t> observed{};

	inline void note(unsigned port, event kind)
	{
		if (port >= 6) return;
		const auto bit = std::uint64_t{1} << (8 * kind + port);
		if (!(observed.load(std::memory_order_relaxed) & bit)) observed.fetch_or(bit, std::memory_order_relaxed);
	}

	inline std::array<std::uint32_t, 2> snapshot(bool reset)
	{
		const auto value = reset ? observed.exchange(0, std::memory_order_relaxed) : observed.load(std::memory_order_relaxed);
		return {static_cast<std::uint32_t>(value), static_cast<std::uint32_t>(value >> 32)};
	}

	template<class Pad>
	bool nonneutral(const Pad& g)
	{
		const auto moved = [](int v) { return v < -9000 || v > 9000; };
		return g.wButtons || g.bLeftTrigger > 30 || g.bRightTrigger > 30 ||
			moved(g.sThumbLX) || moved(g.sThumbLY) || moved(g.sThumbRX) || moved(g.sThumbRY);
	}
}
