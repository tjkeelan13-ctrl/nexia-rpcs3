#pragma once

#include "uwp_addon_files.h"
#include <utility>
#ifdef RPCS3_UWP
#include "Crypto/unpkg.h"
#endif

namespace uwp_addon::collection
{
	using inventory = std::vector<std::pair<std::string, std::string>>;

	// Only the editions recognized by the Xbox LBP1/2 catalog and updater.
	inline unsigned game(std::string_view serial)
	{
		if (serial == "BCUS98148" || serial == "BCUS98208" || serial == "BCES00141" ||
			serial == "BCES00611" || serial == "NPUA80472" || serial == "NPEA00241") return 1;
		if (serial == "BCUS98245" || serial == "BCUS98372" || serial == "BCES00850" ||
			serial == "BCES01086" || serial == "BCES01345" || serial == "BCES01346" || serial == "BCES01693" ||
			serial == "BCES01694" || serial == "NPUA80662" || serial == "NPEA00324" || serial == "NPEA00437") return 2;
		return 0;
	}

	struct assessment
	{
		std::string error, serial, package, hdd;
		std::uint64_t bytes{};
		std::size_t count{};
		inventory entries;

		bool operator==(const assessment&) const = default;
		bool multiple() const { return count > 1; }
		std::string summary() const
		{
			const bool us = serial.starts_with("BCUS") || serial.starts_with("NPUA");
			return std::string(game(serial) == 1 ? "LittleBigPlanet" : "LittleBigPlanet 2") +
				" DLC collection  ·  " + (us ? "US" : "Europe") + "  ·  " + serial +
				"\n" + std::to_string(count) + " EDAT files";
		}
	};

	inline std::string lower(std::string s)
	{
		for (auto& ch : s) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
		return s;
	}

	// A single EDAT is still a package with arbitrary other entries. Check
	// the entire inventory before creating files, including on Xbox's
	// case-insensitive drives. A separate DLC folder has its own PARAM.SFO.
	inline bool safe_entry(std::string_view path, bool separate)
	{
		if (path.empty()) return false;
		while (!path.empty())
		{
			const auto slash = path.find('/');
			const auto part = path.substr(0, slash);
			if (!uwp_game_uninstall::leaf(part) || part.find('~') != part.npos) return false;
			const auto name = lower(std::string(part));
			if (name == "eboot.bin" || name == "eboot.bin.orig" || name.ends_with(files::suffix) ||
				(!separate && name == "param.sfo")) return false;
			if (slash == path.npos) break;
			path.remove_prefix(slash + 1);
		}
		return true;
	}

	// An empty scan can also mean the drive was disconnected or a directory
	// was unsafe. Check directory existence separately before accepting it.
	template <class Disk>
	std::string compare(Disk& disk, const assessment& report)
	{
		using files::status;
		using uwp_game_uninstall::leaf;
		constexpr auto unsafe = "Could not safely check the DLC folder. Reconnect the drive and check the files.";
		constexpr auto invalid = "This collection includes an unsupported path, file or region. No files were installed.";
		constexpr auto overlap = "This collection overlaps existing or disabled DLC. Install only the missing add-ons individually.";
		const auto& hdd = report.hdd;
		if (hdd.size() < 3 || hdd.size() > 2048 || hdd[0] < 'A' || hdd[0] > 'Z' || hdd.substr(1, 2) != ":/" ||
			(hdd.substr(3) != "RPCS3/dev_hdd0/" && !hdd.ends_with("/LocalState/rpcs3/dev_hdd0/"))) return unsafe;

		std::set<std::string> paths, ids;
		for (const auto& [name, id] : report.entries)
		{
			const auto path = lower(name);
			if (!paths.insert(path).second) return invalid;
			if ((name == "USRDIR/" || name == "PARAM.SFO" || name == "ICON0.PNG" || name == "ICON1.PAM" ||
				name == "PS3LOGO.DAT") && id.empty()) continue;
			if (!name.starts_with("USRDIR/") || !path.ends_with(".edat") || !valid_id(id) ||
				id.substr(7, 9) != report.serial || id.substr(0, 6) != report.package.substr(0, 6)) return invalid;
			const auto filename = std::string_view(name).substr(7);
			if (filename.size() <= 5 || filename.size() + files::suffix.size() > 255 || !leaf(filename) ||
				std::any_of(filename.begin(), filename.end(), [](unsigned char c) { return c >= 127 || c == '~'; })) return invalid;
			ids.insert(id);
		}

		for (std::size_t i = 3; i < hdd.size();)
		{
			const auto end = hdd.find('/', i);
			if (!leaf(std::string_view(hdd).substr(i, end - i)) || disk.pin(hdd.substr(0, end)) != status::pinned) return unsafe;
			i = end + 1;
		}
		if (disk.pin(hdd + "game") != status::pinned) return unsafe;
		const auto root = hdd + "game/" + report.serial + "DLC0";
		const auto parent = disk.pin(root);
		if (parent == status::unsafe) return unsafe;
		if (parent == status::absent) return paths.contains("usrdir/") ? "" : invalid;
		std::vector<uwp_game_uninstall::entry> existing;
		if (!disk.list(root, existing) || existing.size() > 4096) return unsafe;
		for (const auto& file : existing)
		{
			if (!leaf(file.name)) return unsafe;
			const auto name = lower(file.name);
			if (paths.contains(name) || name.ends_with(files::suffix)) return overlap;
			if (file.directory != (name == "usrdir")) return unsafe;
		}

		const auto directory = root + "/USRDIR";
		const auto target = disk.pin(directory);
		if (target == status::unsafe) return unsafe;
		if (target == status::absent) return paths.contains("usrdir/") ? "" : invalid;
		existing.clear();
		if (!disk.list(directory, existing) || existing.size() > 4096) return unsafe;
		for (const auto& file : existing)
		{
			if (file.directory || !leaf(file.name)) return unsafe;
			const auto name = lower(file.name);
			if (name.ends_with(files::suffix) || paths.contains("usrdir/" + name)) return overlap;
			if (!name.ends_with(".edat")) continue;
			installed_pack pack;
			pack.path = directory + "/" + file.name;
			if (!disk.inspect(pack)) return unsafe;
			if (ids.contains(pack.id)) return overlap;
		}
		return {};
	}

	// The package reader supplies only names and public identifiers.
	// A directory or PARAM.SFO never counts as a second EDAT.
	template <class Reader, class Disk>
	assessment inspect(Reader& reader, Disk& disk, const std::string& hdd, bool addon = false)
	{
		const auto& meta = reader.get_metadata();
		const auto& header = reader.get_header();
		const std::string serial(header.title_id + 7, 9);
		auto target = meta.install_dir.substr(0, 9);
		for (char& ch : target) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
		const bool targeted = meta.install_dir.size() >= 13 && game(target) &&
			lower(meta.install_dir.substr(9, 4)) == "dlc0";
		if (!targeted && !addon) return {};

		assessment result;
		const auto& folder = meta.install_dir.empty() ? serial : meta.install_dir;
		if (meta.content_type != 4 || (meta.package_type & 0x12) || !uwp_game_uninstall::leaf(folder) ||
			!folder.starts_with(serial) || folder.find('~') != folder.npos)
		{
			result.error = "This add-on has an unexpected package type or destination.";
			return result;
		}
		if (!reader.is_valid() || !reader.inspect_dlc_entries(result.entries))
		{
			result.error = "Could not verify the contents of this DLC package.";
			return result;
		}
		for (const auto& entry : result.entries)
		{
			if (!safe_entry(entry.first, folder != serial))
			{
				result.error = "This add-on contains a protected game file or an unsafe path. No files were installed.";
				return result;
			}
			if (lower(entry.first).ends_with(".edat")) ++result.count;
		}
		if (!result.multiple() || (!game(serial) && !targeted)) return {};

		result.serial = serial;
		result.hdd = hdd;
		result.bytes = header.pkg_size;
		result.package = padded_id({header.title_id, 48});
		if (!game(serial) || result.package.empty() || meta.content_type != 4 || (meta.package_type & 0x12) ||
			meta.install_dir != serial + "DLC0")
			result.error = "This collection does not target the matching game's dedicated DLC folder.";
		else
			result.error = compare(disk, result);
		if (result.error.empty()) reader.require_new_dlc_files();
		return result;
	}

#ifdef RPCS3_UWP
	inline assessment check(package_reader& reader, const std::string& hdd, bool addon = false)
	{
		files::host_disk disk;
		return inspect(reader, disk, hdd, addon);
	}
#endif
}
