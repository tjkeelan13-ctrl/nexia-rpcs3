#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_pad_activity
{
	// LBP draws a second, game-owned profile menu. Observe its underlying
	// APIs and the controller lifecycle independently of the PS3 dialog.
	enum class link : std::uint32_t
	{
		list, stat, load, save, connected, dropped, gone, back,
		exact, vacancy, menu, start, active, guest_read, read_failed, p2,
		stable, selected, learned, candidate, step, accept, fallback, timeout
	};
	inline std::atomic<std::uint32_t> link_events{};
	inline void note_link(link event)
	{
		const auto bit = 1u << static_cast<unsigned>(event);
		if (!(link_events.load(std::memory_order_relaxed) & bit)) link_events.fetch_or(bit, std::memory_order_relaxed);
	}
	inline std::uint32_t links(bool consume)
	{
		const auto flags = consume ? link_events.exchange(0, std::memory_order_relaxed) : link_events.load(std::memory_order_relaxed);
		return flags ? 0xb7000000u | flags : 0u;
	}
	// Separate physical, guest and visible-menu checkpoints. Never include
	// controller IDs, selected row numbers, labels or screenshot data.
	enum class stage : unsigned
	{
		direct_slot, configured, conflict, physical_on, physical_off, guest_on, guest_off,
		stale, scanning, incomplete, label, changed_device, wrong_heading, wrong_row,
		unsettled, no_owner, rearmed, delivered, scrolling, missing_intermediate,
		card_band, card_title, card_label, response
	};
	inline std::atomic<std::uint32_t> stages{};
	inline void checkpoint(stage where)
	{
		const auto bit = 1u << static_cast<unsigned>(where);
		if (!(stages.load(std::memory_order_relaxed) & bit)) stages.fetch_or(bit, std::memory_order_relaxed);
	}
	inline std::uint32_t rejoin(bool consume)
	{
		const auto bits = consume ? stages.exchange(0, std::memory_order_relaxed) : stages.load(std::memory_order_relaxed);
		return bits ? 0xbc000000u | bits : 0u;
	}
	// Progress through the game-drawn picker. Only report which stages
	// occurred, never label shapes, indices, direction or controller IDs.
	enum class seek : unsigned
	{
		unfamiliar, advanced, stalled, retried, reversed, exhausted, wrapped, budget,
		target, alternate_saved, alternate_match, interrupted, expired, confirmed, dismissed, lost
	};
	inline std::atomic<std::uint32_t> progress{};
	inline void record(seek where)
	{
		const auto bit = 1u << static_cast<unsigned>(where);
		if (!(progress.load(std::memory_order_relaxed) & bit)) progress.fetch_or(bit, std::memory_order_relaxed);
	}
	inline std::uint32_t search(bool consume)
	{
		const auto bits = consume ? progress.exchange(0, std::memory_order_relaxed) : progress.load(std::memory_order_relaxed);
		return bits ? 0xbd000000u | bits : 0u;
	}

	// The controller operating a list may be different from the guest
	// joining it. Record only window-wide PS3 port masks, never IDs,
	// controller serials, profiles, individual presses or labels.
	enum class route_stage : unsigned { manual, learned, automatic, dismissed, switched, timeout };
	struct route_events
	{
		std::atomic<std::uint32_t> flags{};
		void note(route_stage stage, unsigned port)
		{
			if (port >= 6) return;
			unsigned bit = 0;
			switch (stage)
			{
			case route_stage::manual: bit = port; break;
			case route_stage::automatic: bit = 11 + port; break;
			case route_stage::learned: if (!port) return; bit = 5 + port; break;
			case route_stage::dismissed: if (!port) return; bit = 16 + port; break;
			case route_stage::switched: if (!port) return; bit = 21 + port; break;
			case route_stage::timeout: bit = 27; break;
			}
			flags.fetch_or(1u << bit, std::memory_order_relaxed);
		}
		std::uint32_t snapshot(bool consume)
		{
			const auto bits = consume ? flags.exchange(0, std::memory_order_relaxed) : flags.load(std::memory_order_relaxed);
			return bits ? 0xc0000000u | bits : 0u;
		}
	};
	inline route_events routes;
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

	// The other two bits per byte describe P1 at the PS3 read boundary.
	// These are independent observations, not a sequence or a count.
	enum class guest : std::uint64_t
	{
		listed = 1ull << 6, absent = 1ull << 7,
		requested = 1ull << 14, unchanged = 1ull << 15,
		payload = 1ull << 22, activity = 1ull << 23,
		digital = 1ull << 30, stick = 1ull << 31,
		uninitialized = 1ull << 38, invalid = 1ull << 39,
		fake = 1ull << 46, unreported = 1ull << 47,
		disconnected = 1ull << 54, intercepted = 1ull << 55,
		ignored = 1ull << 62, disallowed = 1ull << 63
	};
	inline constexpr bool watch_guest(unsigned game, unsigned port)
	{
		return game == 4 && port == 0;
	}
	inline void observe(guest event)
	{
		const auto bit = static_cast<std::uint64_t>(event);
		if (!(observed.load(std::memory_order_relaxed) & bit)) observed.fetch_or(bit, std::memory_order_relaxed);
	}
	inline void request(bool initialized, bool valid)
	{
		observe(guest::requested);
		if (!initialized) observe(guest::uninitialized);
		else if (!valid) observe(guest::invalid);
	}
	inline void packet(bool digital, unsigned lx, unsigned ly, unsigned rx, unsigned ry)
	{
		// Approximate the XInput movement threshold on the 0..255 PS3 scale.
		const auto moved = [](unsigned v) { return v < 92 || v > 163; };
		const bool stick = moved(lx) || moved(ly) || moved(rx) || moved(ry);
		observe(guest::payload);
		if (digital || stick) observe(guest::activity);
		if (digital) observe(guest::digital);
		if (stick) observe(guest::stick);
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
