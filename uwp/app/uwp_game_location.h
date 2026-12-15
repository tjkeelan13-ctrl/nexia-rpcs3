#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uwp_game_location
{
	// Both targets are already indexed by Nexia. Only derive paths from the
	// active storage configuration. A QR code supplies a source, never a path.
	enum class target { choose, usb, local };
	inline constexpr std::uint64_t reserve = 128ull << 20;

	struct location
	{
		target kind = target::choose;
		std::string root, folder;
		bool operator==(const location&) const = default;
	};

	inline location resolve(target kind, const std::string& local, const std::string& hdd, bool mounted)
	{
		if (local.empty() || !local.ends_with('/')) return {};
		if (kind == target::local) return {kind, local, local + "games/"};
		if (kind != target::usb || !mounted || hdd.size() < 3 || hdd[1] != ':' ||
			(hdd[2] != '/' && hdd[2] != '\\')) return {};
		const auto drive = [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; };
		const char letter = drive(hdd.front());
		if (letter < 'D' || letter > 'Z' || letter == drive(local.front())) return {};
		const auto root = std::string(1, letter) + ":/";
		return {kind, root, root + "PS3ISO/"};
	}

	inline std::uint64_t usable(std::uint64_t available)
	{
		return available > reserve ? available - reserve : 0;
	}

	// A PKG is staged at the selected destination, then installed into the
	// existing PS3 system drive. Count both copies only on a shared volume.
	inline bool fits_package(std::uint64_t size, std::uint64_t available, std::optional<std::uint64_t> other)
	{
		return size > 0 && size <= usable(available) && size <= (other ? usable(*other) : usable(available) - size);
	}
}
