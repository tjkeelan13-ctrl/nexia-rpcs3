#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uwp_game_location
{
	inline constexpr char usb_root[] = "E:/";
	inline constexpr char usb_data[] = "E:/RPCS3/";
	inline constexpr char usb_hdd[] = "E:/RPCS3/dev_hdd0/";
	inline constexpr char internal_hdd[] = "D:/RPCS3/dev_hdd0/";

	// .86 treated D: (Xbox developer storage) as removable. Only adopt a
	// populated USB copy. An empty USB must not hide an internal library.
	inline std::string select_home(std::string remembered, bool usb_library, bool internal_library)
	{
		if (usb_library && (remembered.empty() || (remembered == internal_hdd && !internal_library)))
			return usb_hdd;
		if (remembered.empty() && internal_library) return internal_hdd;
		return remembered;
	}

	inline bool missing_home(std::string_view home, bool root_present, bool has_profile_root)
	{
		// A different or empty disk can be mounted under the same letter.
		return !root_present || ((home == usb_hdd || home == internal_hdd) && !has_profile_root);
	}

	inline std::string drive_label(char letter)
	{
		if (letter == 'D') return "Xbox internal D:";
		if (letter == 'E') return "USB E:";
		return std::string("Drive ") + letter + ":";
	}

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
		const char source = drive(hdd.front());
		if (source < 'D' || source > 'Z' || source == drive(local.front())) return {};
		// Legacy internal PS3 data can coexist with USB disc downloads.
		// Preserve existing alternate USB mounts, never redirect USB to D:.
		const char letter = source == 'D' ? usb_root[0] : source;
		if (letter == drive(local.front())) return {};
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
