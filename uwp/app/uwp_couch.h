#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <utility>

namespace uwp_couch
{
	constexpr unsigned ports = 4;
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

	template <class Slots, class Packets, class Times>
	bool swap_slots(Slots& slots, Packets& packet, Times& timestamp, unsigned a, unsigned b)
	{
		if (a >= ports || b >= ports || a == b || !slots[b] || (a && !slots[a])) return false;
		std::swap(slots[a], slots[b]);
		timestamp[a] = timestamp[b] = 0;
		++packet[a];
		++packet[b];
		return true;
	}

	pads read();
	bool swap_controllers(unsigned a, unsigned b);
	unsigned enable_missing();
}
