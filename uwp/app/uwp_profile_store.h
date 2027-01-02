#pragma once

#include "uwp_profiles.h"
#include <map>

// File operations are supplied by the shell. Tests exercise the same save
// ownership rules on a temporary disk without starting a game or logging in.
namespace uwp_profiles
{
	struct account
	{
		std::string name;
		unsigned saves{};
	};

	struct catalog
	{
		std::map<id, account> users;
		bindings slots = original;
		bool valid = false;

		std::string name(id user) const
		{
			if (!user) return "Guest";
			const auto it = users.find(user);
			return it == users.end() ? "Unavailable" : it->second.name;
		}

		bool name_taken(const std::string& proposed, id except = 0) const
		{
			const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : int(c); };
			for (const auto& [user, info] : users)
				if (user != except && std::equal(info.name.begin(), info.name.end(), proposed.begin(), proposed.end(),
					[&](char a, char b) { return lower(a) == lower(b); })) return true;
			return false;
		}
	};

	template <class Disk>
	struct store
	{
		Disk disk;
		std::string home;
		std::string config; // outside the emulated filesystem, on the same drive

		std::string path(id user) const { return home + folder(user) + "/"; }

		std::optional<bindings> load() const
		{
			if (!disk.directory(home)) return {};
			const auto raw = disk.read(config, max_binding_bytes);
			if (!raw && !disk.absent(config)) return {};
			auto slots = raw ? decode(*raw) : std::optional<bindings>(original);
			if (!slots) return {};
			// Never silently redirect a missing account to someone else's saves.
			for (auto& user : *slots)
			{
				if (!user) continue;
				const auto dir = path(user);
				if (disk.read(dir + "localusername", 64) && disk.directory(dir + "savedata")) continue;
				if (user == slots->front()) return {};
				user = 0;
			}
			return slots;
		}

		catalog scan() const
		{
			catalog result;
			if (auto slots = load())
			{
				result.slots = *slots;
				result.valid = true;
			}
			for (const auto& entry : disk.subdirs(home))
			{
				const id user = parse_id(entry);
				if (!user) continue;
				const auto dir = path(user);
				const auto name = disk.read(dir + "localusername", 64);
				if (!name) continue;
				// Disallow control characters and invalid text from a removable
				// drive in the menu. Keep the original username file unchanged.
				const bool printable = !name->empty() && name->find_first_not_of(
					"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 _-.") == std::string::npos;
				auto& info = result.users[user];
				info.name = printable ? *name : "User " + entry;
				for (const auto& save : disk.subdirs(dir + "savedata/"))
					if (!save.empty() && save.front() != '.' && disk.file(dir + "savedata/" + save + "/PARAM.SFO"))
						++info.saves;
			}
			return result;
		}

		bool rename(const catalog& known, id user, const std::string& name) const
		{
			if (!user || user > max_id || !known.users.contains(user) || !valid_name(name) || known.name_taken(name, user))
				return false;
			const auto file = path(user) + "localusername";
			if (!disk.read(file, 64)) return false;
			return disk.write(file, name, true);
		}

		std::optional<id> create(const catalog& known, const std::string& name) const
		{
			if (!valid_name(name) || known.name_taken(name) || known.users.size() >= limit) return {};
			const auto user = free_id([&](id n) { return !disk.absent(home + folder(n)); });
			if (!user) return {};
			const auto dir = path(user);
			// A fresh directory must be created exclusively. Publish its username
			// last. Never delete, adopt or empty a partially created directory.
			if (!disk.mkdir(home + folder(user))) return {};
			for (auto sub : {"savedata", "trophy", "exdata"})
				if (!disk.mkdir(dir + sub)) return {};
			if (!disk.write(dir + "localusername", name, false)) return {};
			return user;
		}

		// Reset only native savedata. Move it out of the guest-visible directory
		// rather than recursively deleting user files. Account, trophies, licenses,
		// other users and caches are deliberately not touched.
		struct reset_result
		{
			bool success{};
			std::string backup;
		};

		reset_result reset_savedata(const catalog& known, id user) const
		{
			if (!known.valid || !user || user > max_id || !known.users.contains(user))
				return {};
			const auto dir = path(user);
			const auto source = dir + "savedata";
			if (!disk.read(dir + "localusername", 64) || !disk.directory(source))
				return {};
			for (unsigned n = 1; n <= 1000; ++n)
			{
				const auto name = "savedata.nexia-backup-" + std::to_string(n);
				const auto backup = dir + name;
				if (!disk.absent(backup)) continue;
				if (!disk.rename_dir(source, backup)) return {};
				if (disk.mkdir(source)) return {true, name};
				// Never delete the archive, even if recreating the directory fails.
				if (disk.rename_dir(backup, source)) return {};
				return {false, name};
			}
			return {};
		}

		struct delete_result
		{
			bool success{};
			std::string pending;
			bool fresh{};
		};

		// Called only after confirmation with emulation stopped. Stage on the
		// same volume, and never remove anything until fresh savedata exists.
		// A failed cleanup may be partial. Report it and never retry a stale
		// quarantine from another operation or touch reset backups.
		delete_result delete_savedata(const catalog& known, id user) const
		{
			if (!known.valid || !user || user > max_id || !known.users.contains(user) ||
				home.size() < 2 || home.back() != '/' || !disk.plain_dir(home.substr(0, home.size() - 1)))
				return {};
			const auto dir = path(user);
			const auto source = dir + "savedata";
			if (!disk.plain_dir(home + folder(user)) || !disk.plain_dir(source) ||
				disk.read(dir + "localusername", 64) != known.name(user) || load() != known.slots)
				return {};
			for (unsigned n = 1; n <= 1000; ++n)
			{
				const auto name = "savedata.nexia-delete-" + std::to_string(n);
				const auto pending = dir + name;
				if (!disk.absent(pending)) continue;
				if (!disk.rename_dir(source, pending)) return {};
				if (!disk.mkdir(source))
				{
					if (disk.rename_dir(pending, source)) return {};
					return {false, name, false};
				}
				if (!disk.plain_dir(source) || !disk.plain_dir(pending) ||
					!disk.remove_tree(pending) || !disk.absent(pending))
					return {false, name, true};
				return {true, {}, true};
			}
			return {};
		}

		bool save(const bindings& slots) const
		{
			if (decode(encode(slots)) != slots) return false;
			for (id user : slots)
			{
				if (!user) continue;
				const auto dir = path(user);
				if (!disk.read(dir + "localusername", 64)) return false;
				// Imported users may have a username but no data yet.
				for (auto sub : {"savedata", "trophy", "exdata"})
					if (!disk.directory(dir + sub) && !disk.mkdir(dir + sub)) return false;
			}
			return disk.write(config, encode(slots), true);
		}
	};
}
