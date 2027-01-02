#pragma once

#include "uwp_addon_scan.h"

#include <atomic>
#include <cstdint>
#include <optional>
#include <string_view>

namespace uwp_disc_install
{
	// System.cpp invokes the blocking callback on the emulator's main
	// thread. Only a fixed failure category travels back to the menu.
	enum class failure { none, read, invalid, mismatch, version, storage, full, extract, collection };
	inline std::atomic<failure> last_failure{failure::none};

	inline bool fail(failure why)
	{
		last_failure.store(why);
		return false;
	}

	inline std::string_view failure_text()
	{
		switch (last_failure.load())
		{
		case failure::read: return "Could not read the disc's built-in package. Check that the game drive is still connected.";
		case failure::invalid: return "A built-in PS3 package is damaged or incomplete. Check your disc copy.";
		case failure::mismatch: return "A required disc package does not match this game or targets an unsupported location.";
		case failure::version: return "A required disc package needs a different installed version. Check DLC & Updates for this game.";
		case failure::storage: return "Could not access PS3 storage. Reconnect the drive and start the game again.";
		case failure::full: return "Free more space on the PS3 storage drive for the game's built-in install, then start it again.";
		case failure::collection: return "This installer disc has no playable game executable. Select the individual packages on the Install tab.";
		default: return "Nexia could not finish installing game data from the disc. Check the game and storage drives, then try again.";
		}
	}

	inline constexpr bool package_name(std::string_view name)
	{
		if (name.size() <= 4) return false;
		const auto ext = name.substr(name.size() - 4);
		return ext[0] == '.' && (ext[1] == 'P' || ext[1] == 'p') &&
			(ext[2] == 'K' || ext[2] == 'k') && (ext[3] == 'G' || ext[3] == 'g');
	}

	inline constexpr bool enough_space(std::uint64_t bytes, std::uint64_t available)
	{
		constexpr std::uint64_t reserve = 64ull << 20;
		return bytes && available >= reserve && bytes <= available - reserve;
	}

	inline constexpr std::optional<unsigned> version(std::string_view v)
	{
		if ((v.size() != 4 && v.size() != 5) || v[v.size() - 3] != '.') return {};
		unsigned n = 0;
		for (std::size_t i = 0; i < v.size(); ++i)
		{
			if (i == v.size() - 3) continue;
			if (v[i] < '0' || v[i] > '9') return {};
			n = n * 10 + v[i] - '0';
		}
		return n;
	}

	inline constexpr bool marker_safe(std::string_view serial, std::string_view app)
	{
		return serial.size() == 9 && serial.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == serial.npos &&
			version(app).has_value();
	}

	// A disc update may have been superseded by a manually installed
	// version. Version-independent add-ons still need extraction.
	enum class decision { install, current, mismatch, bad_version };
	struct package
	{
		std::string_view content, destination, title, category, app, target;
		bool game_data{}, patch{};
	};

	inline constexpr decision inspect(std::string_view disc, const package& p, std::string_view installed)
	{
		if (!p.game_data || !uwp_addon::compatible(disc, p.content)) return decision::mismatch;
		const auto serial = p.content.substr(7, 9);
		if ((!p.title.empty() && p.title != serial) || (!p.category.empty() && p.category != "GD"))
			return decision::mismatch;
		if (!p.destination.empty() && p.destination != serial &&
			(!p.destination.starts_with(serial) || p.destination.substr(9) != "DLC0"))
			return decision::mismatch;
		if (!p.patch && p.target.empty()) return decision::install;
		if (disc != serial || p.title != serial || p.category != "GD" || (!p.destination.empty() && p.destination != disc))
			return decision::mismatch;
		const auto next = version(p.app);
		const auto current = version(installed);
		if (!next || (!installed.empty() && !current)) return decision::bad_version;
		if (current && *current >= *next) return decision::current;
		if (!p.target.empty() && (!current || version(p.target) != current)) return decision::bad_version;
		return decision::install;
	}
}
