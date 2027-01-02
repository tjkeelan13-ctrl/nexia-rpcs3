#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace uwp_savedata
{
	struct file
	{
		std::string name;
		std::uint64_t size{};
		std::int64_t modified{};

		bool operator==(const file&) const = default;
	};

	struct entry
	{
		std::string folder;
		unsigned slot{}; // Zero identifies the live folder.
		std::uint64_t bytes{};
		std::int64_t modified{}; // Latest game file timestamp, not the time of the copy.
	};

	struct result
	{
		bool success{};
		unsigned slot{}; // Backup created, including the previous live save during restore.
		std::string error;
	};

	inline std::string uppercase(std::string text)
	{
		for (auto& c : text)
			if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
		return text;
	}

	// A save name is a single PS3 directory component. Reject DOS device
	// names and aliases even when the target drive happens to allow them.
	inline bool valid_name(std::string_view name, bool folder)
	{
		if (name.empty() || name.size() > (folder ? 31u : 255u) || name.back() == '.') return false;
		for (const char c : name)
			if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') &&
				c != '-' && c != '_' && (folder || c != '.')) return false;
		const auto stem = uppercase(std::string(name.substr(0, name.find('.'))));
		return stem != "CON" && stem != "PRN" && stem != "AUX" && stem != "NUL" &&
			!(stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) &&
				stem.back() >= '0' && stem.back() <= '9');
	}

	// A hint for games that leave SUB_TITLE blank or use the mission
	// name. Never use a label to select a slot, filter a game list or
	// authorize a restore. No extra files are written into PS3 saves.
	struct autosave_hints
	{
		std::mutex mutex;
		std::set<std::string> slots;

		static std::string key(std::string base, const std::string& folder)
		{
			std::replace(base.begin(), base.end(), '\\', '/');
			while (!base.empty() && base.back() == '/') base.pop_back();
			return base + "/" + folder;
		}

		void commit(const std::string& base, const std::string& folder, bool automatic)
		{
			const auto path = key(base, folder);
			std::lock_guard lock(mutex);
			if (!automatic) slots.erase(path);
			else if (slots.size() < 1024) slots.emplace(path);
		}

		bool known(const std::string& base, const std::string& folder)
		{
			std::lock_guard lock(mutex);
			return slots.contains(key(base, folder));
		}
	};
	inline autosave_hints recent;

	// Use the game's own persisted labels on subsequent launches. Match
	// an explicit token, never an arbitrary occurrence of "auto" in a title.
	inline bool says_autosave(std::string_view value)
	{
		const auto s = uppercase(std::string(value));
		const auto letter = [](char c) { return c >= 'A' && c <= 'Z'; };
		for (auto pos = s.find("AUTO"); pos != std::string::npos; pos = s.find("AUTO", pos + 1))
		{
			if (pos && letter(s[pos - 1])) continue;
			auto end = pos + 4;
			if (end < s.size() && (s[end] == ' ' || s[end] == '-' || s[end] == '_')) ++end;
			if (s.compare(end, 4, "SAVE") == 0 && (end + 4 == s.size() || !letter(s[end + 4]))) return true;
		}
		return false;
	}

	inline std::string clean_label(std::string_view text)
	{
		if (text.size() > 256) return {};
		std::string out;
		bool space = false;
		for (const unsigned char c : text)
		{
			if (c <= 32 || c == 127) { space = !out.empty(); continue; }
			if (space) out += ' ';
			space = false;
			out += static_cast<char>(c);
		}
		return out;
	}

	struct presentation
	{
		std::string title, subtitle;
		bool automatic{};
	};

	inline presentation describe(std::string_view title, std::string_view subtitle, const std::string& folder, bool known)
	{
		presentation p{clean_label(title), clean_label(subtitle)};
		const bool explicit_label = says_autosave(p.title) || says_autosave(p.subtitle);
		p.automatic = known || explicit_label || says_autosave(folder);
		if (p.title.empty()) p.title = folder;
		if (p.subtitle == p.title) p.subtitle.clear();
		if (p.automatic && !explicit_label)
			p.subtitle = p.subtitle.empty() ? "Autosave" : "Autosave  /  " + p.subtitle;
		return p;
	}

	inline unsigned number(std::string_view name)
	{
		if (name.empty() || name.front() == '0') return 0;
		unsigned n = 0;
		for (const char c : name)
		{
			if (c < '0' || c > '9') return 0;
			const unsigned digit = c - '0';
			if (n > ((std::numeric_limits<unsigned>::max)() - digit) / 10) return 0;
			n = n * 10 + digit;
		}
		return n;
	}

	// The caller selects a single profile and checks all ancestors of
	// these same-volume roots. Both end in '/'. Keep staging outside
	// guest-visible savedata, even if the app exits during a copy.
	template<class Disk>
	struct store
	{
		Disk disk;
		std::string live, archive;

	private:
		using inventory = std::vector<file>;
		static constexpr std::string_view pending = ".writing-";

		bool root_ok(const std::string& root) const
		{
			return root.size() > 1 && root.back() == '/' && disk.plain_dir(root.substr(0, root.size() - 1));
		}

		std::optional<inventory> inspect(const std::string& path, const std::string& folder, entry* details = nullptr) const
		{
			if (!disk.plain_dir(path)) return {};
			auto items = disk.files(path);
			if (!items || items->empty()) return {};
			std::sort(items->begin(), items->end(), [](const file& a, const file& b) { return a.name < b.name; });
			std::set<std::string> seen;
			std::uint64_t bytes = 0;
			auto modified = items->front().modified;
			bool metadata = false;
			for (const auto& item : *items)
			{
				if (!valid_name(item.name, false) || !seen.emplace(uppercase(item.name)).second ||
					item.size > UINT64_MAX - bytes) return {};
				if (item.name == "PARAM.SFO") metadata = item.size && item.size <= (1u << 20);
				bytes += item.size;
				modified = (std::max)(modified, item.modified);
			}
			if (!metadata || !disk.valid_sfo(path, folder)) return {};
			if (details)
			{
				details->bytes = bytes;
				details->modified = modified;
			}
			return items;
		}

		unsigned next_slot(const std::string& group) const
		{
			unsigned last = 0;
			for (const auto& name : disk.subdirs(group))
			{
				std::string_view id = name;
				if (id.starts_with(pending)) id.remove_prefix(pending.size());
				last = (std::max)(last, number(id));
			}
			return last + 1; // Wrap to zero disables allocation.
		}

		bool copy(const std::string& source, const std::string& stage, const std::string& folder,
			const inventory& original) const
		{
			for (const auto& item : original)
				if (!disk.copy_checked(source + "/" + item.name, stage + "/" + item.name, item)) return false;

			// The adapter checks bytes. Detect additions, removals and changes
			// to the source while copying. Some drives round destination times.
			const auto copied = inspect(stage, folder);
			return copied && std::equal(original.begin(), original.end(), copied->begin(), copied->end(),
				[](const file& a, const file& b) { return a.name == b.name && a.size == b.size; }) &&
				inspect(source, folder) == original;
		}

		result transfer(const std::string& folder, unsigned from) const
		{
			if (!valid_name(folder, true) || live == archive || !root_ok(live) || !root_ok(archive))
				return {false, 0, "Check the selected profile and game drive."};

			const auto current = live + folder;
			const auto group = archive + folder;
			if (from && !disk.plain_dir(group)) return {false, 0, "Backup folder unavailable."};
			const auto source = from ? group + "/" + std::to_string(from) : current;
			const auto original = inspect(source, folder);
			if (!original) return {false, 0, "The selected save is unavailable, incomplete or unsupported."};
			if (!from && disk.absent(group) && !disk.mkdir(group))
				return {false, 0, "Could not create the backup folder."};
			if (!disk.plain_dir(group)) return {false, 0, "Backup folder unavailable."};
			const auto slot = next_slot(group);
			const auto target = group + "/" + std::to_string(slot);
			const auto stage = group + "/" + std::string(pending) + std::to_string(slot);
			if (!slot || !disk.absent(target) || !disk.mkdir(stage) || !disk.plain_dir(stage))
				return {false, 0, "Could not reserve a new backup slot."};

			// Cleanup only a new, exclusively created stage. Never reuse or
			// delete an interrupted transfer or a numbered backup.
			struct cleanup
			{
				const store& owner;
				const std::string& group;
				const std::string& stage;
				bool published{};
				~cleanup()
				{
					if (!published && owner.root_ok(owner.archive) && owner.disk.plain_dir(group))
						owner.disk.remove_tree(stage);
				}
			} guard{*this, group, stage};
			if (!copy(source, stage, folder, *original) || !root_ok(live) || !root_ok(archive) || !disk.plain_dir(group))
				return {false, 0, "Copy verification failed. Check free space and wait for any game saves to finish."};
			if (!from)
			{
				if (!disk.rename_dir(stage, target)) return {false, 0, "Could not publish the backup."};
				guard.published = true;
				return {true, slot, {}};
			}

			// Only the stopped-game action can restore. Move the entire live
			// folder into a new recovery slot before exposing the staged copy.
			const bool preserve = !disk.absent(current);
			if (preserve && (!inspect(current, folder) || !disk.rename_dir(current, target)))
				return {false, 0, "Could not preserve the current save. Restore cancelled."};
			if (!disk.rename_dir(stage, current))
			{
				if (preserve && !disk.rename_dir(target, current))
					return {false, slot, "Restore interrupted. Recover your previous save from backup " + std::to_string(slot) + " before playing."};
				return {false, 0, "Restore failed. The previous save is unchanged."};
			}
			guard.published = true;
			return {true, preserve ? slot : 0, {}};
		}

	public:
		std::vector<entry> list_saves() const
		{
			std::vector<entry> out;
			if (!root_ok(live)) return out;
			for (const auto& folder : disk.subdirs(live))
			{
				entry e{folder};
				if (valid_name(folder, true) && inspect(live + folder, folder, &e)) out.push_back(e);
			}
			std::sort(out.begin(), out.end(), [](const entry& a, const entry& b)
			{
				return a.modified != b.modified ? a.modified > b.modified : a.folder < b.folder;
			});
			return out;
		}

		std::vector<entry> list_backups() const
		{
			std::vector<entry> out;
			if (!root_ok(archive)) return out;
			for (const auto& folder : disk.subdirs(archive))
			{
				const auto group = archive + folder;
				if (!valid_name(folder, true) || !disk.plain_dir(group)) continue;
				for (const auto& name : disk.subdirs(group))
				{
					entry e{folder, number(name)};
					if (e.slot && inspect(group + "/" + name, folder, &e)) out.push_back(e);
				}
			}
			std::sort(out.begin(), out.end(), [](const entry& a, const entry& b)
			{
				return a.folder == b.folder ? a.slot > b.slot : a.folder < b.folder;
			});
			return out;
		}

		result backup(const std::string& folder) const { return transfer(folder, 0); }
		result restore(const std::string& folder, unsigned slot) const
		{
			if (!slot) return {false, 0, "Select a numbered backup."};
			return transfer(folder, slot);
		}
	};
}
