#pragma once

#include <string>
#include <string_view>

namespace uwp_addon
{
	// Match canonical retail IDs only. Never use a display title, arbitrary
	// package name or partially parsed prefix as a license filename.
	inline constexpr bool valid_id(std::string_view id)
	{
		if (id.size() != 36 || id[6] != '-' || id[16] != '_' || id[19] != '-')
			return false;

		const auto letter = [](char c) { return c >= 'A' && c <= 'Z'; };
		const auto digit = [](char c) { return c >= '0' && c <= '9'; };
		for (char c : id.substr(0, 2)) if (!letter(c)) return false;
		for (char c : id.substr(2, 4)) if (!digit(c)) return false;
		for (char c : id.substr(7, 4)) if (!letter(c)) return false;
		for (char c : id.substr(11, 5)) if (!digit(c)) return false;
		for (char c : id.substr(17, 2)) if (!digit(c)) return false;
		for (char c : id.substr(20)) if (!letter(c) && !digit(c)) return false;
		return true;
	}

	inline std::string padded_id(std::string_view field)
	{
		if (field.size() != 48 || field.substr(36).find_first_not_of('\0') != field.npos)
			return {};
		const auto id = field.substr(0, 36);
		return valid_id(id) ? std::string(id) : std::string{};
	}

	// Raw PKGHeader bytes (Crypto/unpkg.h). Only identify candidates here.
	// package_reader still validates the archive and patch metadata at install.
	inline std::string content_id(std::string_view pkg_header)
	{
		if (pkg_header.size() < 0x80 || !pkg_header.starts_with("\x7fPKG") ||
			(pkg_header[4] != '\0' && static_cast<unsigned char>(pkg_header[4]) != 0x80) ||
			pkg_header[5] != '\0' || pkg_header[6] != '\0' || pkg_header[7] != '\1')
			return {};
		return padded_id(pkg_header.substr(0x30, 0x30));
	}

	// NPD_HEADER (Crypto/unedat.h). A matching content ID in game data
	// alone is not evidence that the game will accept the license.
	inline std::string edat_id(std::string_view header)
	{
		if (header.size() < 0x80 || !header.starts_with(std::string_view{"NPD\0", 4}))
			return {};
		return padded_id(header.substr(0x10, 0x30));
	}

	inline std::string license_id(std::string_view filename)
	{
		if (filename.size() != 40 || filename[36] != '.' ||
			(filename[37] != 'r' && filename[37] != 'R') ||
			(filename[38] != 'a' && filename[38] != 'A') ||
			(filename[39] != 'p' && filename[39] != 'P'))
			return {};
		const auto id = filename.substr(0, 36);
		return valid_id(id) ? std::string(id) : std::string{};
	}

	// DLC only. These US disc editions use their standard edition's DLC
	// directory (RPCS3 #17935). Updates must always match the exact serial.
	inline constexpr bool compatible(std::string_view serial, std::string_view id)
	{
		if (!valid_id(id)) return false;
		const auto title = id.substr(7, 9);
		if (serial == title) return true;
		return id.starts_with("UP9000-") && ((serial == "BCUS98208" && title == "BCUS98148") ||
			(serial == "BCUS98372" && title == "BCUS98245"));
	}
}
