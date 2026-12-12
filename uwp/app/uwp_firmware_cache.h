#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace uwp_firmware
{
	inline std::string backup_path(const std::string& root, std::string_view version)
	{
		return root + "firmware/Nexia/PS3UPDAT-" + std::string(version) + ".PUP";
	}

	// Keep the read buffer on the heap. Never feed an incomplete read to the PUP parser.
	template <typename Read, typename Consume>
	bool read_backup(std::uint64_t length, std::uint32_t expected, Read read, Consume consume)
	{
		if (!expected || length != expected) return false;
		constexpr std::uint32_t chunk = 256 * 1024;
		auto buffer = std::make_unique<std::uint8_t[]>(chunk);
		for (std::uint32_t offset = 0; offset < expected;)
		{
			const auto n = std::min(chunk, expected - offset);
			if (!read(buffer.get(), n) || !consume(buffer.get(), n)) return false;
			offset += n;
		}
		return true;
	}
}
