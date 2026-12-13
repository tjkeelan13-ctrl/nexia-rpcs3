#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <mutex>
#include <string>
#include <string_view>

namespace uwp_profiles
{
	using id = std::uint32_t;
	using bindings = std::array<id, 4>;
	constexpr bindings original{1, 0, 0, 0};
	constexpr id limit = 16; // CELL_USERINFO_USER_MAX
	constexpr id max_id = 99'999'999;

	inline std::string folder(id user)
	{
		if (!user || user > max_id) return {};
		const auto s = std::to_string(user);
		return std::string(8 - s.size(), '0') + s;
	}

	inline constexpr id parse_id(std::string_view s)
	{
		if (s.size() != 8) return 0;
		id value = 0;
		for (char ch : s)
		{
			if (ch < '0' || ch > '9') return 0;
			value = value * 10 + (ch - '0');
		}
		return value;
	}

	inline constexpr bool valid_name(std::string_view s)
	{
		if (s.size() < 3 || s.size() > 16) return false;
		for (char ch : s)
			if (!(ch >= 'a' && ch <= 'z') && !(ch >= 'A' && ch <= 'Z') &&
				!(ch >= '0' && ch <= '9') && ch != '_' && ch != '-') return false;
		return true;
	}

	// Treat existing directories without a username as occupied. They may
	// contain saves from another installation or an interrupted setup.
	template <typename Occupied>
	id free_id(Occupied occupied)
	{
		for (id n = 2; n <= limit; ++n)
			if (!occupied(n)) return n;
		return 0;
	}

	inline unsigned assigned_to(const bindings& slots, id user)
	{
		for (unsigned i = 0; user && i < slots.size(); ++i)
			if (slots[i] == user) return i;
		return slots.size();
	}

	inline bool assign(bindings& slots, unsigned index, id user)
	{
		if (index >= slots.size() || user > max_id || (!index && !user)) return false;
		// Taking an occupied slot is an explicit exchange. Never leave P1
		// empty, even when initiating a swap from an unassigned controller.
		const unsigned from = assigned_to(slots, user);
		if (!from && !slots[index]) return false;
		if (from < slots.size()) slots[from] = slots[index];
		slots[index] = user;
		return true;
	}

	inline std::string encode(const bindings& slots)
	{
		std::string text = "NX1";
		for (id user : slots) text += user ? folder(user) : "00000000";
		return text;
	}

	inline std::optional<bindings> decode(std::string_view text)
	{
		if (text.size() != 35 || !text.starts_with("NX1")) return {};
		bindings slots{};
		for (unsigned i = 0; i < slots.size(); ++i)
		{
			const auto field = text.substr(3 + 8 * i, 8);
			const id user = parse_id(field);
			if (!user && (!i || field != "00000000")) return {};
			for (unsigned j = 0; user && j < i; ++j) if (slots[j] == user) return {};
			slots[i] = user;
		}
		return slots;
	}

	// Only a stopped emulator can change the save owner. Guest slots are
	// suggestions for a game's native PS3 user selection dialog, never a
	// replacement of the game's user ID in a save request.
	inline std::atomic<id> active{1};
	inline std::mutex name_mutex;
	inline std::string current_name;

	inline void set_name(const std::string& name)
	{
		std::lock_guard lock(name_mutex);
		current_name = name;
	}

	inline std::string display_name()
	{
		std::lock_guard lock(name_mutex);
		return current_name;
	}

	inline std::array<std::atomic<id>, 4> guests{};
	inline std::atomic<std::uint64_t> last_join{};
	inline std::atomic<id> last_write{}, writes{};

	inline std::uint64_t now_ms()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	inline void refresh_guests(const bindings& slots)
	{
		last_join = 0;
		for (unsigned i = 1; i < slots.size(); ++i)
			guests[i] = slots[i] == active.load() ? 0 : slots[i];
	}

	inline void begin(const bindings& slots)
	{
		active = slots[0];
		writes = 0;
		last_write = 0;
		refresh_guests(slots);
	}

	inline void record_save(id user)
	{
		last_write = user;
		++writes;
	}

	inline std::string state_root(const std::string& base, id user)
	{
		// Preserve pre-profile save states at the old path for the original user.
		return user == 1 ? base : base + "profiles/" + folder(user) + "/";
	}

	inline void start_pressed(unsigned index, std::uint64_t now)
	{
		last_join = index && index < guests.size() ? (now << 3) | index : 0;
	}

	template <typename List>
	id preferred(id requested, const List& allowed, std::uint64_t now)
	{
		const auto join = last_join.exchange(0);
		const unsigned port = join & 7;
		if (!port || port >= guests.size() || now - (join >> 3) > 8000) return requested;
		// Never override a specific focus explicitly supplied by the game.
		if (requested && requested != UINT32_MAX) return requested;
		const id user = guests[port].load();
		return user && user != active && std::find(allowed.begin(), allowed.end(), user) != allowed.end()
			? user : requested;
	}
}
