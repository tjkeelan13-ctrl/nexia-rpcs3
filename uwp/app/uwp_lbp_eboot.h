#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace uwp_lbp::patchwork::eboot
{
	enum class result { missing, unreadable, unknown, no_patch, detected };
	inline constexpr std::size_t limit = 128u << 20;
	inline constexpr std::size_t chunk = 64u << 10;
	inline constexpr char plugin[] = "/dev_hdd0/plugins/patchwork.sprx";

	inline constexpr bool valid_serial(std::string_view id)
	{
		return id.size() == 9 && id.substr(0, 4).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == id.npos &&
			id.substr(4).find_first_not_of("0123456789") == id.npos;
	}

	inline const char* message(result state, bool backup, bool configured)
	{
		switch (state)
		{
		case result::missing:
			return backup ? "Missing EBOOT.BIN. Refresher may use an old .ORIG backup. Check the game update first."
				: "No HDD EBOOT.BIN for this game. Check the game installation and latest update.";
		case result::unreadable:
			return "Could not read this game's files. Check the game drive and try again.";
		case result::no_patch:
			return backup ? "No patch detected. Refresher may reuse an old EBOOT.BIN.ORIG after an update. Check it first."
				: "No Patchwork loader detected for this game. Update the game before using Refresher.";
		case result::detected:
			return configured ? "Patchwork loader found for this game. Online access still needs an in-game test."
				: "Patchwork loader found, but the shared setup is incomplete or unrecognized. Check Refresher.";
		default:
			return "Could not verify this game's EBOOT.BIN. Check the game update and Refresher version.";
		}
	}

	// Refresher v2.3.4 RPCS3 format, FakeEncryptGameEbootStep.cs. The
	// embedded SHA-1 detects damage, not the identity of the file's author.
	// Read returns the byte count or an error sentinel. A short read on
	// the USB drive must not produce a positive, even after a path match.
	template <typename Read, typename Digest>
	result scan(std::uint64_t size, Read&& read, Digest& digest)
	{
		if (size < 256 || size > limit) return result::unknown;
		std::array<unsigned char, 32> prefix{};
		if (read(prefix.data(), prefix.size()) != prefix.size()) return result::unreadable;
		const auto be = [](const unsigned char* ptr, unsigned bytes)
		{
			std::uint64_t value = 0;
			for (unsigned i = 0; i < bytes; ++i) value = (value << 8) | ptr[i];
			return value;
		};
		if (be(prefix.data(), 8) != 0x5343450000000002ull || be(prefix.data() + 10, 2) != 1)
			return result::unknown;
		const auto header = be(prefix.data() + 16, 8);
		const auto payload = be(prefix.data() + 24, 8);
		if (header < 0xd0 || header >= size || payload < 64) return result::unknown;
		const auto revision = be(prefix.data() + 8, 2);
		if (revision < 0x8000) return result::no_patch; // Retail SELF, not Refresher's RPCS3 output.
		if (revision != 0x8000 || header > chunk || payload != size - header) return result::unknown;

		// One bounded buffer for the entire scan. Refresher repeats the
		// 64-bit big-endian PowerPC ELF header in its SELF metadata.
		std::vector<unsigned char> block(chunk + sizeof(plugin));
		const auto length = static_cast<std::size_t>(header);
		if (read(block.data() + prefix.size(), length - prefix.size()) != length - prefix.size())
			return result::unreadable;
		std::array<unsigned char, 64> elf{};
		std::memcpy(elf.data(), block.data() + 0x90, elf.size());
		const auto programs = be(elf.data() + 56, 2);
		if (std::memcmp(elf.data(), "\x7f" "ELF\x02\x02\x01", 7) || be(elf.data() + 18, 2) != 21 ||
			be(elf.data() + 52, 2) != 64 || be(elf.data() + 54, 2) != 56 || !programs ||
			header != 0xd0 + programs * (56 + 32) + 16 + 48 + 64 ||
			be(block.data() + length - 64, 8) != 0x0000000200000040ull)
			return result::unknown;
		std::array<unsigned char, 20> checksum{};
		std::memcpy(checksum.data(), block.data() + length - 28, checksum.size());

		// Include the terminating null so a path such as patchwork.sprx.bak
		// cannot count. Keep an overlap for paths spanning two reads.
		constexpr std::string_view marker{plugin, sizeof(plugin)};
		std::size_t carry = 0;
		bool seen = false;
		for (std::size_t offset = 0; offset < payload;)
		{
			const auto count = std::min(chunk, static_cast<std::size_t>(payload) - offset);
			if (read(block.data() + carry, count) != count) return result::unreadable;
			if (!offset && std::memcmp(elf.data(), block.data(), elf.size())) return result::unknown;
			digest.update(block.data() + carry, count);
			const auto available = carry + count;
			if (!seen)
			{
				const std::string_view window{reinterpret_cast<const char*>(block.data()), available};
				seen = window.find(marker) != window.npos;
				carry = std::min(available, marker.size() - 1);
				std::memmove(block.data(), block.data() + available - carry, carry);
			}
			offset += count;
		}
		if (read(block.data(), 1) != 0) return result::unreadable;
		if (digest.finish() != checksum) return result::unknown;
		return seen ? result::detected : result::no_patch;
	}
}
