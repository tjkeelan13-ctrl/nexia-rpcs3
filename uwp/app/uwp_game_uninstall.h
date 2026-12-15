#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uwp_game_uninstall
{
	enum class format { none, image, disc, hdd };
	enum class result { unchanged, incomplete, removed };

	// The drive letter and title ID alone are not a file identity. Bind the
	// scan to the image or the folder's PARAM.SFO on that particular volume.
	struct identity
	{
		std::uint64_t volume{}, file{}, created{}, modified{}, bytes{};
		bool operator==(const identity&) const = default;
	};

	struct target
	{
		format kind{};
		std::string path;
		std::string root;
		identity marker;
		bool operator==(const target&) const = default;
	};

	inline bool leaf(std::string_view s)
	{
		if (s.empty() || s.size() > 1020 || s.back() == '.' || s.back() == ' ' ||
			s.find_first_of("/\\:*?<>\"|") != s.npos ||
			std::any_of(s.begin(), s.end(), [](unsigned char c) { return c < 32; })) return false;
		auto stem = s.substr(0, s.find('.'));
		while (stem.ends_with(' ')) stem.remove_suffix(1);
		std::string dev(stem);
		for (char& c : dev) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
		return dev != "NUL" && dev != "PRN" && dev != "CON" && dev != "AUX" &&
			!(dev.size() == 4 && (dev.starts_with("COM") || dev.starts_with("LPT")) && dev[3] >= '0' && dev[3] <= '9');
	}

	// Mirror scan_worker exactly. Only a direct child is selectable. Never
	// synthesize a deletion path from a serial, a remote name or an URL.
	inline std::optional<target> select(format kind, const std::string& path, const std::string& local,
		const std::string& hdd, const std::string& id, const std::optional<identity>& marker)
	{
		if (!marker || !marker->bytes || kind == format::none || local.empty() || !local.ends_with('/') ||
			id.size() != 9 || id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != id.npos ||
			path.size() < 4 || path.substr(1, 2) != ":/" || path[0] < 'A' || path[0] > 'Z') return {};
		const auto pos = path.rfind('/') + 1;
		const auto parent = path.substr(0, pos);
		const auto name = path.substr(pos);
		if (!leaf(name)) return {};
		const auto drive = path.substr(0, 3);
		const bool usb = drive[0] >= 'D' && drive[0] != local[0];
		const bool installed = parent == hdd + "game/" && (hdd == local + "rpcs3/dev_hdd0/" ||
			(usb && hdd == drive + "RPCS3/dev_hdd0/"));
		const bool local_copy = parent == local + "games/";
		const bool external = usb && (parent == drive + "GAMES/" || parent == drive + "PS3ISO/" ||
			(parent == drive && kind == format::image));
		if (!local_copy && !external && !installed) return {};
		if (kind == format::image)
		{
			auto suffix = name.substr(name.rfind('.') == name.npos ? name.size() : name.rfind('.'));
			for (char& c : suffix) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
			if (installed || suffix != ".iso" || name.size() <= suffix.size()) return {};
		}
		else if (installed && (kind != format::hdd || id != name)) return {};

		return target{kind, path, usb ? drive : local, *marker};
	}

	struct entry
	{
		std::string name;
		bool directory{};
		identity stamp{};
		std::vector<entry> children{};
	};

	// Two phases. First validate every child and the required game markers,
	// then unlink just those exact objects. Keep ancestors pinned throughout
	// each walk. A newly inserted file must never be picked up during deletion.
	template <class Disk>
	struct operation
	{
		const target& game;
		Disk& disk;
		bool metadata = false;
		bool executable = false;
		bool changed = false;
		unsigned count = 0;

		bool walk(entry& node, const std::string& path, unsigned depth, bool erase)
		{
			if (depth > 64 || path.size() > 4096 || (!erase && ++count > 250000)) return false;
			auto handle = disk.open(path, node.directory, true);
			if (!handle || handle->stamp.volume != game.marker.volume) return false;
			if (erase)
			{
				if (handle->stamp != node.stamp) return false;
			}
			else
			{
				node.stamp = handle->stamp;
				if (!node.directory)
				{
					if (game.kind == format::image) return node.stamp == game.marker;
					const auto prefix = game.kind == format::disc ? "/PS3_GAME/" : "/";
					if (path == game.path + prefix + "PARAM.SFO") metadata = node.stamp == game.marker;
					if (path == game.path + prefix + "USRDIR/EBOOT.BIN") executable = true;
				}
				else if (!disk.list(path, node.children)) return false;
			}
			for (auto& child : node.children)
			{
				if (!leaf(child.name)) return false;
				if (!erase)
				{
					// Reject mixed folders, alternate game trees and user data.
					std::string lower = child.name;
					for (char& c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
					if (lower == "home" || lower == "dev_hdd0" || lower == "savedata" ||
						lower == "exdata" || lower.ends_with(".iso") || lower.ends_with(".dkey") ||
						(lower == "param.sfo" && depth != (game.kind == format::disc ? 1u : 0u)) ||
						lower.ends_with(".key") || lower.ends_with(".rap") ||
						(lower == "ps3_game" && (game.kind != format::disc || depth != 0))) return false;
					if (!depth && game.kind == format::disc && lower != "ps3_game" &&
						lower != "ps3_disc.sfb" && lower != "ps3_update" && lower != "ps3_extra" &&
						lower != "ps3_content") return false;
				}
				if (!walk(child, path + "/" + child.name, depth + 1, erase)) return false;
			}
			if (erase)
			{
				if (!handle->unlink()) return false;
				changed = true;
			}
			return true;
		}

		result run(std::size_t start)
		{
			const auto pos = game.path.find('/', start);
			if (pos != game.path.npos)
			{
				if (!leaf(std::string_view(game.path).substr(start, pos - start))) return result::unchanged;
				auto parent = disk.open(game.path.substr(0, pos), true, false);
				if (!parent || parent->stamp.volume != game.marker.volume) return result::unchanged;
				return run(pos + 1);
			}
			entry root{{}, game.kind != format::image};
			if (!walk(root, game.path, 0, false) || (root.directory && (!metadata || !executable))) return result::unchanged;
			if (!walk(root, game.path, 0, true)) return changed ? result::incomplete : result::unchanged;
			return result::removed;
		}
	};

	template <class Disk>
	result remove(const target& game, Disk& disk)
	{
		if (game.kind == format::none || game.root.empty() || !game.root.ends_with('/') ||
			!game.path.starts_with(game.root) || !leaf(std::string_view(game.path).substr(game.path.rfind('/') + 1))) return result::unchanged;
		return operation<Disk>{game, disk}.run(game.root.size());
	}
}
