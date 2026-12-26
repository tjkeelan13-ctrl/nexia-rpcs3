#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <utility>

namespace uwp_couch
{
	// The UWP implementation enumerates Windows.Gaming.Input pads directly.
	// XInput only supplies button/rumble structures, not the device limit.
	constexpr unsigned legacy_ports = 4;
	constexpr unsigned ports = 6;
	inline std::atomic<bool> classic_sticks{false};

	// Apply to the stock XInput curves, including profiles written by older
	// releases. Never rewrite a profile or override a custom stick calibration.
	inline constexpr bool stock_curve(unsigned maximum, unsigned deadzone, unsigned anti)
	{
		return maximum == 32767 && (deadzone == 7849 || deadzone == 8689) && anti == 4259;
	}

	// A small quiet center, then reach the usual DS3 13% response earlier.
	// Remap the radius once. Keep the angle and full travel, with no filtering.
	inline constexpr float responsive_radius(float radius, bool right)
	{
		const float center = right ? 0.08f : 0.07f;
		const float knee = right ? 0.16f : 0.14f;
		if (radius <= center) return 0.f;
		if (radius < knee) return 0.13f * (radius - center) / (knee - center);
		if (radius >= 1.f) return 1.f;
		return 0.13f + 0.87f * (radius - knee) / (1.f - knee);
	}

	struct pad
	{
		bool connected{}, identify{}, combo{};
	};

	using pads = std::array<pad, ports>;

	// A wireless reconnect can produce a different IUnknown. Match the
	// app-local controller IDs before giving any new pad a vacant port.
	// Keys stay in memory and never enter profiles, saves or diagnostics.
	struct reconnect
	{
		using key = std::wstring;
		std::array<key, ports> ids{};
		std::array<std::uint64_t, ports> hold_until{};
		// A wireless power cycle can replace the app-local ID. Restore
		// the PS3 port only for an unambiguous one-out, one-in change.
		std::array<bool, ports> vacant{};
		bool playing{}, lbp{}, watch_input{};

		template<class Slots>
		void session(bool active, const Slots& slots, unsigned game = 0)
		{
			playing = active;
			lbp = active && game >= 1 && game <= 3;
			watch_input = active && game == 4;
			hold_until = {};
			vacant = {};
			for (unsigned i = 0; i < ports; ++i)
				if (!slots[i]) ids[i].clear();
		}

		// The shell can be driven by any pad. Only at the start of a new
		// game, recover a sole pad left in a guest slot by the last game.
		template<class Slots>
		static unsigned sole_guest(const Slots& slots)
		{
			if (slots[0]) return ports;
			unsigned only = ports;
			for (unsigned p = 1; p < ports; ++p)
			{
				if (!slots[p]) continue;
				if (only != ports) return ports;
				only = p;
			}
			return only;
		}

		// Briefly keep a returning guest signed in with a neutral virtual
		// pad. P1 must still get the game's normal disconnect handling.
		bool hold(unsigned port, std::uint64_t now)
		{
			// LBP needs a real disconnect to remove the player and open
			// its local user picker on the next join.
			if (!playing || lbp || !port || port >= ports || ids[port].empty()) return false;
			if (!hold_until[port]) hold_until[port] = now + 30'000;
			return now < hold_until[port];
		}

		struct placement { unsigned port = ports; bool returning{}, replacement{}, by_slot{}; };
		template<class Slots, std::size_t N>
		std::array<placement, N> place(const Slots& slots, const std::array<bool, N>& fresh,
			const std::array<key, N>& incoming, std::uint64_t now)
		{
			std::array<placement, N> out{};
			std::array<bool, ports> used{};
			for (unsigned p = 0; p < ports; ++p)
			{
				used[p] = !!slots[p];
				if (!playing && !used[p]) ids[p].clear();
			}
			// Never associate a duplicate ID with either device, even on
			// a later reconnect after one of the two has disappeared.
			std::array<bool, N> unique{};
			for (unsigned i = 0; i < N; ++i)
			{
				if (!fresh[i] || incoming[i].empty()) continue;
				unique[i] = true;
				for (unsigned j = 0; j < N; ++j)
					if (j != i && fresh[j] && incoming[j] == incoming[i]) unique[i] = false;
				for (unsigned p = 0; p < ports; ++p)
					if (used[p] && ids[p] == incoming[i]) unique[i] = false;
			}
			for (unsigned i = 0; i < N; ++i)
			{
				if (!fresh[i] || incoming[i].empty()) continue;
				for (unsigned p = 0; p < ports; ++p)
				{
					if (ids[p] != incoming[i]) continue;
					if (!unique[i]) { ids[p].clear(); continue; }
					out[i] = {p, true};
					used[p] = true;
					vacant[p] = false;
					break;
				}
			}
			if (lbp && used[0])
			{
				unsigned holes = 0, arrivals = 0, slot = 0, pad = 0;
				for (unsigned p = 1; p < ports; ++p)
					if (!used[p] && vacant[p]) { ++holes; slot = p; }
				for (unsigned i = 0; i < N; ++i)
					if (fresh[i] && !out[i].returning) { ++arrivals; pad = i; }
				if (holes == 1 && arrivals == 1 && (incoming[pad].empty() || unique[pad]))
				{
					out[pad] = {slot, false, !ids[slot].empty(), true};
					ids[slot] = incoming[pad];
					used[slot] = true;
					vacant[slot] = false;
				}
			}
			for (unsigned i = 0; i < N; ++i)
			{
				if (!fresh[i] || out[i].port < ports) continue;
				// Exact matches already own their slots. A changed or lost
				// ID must not divert a replacement P1 to an unused P2.
				// Keep the remaining guest reservations when possible.
				unsigned free = ports;
				for (unsigned p = 0; p < ports; ++p)
				{
					if (used[p] || hold_until[p] > now) continue;
					if (free == ports) free = p;
					if (!p || ids[p].empty()) { free = p; break; }
				}
				if (free == ports) continue;
				used[free] = true;
				vacant[free] = false;
				out[i].replacement = !ids[free].empty();
				ids[free] = unique[i] ? incoming[i] : key{};
				out[i].port = free;
			}
			return out;
		}
	};

	// A shortcut belongs to a physical slot. Never combine two players'
	// buttons or transfer a partially held shortcut to another slot.
	class pause_hold
	{
		unsigned owner = ports;
		std::uint64_t since{};
		bool fired = false;
	public:
		bool poll(const pads& input, bool first_only, std::uint64_t now)
		{
			const auto held = [&](unsigned i)
			{
				return i < ports && (!first_only || !i) && input[i].connected && input[i].combo;
			};
			if (!held(owner))
			{
				owner = 0;
				while (owner < ports && !held(owner)) ++owner;
				since = now;
				fired = false;
			}
			if (owner == ports || fired || now - since < 1000) return false;
			fired = true;
			return true;
		}
	};

	// The XAML shell consumes raw WGI readings independently of the guest.
	// Only the XInput-shaped gameplay path uses this gate. Caller holds the
	// controller mutex, so pause/resume cannot race a physical-pad sample.
	struct input_gate
	{
		bool menu{};
		std::array<bool, ports> release{}, chord{};
		struct held_controls { unsigned buttons{}, axes{}; };
		std::array<held_controls, ports> held{};
		void set_menu(bool open)
		{
			if (menu == open) return;
			menu = open;
			for (unsigned i = 0; i < ports; ++i) require_release(i);
		}
		void require_release(unsigned port)
		{
			if (port >= ports) return;
			release[port] = true;
			held[port] = {~0u, ~0u};
		}
		struct result { unsigned buttons{}; bool neutral{}; unsigned muted_axes{}; };
		result filter(unsigned port, unsigned buttons, unsigned pause_mask, bool analog_neutral,
			bool chord_allowed, unsigned axes = 0)
		{
			if (port >= ports || menu) return {0, true};
			if (!(buttons & pause_mask)) chord[port] = false;
			else if (chord_allowed && (buttons & pause_mask) == pause_mask) chord[port] = true;
			// Block only controls down on the first sample after capture.
			// A drifting stick must never lock out Start or a fresh button.
			unsigned muted = 0;
			if (release[port])
			{
				auto& blocked = held[port];
				blocked.buttons &= buttons;
				blocked.axes &= axes;
				muted = blocked.axes;
				buttons &= ~blocked.buttons;
				if (!blocked.buttons && !muted && analog_neutral) release[port] = false;
				if (!buttons && !(axes & ~muted)) return {0, true};
			}
			// Hide the whole reserved chord, including a staggered release.
			// A normal single Start or Select is still available in-game.
			return {chord[port] ? buttons & ~pause_mask : buttons, false, muted};
		}

		template<class Gamepad>
		void apply(unsigned port, Gamepad& g, unsigned pause_mask, bool chord_allowed)
		{
			// Track both directions separately so reversing a stick still
			// works when the sample exactly at center was missed.
			const auto axis = [](int v, unsigned bit)
			{
				return v > 9000 ? bit : v < -9000 ? bit << 1 : 0u;
			};
			const unsigned axes = (g.bLeftTrigger > 30 ? 1u : 0u) | (g.bRightTrigger > 30 ? 2u : 0u) |
				axis(g.sThumbLX, 4) | axis(g.sThumbLY, 16) | axis(g.sThumbRX, 64) | axis(g.sThumbRY, 256);
			const auto out = filter(port, g.wButtons, pause_mask, !axes, chord_allowed, axes);
			if (out.neutral) { g = {}; return; }
			g.wButtons = static_cast<decltype(g.wButtons)>(out.buttons);
			if (out.muted_axes & 1u) g.bLeftTrigger = 0;
			if (out.muted_axes & 2u) g.bRightTrigger = 0;
			if (out.muted_axes & (3u * 4)) g.sThumbLX = 0;
			if (out.muted_axes & (3u * 16)) g.sThumbLY = 0;
			if (out.muted_axes & (3u * 64)) g.sThumbRX = 0;
			if (out.muted_axes & (3u * 256)) g.sThumbRY = 0;
		}
	};

	template <class Slots, class Packets, class Times>
	bool swap_slots(Slots& slots, Packets& packet, Times& timestamp, unsigned a, unsigned b)
	{
		static_assert(std::tuple_size_v<Slots> == ports && std::tuple_size_v<Packets> == ports &&
			std::tuple_size_v<Times> == ports);
		if (a >= ports || b >= ports || a == b || !slots[b] || (a && !slots[a])) return false;
		std::swap(slots[a], slots[b]);
		timestamp[a] = timestamp[b] = 0;
		++packet[a];
		++packet[b];
		return true;
	}

	pads read();
	unsigned mapped_controller(unsigned number);
	bool swap_controllers(unsigned a, unsigned b);
	unsigned enable_missing();
}
