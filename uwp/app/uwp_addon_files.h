#pragma once

#include "uwp_addon_scan.h"
#include "uwp_game_uninstall.h"
#include <map>
#include <set>

#ifdef _WIN32
#include "uwp_game_uninstall_win.h"
#include "Utilities/File.h"
#endif

namespace uwp_addon
{
	struct installed_pack
	{
		std::string id;
		bool disabled{}, manageable{};
		std::string path;
		uwp_game_uninstall::identity stamp;
		bool operator==(const installed_pack&) const = default;
	};

	namespace files
	{
		using uwp_game_uninstall::entry;
		using uwp_game_uninstall::identity;
		using uwp_game_uninstall::leaf;

		inline constexpr std::string_view suffix = ".nexia-off";
		enum class status { absent, pinned, unsafe };

		// Only direct children of the dedicated game-data tree. Do not
		// descend into a game installation, a user profile, or a save.
		template <class Disk>
		std::vector<installed_pack> scan(Disk& disk, const std::string& hdd, std::string_view serial)
		{
			if (serial.size() != 9 || serial.substr(0, 4).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != serial.npos ||
				serial.substr(4).find_first_not_of("0123456789") != serial.npos ||
				hdd.size() < 3 || hdd.size() > 2048 || hdd[0] < 'A' || hdd[0] > 'Z' || hdd.substr(1, 2) != ":/" ||
				(hdd.substr(3) != "RPCS3/dev_hdd0/" && !hdd.ends_with("/LocalState/rpcs3/dev_hdd0/"))) return {};

			for (std::size_t i = 3; i < hdd.size();)
			{
				const auto end = hdd.find('/', i);
				if (!leaf(std::string_view(hdd).substr(i, end - i)) ||
					disk.pin(hdd.substr(0, end)) != status::pinned) return {};
				i = end + 1;
			}
			if (disk.pin(hdd + "game") != status::pinned) return {};

			std::map<std::string, installed_pack> found;
			bool complete = true;
			auto visit = [&](std::string_view title)
			{
				const auto root = hdd + "game/" + std::string(title) + "DLC0";
				const auto dir = root + "/USRDIR";
				const auto parent = disk.pin(root);
				if (parent == status::absent) return;
				std::vector<entry> entries;
				if (parent != status::pinned || disk.pin(dir) != status::pinned ||
					!disk.list(dir, entries) || entries.size() > 4096)
				{
					complete = false;
					return;
				}
				std::set<std::string_view> names;
				for (const auto& e : entries) names.insert(e.name);
				for (const auto& e : entries)
				{
					if (e.directory || !leaf(e.name))
					{
						complete = false;
						continue;
					}
					std::string_view name(e.name);
					const bool disabled = name.ends_with(suffix);
					if (disabled) name.remove_suffix(suffix.size());
					if (name.size() <= 5) continue;
					std::string ext(name.substr(name.size() - 5));
					for (char& c : ext) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
					if (ext != ".edat") continue;
					if (!leaf(name) || name.size() + suffix.size() > 255)
					{
						complete = false;
						continue;
					}
					installed_pack pack;
					pack.disabled = disabled;
					pack.path = dir + "/" + e.name;
					if (!disk.inspect(pack))
					{
						complete = false;
						continue;
					}
					if (!compatible(serial, pack.id)) continue;
					// A reinstall can reuse a filename with a different ID.
					if (disabled ? names.contains(name) : names.contains(e.name + std::string(suffix)))
						pack.manageable = false;
					// If a full pack spans multiple files or a disabled
					// copy was reinstalled, never select one at random.
					auto [it, added] = found.emplace(pack.id, pack);
					if (!added)
					{
						it->second.manageable = false;
						it->second.disabled &= disabled;
					}
				}
			};
			visit(serial);
			if (serial == "BCUS98208") visit("BCUS98148");
			if (serial == "BCUS98372") visit("BCUS98245");

			std::vector<installed_pack> result;
			for (auto& [id, pack] : found)
			{
				pack.manageable &= complete;
				result.push_back(std::move(pack));
			}
			return result;
		}

		template <class Disk>
		bool toggle(Disk& disk, const std::string& hdd, std::string_view serial, const installed_pack& wanted, bool enabled)
		{
			if (!wanted.manageable || wanted.disabled != enabled || !compatible(serial, wanted.id)) return false;
			for (const auto& pack : scan(disk, hdd, serial))
			{
				if (pack != wanted) continue;
				const auto to = enabled ? pack.path.substr(0, pack.path.size() - suffix.size()) : pack.path + std::string(suffix);
				return disk.move(pack, to);
			}
			return false;
		}

#ifdef _WIN32
		struct host_disk
		{
			using win = uwp_game_uninstall::windows_disk;
			std::vector<std::unique_ptr<win::item>> parents;

			status pin(const std::string& path)
			{
				fs::stat_t info{};
				if (!fs::get_stat(path, info)) return fs::g_tls_error == fs::error::noent ? status::absent : status::unsafe;
				if (info.is_symlink || !info.is_directory) return status::unsafe;
				auto handle = win::open(path, true, false);
				if (!handle || (!parents.empty() && parents.front()->stamp.volume != handle->stamp.volume)) return status::unsafe;
				parents.push_back(std::move(handle));
				return status::pinned;
			}

			static bool list(const std::string& path, std::vector<entry>& entries)
			{
				return win::list(path, entries);
			}

			static bool single_file(const win::item& f)
			{
				BY_HANDLE_FILE_INFORMATION info{};
				return GetFileInformationByHandle(f.file, &info) && info.nNumberOfLinks == 1 &&
					!(info.dwFileAttributes & (FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_SYSTEM |
						FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY));
			}

			bool inspect(installed_pack& pack) const
			{
				const auto f = win::open(pack.path, false, false);
				if (!f || f->stamp.volume != parents.front()->stamp.volume || f->stamp.bytes < 0x100) return false;
				fs::stat_t info{};
				if (!fs::get_stat(pack.path, info) || info.is_directory || info.is_symlink) return false;
				fs::file file{pack.path};
				char header[128];
				if (!file || file.read(header, sizeof(header)) != sizeof(header)) return false;
				pack.id = edat_id({header, sizeof(header)});
				pack.stamp = f->stamp;
				pack.manageable = info.is_writable && pack.stamp.file != 0 && single_file(*f);
				return !pack.id.empty();
			}

			static bool move(const installed_pack& pack, const std::string& to)
			{
				// Keep each ancestor pinned throughout the rescan and rename.
				// The no-overwrite operation must also reject a late collision.
				if (fs::exists(to) || fs::g_tls_error != fs::error::noent) return false;
				{
					// MoveFile needs our non-share-delete source handle closed.
					const auto f = win::open(pack.path, false, true);
					if (!f || f->stamp != pack.stamp || !single_file(*f)) return false;
				}
				return fs::rename(pack.path, to, false);
			}
		};
#endif
	}

#ifdef _WIN32
	inline std::vector<installed_pack> scan_installed(const std::string& hdd, std::string_view serial)
	{
		files::host_disk disk;
		return files::scan(disk, hdd, serial);
	}

	inline bool set_enabled(const std::string& hdd, std::string_view serial, const installed_pack& pack, bool enabled)
	{
		files::host_disk disk;
		return files::toggle(disk, hdd, serial, pack, enabled);
	}
#endif
}
