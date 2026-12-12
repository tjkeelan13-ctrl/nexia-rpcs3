#pragma once

#include <array>
#include <cstdint>
#include <utility>

namespace uwp_couch
{
	constexpr unsigned ports = 4;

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
	bool make_first(Slots& slots, Packets& packet, Times& timestamp, unsigned index)
	{
		if (!index || index >= ports || !slots[index]) return false;
		std::swap(slots[0], slots[index]);
		timestamp[0] = timestamp[index] = 0;
		++packet[0];
		++packet[index];
		return true;
	}

	pads read();
	bool promote(unsigned index);
	unsigned enable_missing();
}
