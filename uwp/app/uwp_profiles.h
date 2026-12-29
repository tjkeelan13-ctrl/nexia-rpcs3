#pragma once

#include "uwp_couch.h"
#include "uwp_lbp_prompt.h"
#include "uwp_pad_activity.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <mutex>
#include <map>
#include <string>
#include <string_view>

namespace uwp_profiles
{
	using id = std::uint32_t;
	using bindings = std::array<id, uwp_couch::ports>;
	constexpr bindings original{1};
	constexpr unsigned max_binding_bytes = 3 + 8 * uwp_couch::ports;
	constexpr id limit = 16; // CELL_USERINFO_USER_MAX
	constexpr id max_id = 99'999'999;

	inline constexpr unsigned pad_number(std::string_view name)
	{
		constexpr std::string_view prefix = "XInput Pad #";
		if (name.size() != prefix.size() + 1 || !name.starts_with(prefix) ||
			name.back() < '1' || name.back() > '0' + static_cast<int>(uwp_couch::ports)) return uwp_couch::ports + 1;
		return static_cast<unsigned>(name.back() - '0');
	}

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
		// Keep the legacy file byte-compatible until a fifth or sixth profile
		// is assigned. Removing both assignments restores compatibility.
		const bool extended = std::any_of(slots.begin() + uwp_couch::legacy_ports, slots.end(),
			[](id user) { return user != 0; });
		const unsigned count = extended ? uwp_couch::ports : uwp_couch::legacy_ports;
		std::string text = extended ? "NX2" : "NX1";
		for (unsigned i = 0; i < count; ++i)
			text += slots[i] ? folder(slots[i]) : "00000000";
		return text;
	}

	inline std::optional<bindings> decode(std::string_view text)
	{
		const unsigned count = text.starts_with("NX1") ? uwp_couch::legacy_ports :
			text.starts_with("NX2") ? uwp_couch::ports : 0;
		if (!count || text.size() != 3 + 8 * count) return {};
		bindings slots{};
		for (unsigned i = 0; i < count; ++i)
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

	inline std::array<std::atomic<id>, uwp_couch::ports> guests{};
	// Only the local native picker and physical controller changes touch
	// this table. A stale dialog cannot relink a replaced controller.
	struct join_state
	{
		std::uint64_t pressed{}, returned{};
		id selected{};
		unsigned generation{};
		std::wstring device{};
		bool by_slot{};
		// Games can rely on the configured guest without ever opening a
		// native list. An explicit cancellation suppresses that fallback.
		id linked(id configured) const { return selected == UINT32_MAX ? 0 : selected ? selected : configured; }
		void reset() { *this = {0, 0, 0, generation + 1, {}}; }
	};
	inline std::mutex join_mutex;
	inline std::array<join_state, uwp_couch::ports> joins{};
	// LBP requests a local user each time a guest joins. The user's first
	// actual choice belongs to that physical pad for this game only.
	// A configured guest is just a suggestion until the picker succeeds.
	inline bool lbp_session{};
	inline std::map<std::wstring, id> confirmed;
	// No disk persistence. Use this fallback only for an explicitly
	// numbered picker after a single guest left and one pad returned.
	inline bindings session_slots{};
	inline void forget_slot(unsigned index)
	{
		std::lock_guard lock(join_mutex);
		if (index < session_slots.size()) session_slots[index] = 0;
	}
	inline std::atomic<id> last_write{}, writes{}, last_read{}, reads{}, last_selected{}, selections{};

	// These are observations of real PS3 calls, not ownership overrides.
	// Imported user IDs remain valid; bound the local activity map.
	struct activity { unsigned writes{}, reads{}, selections{}; };
	inline std::mutex activity_mutex;
	inline std::map<id, activity> session_activity;
	inline void note(id user, unsigned activity::*field)
	{
		if (!user || user > max_id) return;
		std::lock_guard lock(activity_mutex);
		if (auto found = session_activity.find(user); found != session_activity.end())
			++(found->second.*field);
		else if (session_activity.size() < limit)
			++(session_activity[user].*field);
	}
	inline activity activity_for(id user)
	{
		std::lock_guard lock(activity_mutex);
		const auto it = session_activity.find(user);
		return it == session_activity.end() ? activity{} : it->second;
	}
	inline void clear_joins()
	{
		std::lock_guard lock(join_mutex);
		for (auto& join : joins)
		{
			join.pressed = join.returned = 0;
			++join.generation;
		}
	}
	inline void clear_join(unsigned index)
	{
		std::lock_guard lock(join_mutex);
		if (index >= joins.size()) return;
		auto& join = joins[index];
		if (lbp_session)
		{
			join.reset();
			return;
		}
		join.pressed = join.returned = 0;
		++join.generation;
	}
	inline void reset_links(bool lbp = false)
	{
		std::lock_guard lock(join_mutex);
		lbp_session = lbp;
		confirmed.clear();
		session_slots = {};
		for (auto& join : joins) join.reset();
	}
	inline void connected(unsigned index, bool same, std::uint64_t now, bool replacement = false,
		const std::wstring& device = {}, bool by_slot = false)
	{
		std::lock_guard lock(join_mutex);
		if (index >= joins.size()) return;
		auto& join = joins[index];
		if (lbp_session)
		{
			join.reset();
			if (!index) return;
			join.device = device;
			if (const auto it = confirmed.find(device); it != confirmed.end())
			{
				join.selected = it->second;
				for (auto& user : session_slots)
					if (user == join.selected) user = 0;
				session_slots[index] = join.selected;
			}
			else if (by_slot)
			{
				join.by_slot = true;
				if (replacement && !device.empty()) uwp_pad_activity::mark(uwp_pad_activity::rotated);
			}
			else session_slots[index] = 0;
			// Also track the very first connection, even without a stored
			// slot or Start press. Some localized prompts omit the number.
			join.returned = now + 1;
			return;
		}
		if (!same)
		{
			join.reset();
			if (replacement) join.selected = UINT32_MAX;
		}
		else if (index && join.linked(guests[index].load())) join.returned = now + 1;
	}
	inline void ambiguous_device(const std::wstring& device)
	{
		std::lock_guard lock(join_mutex);
		if (!lbp_session || device.empty()) return;
		if (const auto it = confirmed.find(device); it != confirmed.end())
		{
			for (auto& user : session_slots) if (user == it->second) user = 0;
			confirmed.erase(it);
		}
		for (unsigned p = 0; p < joins.size(); ++p)
			if (joins[p].device == device) { joins[p].reset(); session_slots[p] = 0; }
	}
	inline bool signed_in(unsigned index)
	{
		std::lock_guard lock(join_mutex);
		return index && index < joins.size() && joins[index].linked(guests[index].load());
	}

	inline std::uint64_t now_ms()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	// Explicit reassignment is the only reason to forget a confirmed
	// guest here. A routine refresh must preserve other players' links.
	inline void clear_lbp_choice(unsigned index)
	{
		std::lock_guard lock(join_mutex);
		if (!lbp_session || !index || index >= joins.size()) return;
		auto& join = joins[index];
		const id prior = session_slots[index];
		std::erase_if(confirmed, [&](const auto& entry) {
			return entry.second == prior || (!join.device.empty() && join.device == entry.first);
		});
		session_slots[index] = 0;
		join.pressed = join.returned = 0;
		join.selected = 0;
		join.by_slot = false;
		++join.generation;
	}

	inline void refresh_guests(const bindings& slots)
	{
		std::lock_guard lock(join_mutex);
		for (auto& join : joins) join.pressed = join.returned = 0;
		for (unsigned i = 1; i < slots.size(); ++i)
		{
			const id next = slots[i] == active.load() ? 0 : slots[i];
			if (guests[i].exchange(next) != next && !lbp_session) joins[i].reset();
		}
	}

	inline void begin(const bindings& slots)
	{
		active = slots[0];
		reset_links();
		writes = reads = selections = 0;
		last_write = last_read = last_selected = 0;
		{
			std::lock_guard lock(activity_mutex);
			session_activity.clear();
		}
		refresh_guests(slots);
	}

	inline void record_save(id user)
	{
		if (user && user != active.load()) uwp_pad_activity::note_link(uwp_pad_activity::link::save);
		last_write = user;
		++writes;
		note(user, &activity::writes);
	}
	inline void record_load(id user)
	{
		if (user && user != active.load()) uwp_pad_activity::note_link(uwp_pad_activity::link::load);
		last_read = user;
		++reads;
		note(user, &activity::reads);
	}
	inline void record_selection(id user)
	{
		if (!user) return;
		last_selected = user;
		++selections;
		note(user, &activity::selections);
	}

	inline std::string state_root(const std::string& base, id user)
	{
		// Preserve pre-profile save states at the old path for the original user.
		return user == 1 ? base : base + "profiles/" + folder(user) + "/";
	}

	inline void start_pressed(unsigned index, std::uint64_t now)
	{
		std::lock_guard lock(join_mutex);
		if (index < joins.size()) joins[index].pressed = now + 1;
	}

	struct choice
	{
		id focus{};
		unsigned port = uwp_couch::ports, generation{};
		bool automatic{}, lbp{}, fallback{};
	};

	template <typename List>
	choice choose(id requested, const List& allowed, std::uint64_t now, unsigned number = 0)
	{
		std::lock_guard lock(join_mutex);
		const auto fresh = [now](std::uint64_t stamp)
		{
			return stamp && stamp - 1 <= now && now - (stamp - 1) <= 8000;
		};
		choice result{requested};
		if (lbp_session)
		{
			result.lbp = true;
			// Use LBP's own controller number even when P1 pressed Start,
			// another guest also joined, or the attach event was consumed.
			// Other languages can still use one Start or one arrival.
			unsigned starts = 0, attached = 0, starter = 0, arrival = 0;
			for (unsigned p = 0; p < joins.size(); ++p)
			{
				auto& join = joins[p];
				if (fresh(std::exchange(join.pressed, 0))) { ++starts; starter = p; }
				if (join.returned && join.returned - 1 <= now) { ++attached; arrival = p; }
			}
			const unsigned port = number ? number - 1 : starts ? starter : arrival;
			if (number) uwp_pad_activity::count(uwp_pad_activity::picker::numbered);
			else uwp_pad_activity::mark(uwp_pad_activity::unnumbered);
			if (!port || port >= joins.size() || (!number && (starts ? starts : attached) != 1))
			{
				uwp_pad_activity::mark(uwp_pad_activity::uncertain);
				if (!number) for (auto& join : joins) join.returned = 0;
				return result;
			}
			auto& join = joins[port];
			if (port == 1) uwp_pad_activity::mark(uwp_pad_activity::second);
			if (join.device.empty()) uwp_pad_activity::mark(uwp_pad_activity::no_id);
			join.returned = 0;
			result.port = port;
			result.generation = ++join.generation;
			result.fallback = number && !join.selected && join.by_slot && session_slots[port];
			const id remembered = result.fallback ? session_slots[port] : join.selected;
			const id user = remembered ? remembered : guests[port].load();
			if (!user || user == active || std::find(allowed.begin(), allowed.end(), user) == allowed.end())
			{
				if (remembered) uwp_pad_activity::mark(uwp_pad_activity::unavailable);
				return result;
			}
			if (remembered)
			{
				// Focus is a default cursor. Only an offered, previously
				// confirmed guest can take precedence over that default.
				result.automatic = true;
				result.focus = user;
			}
			else if (!requested || requested == UINT32_MAX) result.focus = user;
			return result;
		}
		unsigned recent = 0;
		for (unsigned port = 0; port < joins.size(); ++port)
		{
			auto& join = joins[port];
			const bool pressed = fresh(std::exchange(join.pressed, 0));
			const bool returned = fresh(std::exchange(join.returned, 0));
			if (!pressed && !returned) continue;
			// A title does not expose which controller requested this
			// picker. Two simultaneous presses are ambiguous, including P1.
			++recent;
			if (!port) continue;
			result.port = port;
			result.generation = join.generation;
			const id user = returned ? join.linked(guests[port].load()) : guests[port].load();
			if (!user || user == active || std::find(allowed.begin(), allowed.end(), user) == allowed.end()) continue;
			if (!requested || requested == UINT32_MAX) result.focus = user;
			if (returned && result.focus == user)
			{
				result.automatic = true;
				for (unsigned p = 1; p < joins.size(); ++p)
					if (p != port && (guests[p] == user || joins[p].selected == user)) result.automatic = false;
			}
		}
		return recent == 1 ? result : choice{requested};
	}

	inline bool complete_choice(choice token, id user)
	{
		std::lock_guard lock(join_mutex);
		if (!token.port || token.port >= joins.size()) return false;
		auto& join = joins[token.port];
		if (join.generation != token.generation)
		{
			if (lbp_session) uwp_pad_activity::mark(uwp_pad_activity::stale);
			return false;
		}
		++join.generation;
		if (lbp_session)
		{
			if (!user || user > max_id || user == active) return false;
			if (token.automatic && (user != token.focus ||
				user != (token.fallback ? session_slots[token.port] : join.selected))) return false;
			// A manual reassignment takes priority over a disconnected
			// guest. Do not let two controllers reclaim the same user.
			for (auto& other : joins)
			{
				if (&other == &join || other.selected != user) continue;
				other.selected = 0;
				++other.generation;
			}
			for (auto& stored : session_slots) if (stored == user) stored = 0;
			session_slots[token.port] = user;
			std::erase_if(confirmed, [user](const auto& item) { return item.second == user; });
			join.selected = user;
			join.by_slot = false;
			if (!join.device.empty()) confirmed[join.device] = user;
			using uwp_pad_activity::picker;
			uwp_pad_activity::count(!token.automatic ? picker::manual : token.fallback ? picker::fallback : picker::matched);
			return true;
		}
		join.selected = user && user <= max_id && user != active ? user : UINT32_MAX;
		return user && user <= max_id && user == join.selected;
	}

	template <typename List>
	id preferred(id requested, const List& allowed, std::uint64_t now)
	{
		return choose(requested, allowed, now).focus;
	}
}
