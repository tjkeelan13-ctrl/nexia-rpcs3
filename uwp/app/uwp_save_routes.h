#pragma once

#include "uwp_profiles.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_save_routes
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using report = std::array<word, 2>;
	constexpr auto relaxed = std::memory_order_relaxed;

	// Live LittleBigPlanet profiles use Game Data. The PS3 SaveData APIs
	// also handle independent exports. Never infer one from the other.
	enum operation : word
	{
		checked = 1, missing_directory = 2, created = 4, directory_error = 8,
		opened_read = 16, opened_write = 32, missing_file = 64, open_error = 128,
		big_read = 256, little_read = 512, big_write = 1024, little_write = 2048,
		synced_after_write = 4096, big_rename = 8192, little_rename = 16384, transfer_error = 32768
	};
	enum detail : word
	{
		p2_configured = 1, other_nonhost = 2, alternate_sku = 4, unresolved_path = 8,
		staged_sync = 16, native_host = 32, native_nonhost = 64, native_p2 = 128,
		native_cancel = 256, fallback_used = 512, fallback_cancel = 1024, host_savedata = 2048,
		nonhost_savedata = 4096, p2_savedata = 8192, nonhost_load = 16384, p2_load = 32768
	};

	// One atomic window keeps simultaneous host and guest observations
	// together. Only bits, no username, ID, filename or profile contents.
	static_assert(std::atomic<wide>::is_always_lock_free);
	inline std::atomic<wide> window{};
	// Session totals survive periodic uploads. Never transfer the local IDs.
	inline std::atomic<word> game_data_events{};
	enum game_data_event : word { reused_directory = 1, publish_failed = 2, published = 4 };
	inline void publish(wide mask)
	{
		if ((window.load(relaxed) & mask) != mask) window.fetch_or(mask, relaxed);
	}
	inline report snapshot(bool consume)
	{
		const auto bits = consume ? window.exchange(0, relaxed) : window.load(relaxed);
		return {static_cast<word>(bits), static_cast<word>(bits >> 32)};
	}

	// A separate, local-only activity view persists across report windows.
	// Match the complete decimal user ID, including imported IDs above 16.
	inline std::array<std::atomic<wide>, uwp_profiles::limit> users{};
	inline word incident_summary()
	{
		word guests_seen = 0, synced = 0, errors = 0;
		const auto host = uwp_profiles::active.load(relaxed);
		for (auto& item : users)
		{
			const auto v = item.load(relaxed);
			if (!(v >> 32)) continue;
			if (v & (directory_error | open_error | transfer_error)) ++errors;
			if ((v >> 32) == host) continue;
			if (v & (little_read | little_write | little_rename)) ++guests_seen;
			if (v & synced_after_write) ++synced;
		}
		return guests_seen | (synced << 8) | (errors << 16) | (game_data_events.load(relaxed) << 24);
	}
	inline void reset_session()
	{
		game_data_events.store(0, relaxed);
		for (auto& item : users) item.store(0, relaxed);
		window.store(0, relaxed);
	}
	inline word local_activity(word user)
	{
		if (user)
			for (auto& item : users)
			{
				const auto bits = item.load(relaxed);
				if (bits >> 32 == user) return static_cast<word>(bits);
			}
		return 0;
	}
	inline word activity_for(word user) { return local_activity(user) & 65535u; }
	inline word progress_updates(word user) { return local_activity(user) >> 16; }

	// The local count lets a family compare each profile before and after
	// a level. One game save may perform many writes or rename a new file.
	inline void remember(word user, word events)
	{
		for (auto& item : users)
		{
			auto bits = item.load(relaxed);
			while (!bits || bits >> 32 == user)
			{
				auto next = bits | (wide{user} << 32) | (events & 65535u);
				if ((events & (little_write | little_rename)) && ((bits >> 16) & 65535u) < 65535u)
					next += 65536u;
				if (next == bits || item.compare_exchange_weak(bits, next, relaxed)) return;
			}
		}
	}

	inline word player_two()
	{
		const auto user = uwp_profiles::guests[1].load(relaxed);
		return user && user != uwp_profiles::active.load(relaxed) ? user : 0;
	}
	inline void flags(word bits)
	{
		publish(wide{bits | (player_two() ? word{p2_configured} : 0u)} << 48);
	}
	inline void selection(word user, bool fallback = false)
	{
		word bits = fallback ? word{fallback_used} : 0u;
		if (!user) bits |= native_cancel | (fallback ? word{fallback_cancel} : 0u);
		else if (user == uwp_profiles::active.load(relaxed)) bits |= native_host;
		else bits |= native_nonhost | (user == player_two() ? word{native_p2} : 0u);
		flags(bits);
	}
	inline void savedata(word user, bool wrote)
	{
		if (!user) return;
		if (user == uwp_profiles::active.load(relaxed))
		{
			if (wrote) flags(host_savedata);
			return;
		}
		word bits = wrote ? nonhost_savedata : nonhost_load;
		if (user == player_two()) bits |= wrote ? p2_savedata : p2_load;
		flags(bits);
	}

	struct route
	{
		word user{};
		bool little{}, alias{};

		void note(word events) const
		{
			if (!user || !events) return;
			const auto second = player_two();
			const bool host = user == uwp_profiles::active.load(relaxed);
			const bool p2 = user == second;
			word extra = second ? word{p2_configured} : 0u;
			if (alias) extra |= alternate_sku;
			if (!p2 && !host) extra |= other_nonhost;
			publish((wide{extra} << 48) | (wide{p2 ? events : 0u} << 32) |
				(wide{events} << (host ? 0 : 16)));
			remember(user, events);
		}

		void transfer(bool read, wide wanted, wide done, bool error = false) const
		{
			if (!user || !wanted) return;
			// EOF and short reads are permitted. A short write is significant.
			if (error || (!read && done != wanted)) note(transfer_error);
			else if (done) note(read ? (little ? little_read : big_read) : (little ? little_write : big_write));
		}
	};

	inline route identify(unsigned game, std::string_view title, std::string_view path, bool directory = false)
	{
		constexpr std::string_view root = "/dev_hdd0/game/";
		if (game < 1 || game > 3 || title.size() != 9 || !path.starts_with(root)) return {};
		path.remove_prefix(root.size());
		if (path.size() < 14 || path.substr(9, 5) != "_USER") return {};
		const auto sku = path.substr(0, 9);
		const bool alias = title != sku;
		if (alias && !(game == 2 && title == "BCUS98372" && sku == "BCUS98245") &&
			!(game == 1 && title == "BCUS98208" && sku == "BCUS98148"))
		{
			flags(unresolved_path);
			return {};
		}

		path.remove_prefix(14);
		const auto sep = path.find('/');
		const auto digits = path.substr(0, sep);
		word user = 0;
		if (!digits.empty() && digits.size() <= 8 && digits.find_first_not_of("0123456789") == digits.npos)
			for (char c : digits) user = user * 10 + (c - '0');
		if (!user)
		{
			flags(unresolved_path);
			return {};
		}
		if (directory) return sep == path.npos ? route{user, false, alias} : route{};
		if (sep == path.npos) return {};
		path.remove_prefix(sep);
		constexpr std::string_view small = "/USRDIR/littlefart", large = "/USRDIR/bigfart";
		const bool little = path.starts_with(small);
		if (!little && !path.starts_with(large)) return {};
		path.remove_prefix(little ? small.size() : large.size());
		// The suffix is a file generation, not the owner. Temporary names
		// only count after a successful rename to a numbered live file.
		if (path.empty() || path.size() > 10 || path.find_first_not_of("0123456789") != path.npos)
		{
			flags(unresolved_path);
			return {};
		}
		return {user, little, alias};
	}

	// The game may exclude the host. A missing overlay never grants
	// permission to select a different profile from its allowed list.
	// No fabricated button press or manual confirmation is recorded.
	template<class List>
	word fallback_owner(uwp_profiles::choice choice, unsigned number, const List& allowed)
	{
		using namespace uwp_profiles;
		const auto offered = [&](word user)
		{
			return user && user <= max_id && std::find(allowed.begin(), allowed.end(), user) != allowed.end();
		};
		std::lock_guard lock(join_mutex);
		const auto host = active.load(relaxed);
		if (choice.lbp != lbp_session) return 0;
		if (choice.lbp && (number > 1 || choice.port < joins.size()))
		{
			const auto port = choice.port;
			if (!port || port >= joins.size() || (number && number != port + 1)) return 0;
			const auto& join = joins[port];
			if (choice.generation != join.generation || !offered(choice.focus) || choice.focus == host) return 0;
			const auto confirmed_user = choice.fallback ? session_slots[port] : join.selected;
			if (choice.automatic) return confirmed_user == choice.focus ? choice.focus : 0;
			if (!number || confirmed_user || guests[port].load(relaxed) != choice.focus) return 0;
			for (unsigned i = 1; i < joins.size(); ++i)
				if (i != port && (joins[i].selected == choice.focus || guests[i].load(relaxed) == choice.focus)) return 0;
			return choice.focus;
		}
		return offered(host) ? host : 0;
	}

	// LBP2 Special Edition can use either its own ID or the original disc's
	// Game Data root. Restrict reuse to a complete destination and an empty
	// staging directory. A staged guest file must never be silently ignored.
	inline constexpr bool reusable_root(std::string_view title, std::string_view folder, word owner)
	{
		if (title != "BCUS98372") return false;
		if (!owner) return folder == title || folder == "BCUS98245";
		if (!folder.starts_with("BCUS98372_USER") && !folder.starts_with("BCUS98245_USER")) return false;
		folder.remove_prefix(14);
		if (folder.empty() || folder.size() > 8) return false;
		word parsed = 0;
		for (char digit : folder)
		{
			if (digit < '0' || digit > '9') return false;
			parsed = parsed * 10 + (digit - '0');
		}
		return parsed == owner;
	}

	template<class Dir>
	bool empty_game_data_stage(const Dir& root, const Dir& content)
	{
		if (!root || !content) return false;
		bool found = false;
		for (const auto& entry : root)
		{
			if (entry.name == "." || entry.name == "..") continue;
			if (!entry.is_directory || entry.name != "USRDIR" || found) return false;
			found = true;
		}
		for (const auto& entry : content)
			if (entry.name != "." && entry.name != "..") return false;
		return found;
	}

	// The firmware grants permission to update existing Game Data on a
	// check. A read-only check must not replace a more recent PARAM.SFO.
	// New/staged data is published independently of this flag.
	struct metadata_update
	{
		std::atomic<bool> dirty{};

		void mark() { dirty.store(true, relaxed); }
		void reset() { dirty.store(false, relaxed); }
		bool needed(bool writable) const { return writable && dirty.load(relaxed); }
	};

	template<class Pending, class Data>
	bool publish_metadata(Pending& temp, const Data& data, bool overwrite)
	{
		return temp.file && temp.file.write(data.data(), data.size()) == data.size() && temp.commit(overwrite);
	}

	// The staged Game Data directory is a host path supplied by VFS.
	// Require a component boundary and ignore sibling prefixes.
	inline constexpr bool inside_stage(std::string_view stage, std::string_view file)
	{
		const auto slash = [](char c) { return c == '/' || c == '\\'; };
		while (!stage.empty() && slash(stage.back())) stage.remove_suffix(1);
		if (stage.empty() || file.size() <= stage.size() + 1 || !slash(file[stage.size()])) return false;
		for (std::size_t n = 0; n < stage.size(); ++n)
			if (stage[n] != file[n] && !(slash(stage[n]) && slash(file[n]))) return false;
		return true;
	}
}
