#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_pad_activity
{
	// LBP picker outcomes only. Each counter occupies a saturating nibble
	// and each flag describes an event somewhere in this report window.
	enum class picker : unsigned { numbered, manual, matched, fallback };
	enum outcome : unsigned
	{
		unnumbered = 1u << 16, no_id = 1u << 17, unavailable = 1u << 18,
		stale = 1u << 19, second = 1u << 20, uncertain = 1u << 21,
		no_file = 1u << 22, rotated = 1u << 23
	};
	inline std::atomic<std::uint32_t> picks{};
	inline void mark(outcome why) { picks.fetch_or(why, std::memory_order_relaxed); }
	inline void count(picker event)
	{
		const auto step = 1u << (4 * static_cast<unsigned>(event));
		auto old = picks.load(std::memory_order_relaxed);
		while ((old & (15u * step)) != 15u * step &&
			!picks.compare_exchange_weak(old, old + step, std::memory_order_relaxed)) {}
	}
	inline std::uint32_t selection(bool consume)
	{
		const auto value = consume ? picks.exchange(0, std::memory_order_relaxed) : picks.load(std::memory_order_relaxed);
		return value ? value | 0xa5000000u : 0;
	}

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
