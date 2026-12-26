#pragma once

#include "uwp_shader_cache.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uwp_shader
{
	// Dozen can return just the version-one header and a zero entry count.
	// Don't let an empty snapshot mask or overwrite a previous useful cache.
	template <typename Header>
	constexpr bool has_driver_payload(std::uint64_t size)
	{
		return size > sizeof(Header) + sizeof(std::uint32_t);
	}

	// Vulkan's version-one header identifies compatible driver data. A driver
	// may silently accept incompatible bytes as an empty cache, preventing us
	// from trying another valid copy.
	template <typename Header, typename Device>
	bool compatible_driver(const Header& header, const Device& device)
	{
		static_assert(sizeof(header.pipelineCacheUUID) == sizeof(device.pipelineCacheUUID));
		return header.vendorID == device.vendorID && header.deviceID == device.deviceID &&
			std::memcmp(header.pipelineCacheUUID, device.pipelineCacheUUID, sizeof(header.pipelineCacheUUID)) == 0;
	}

	// ConfigurePPUCache appends "cache/<title>/ppu-<base57 SHA1>-<file>/"
	// to fs::get_cache_dir(). Only strip that exact root for a complete game
	// identity. Keep the old absolute key for standalone executables, VSH and
	// unfamiliar layouts. Never search external drives for another game's data.
	inline bool is_game_pipeline(std::string_view relative)
	{
		constexpr std::string_view tail = "/shaders_cache/dzn_pipeline_cache.bin";
		if (!relative.starts_with("cache/") || !relative.ends_with(tail)) return false;
		relative.remove_prefix(6);
		// 9 title characters, "/ppu-", 28 SHA1 characters, "-", filename.
		if (relative.size() < 44 + tail.size() ||
			relative.substr(0, 4).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string_view::npos ||
			relative.substr(4, 5).find_first_not_of("0123456789") != std::string_view::npos ||
			relative.substr(9, 5) != "/ppu-" || relative[42] != '-' ||
			relative.substr(14, 28).find_first_not_of("0123456789ACEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz") != std::string_view::npos)
			return false;
		relative.remove_prefix(43);
		relative.remove_suffix(tail.size());
		return relative != "." && relative != ".." && relative.find_first_of("/\\:") == std::string_view::npos &&
			relative.find('\0') == std::string_view::npos;
	}

	// Paths in this list are all opaque names in private storage. The first is
	// the destination for future snapshots. Earlier versions hashed the full
	// absolute path, so try those keys too without touching another mount.
	template <typename Device, typename Hash>
	std::vector<std::string> driver_paths(const std::string& config, std::string_view root,
		std::string_view source, const Device& device, Hash hash)
	{
		std::vector<std::string> paths;
		const auto add = [&](std::string_view key)
		{
			auto path = driver_cache::path(config, key, hash);
			if (!path.empty() && std::find(paths.begin(), paths.end(), path) == paths.end())
				paths.emplace_back(std::move(path));
		};
		if (!root.empty() && root.ends_with('/') && source.starts_with(root) && is_game_pipeline(source.substr(root.size())))
		{
			const std::string relative(source.substr(root.size()));
			std::string key = "nexia/vulkan/1/" + std::to_string(device.vendorID) + "/" + std::to_string(device.deviceID) + "/";
			key.append(reinterpret_cast<const char*>(device.pipelineCacheUUID), sizeof(device.pipelineCacheUUID));
			add(key + relative);
			add(source);
			add(config + "cache/" + relative);
			add("D:/RPCS3/cache/" + relative);
			add("E:/RPCS3/cache/" + relative);
		}
		else
		{
			add(source);
		}
		return paths;
	}

	// Low-space sessions can write back to the active cache drive. Prefer the
	// newest valid copy, with the private canonical key winning timestamp ties.
	template <typename Stat, typename Load>
	bool restore_driver_cache(const std::vector<std::string>& paths, const std::string& disk, Stat stat, Load load)
	{
		struct candidate
		{
			const std::string* path;
			std::uint64_t limit;
			std::int64_t mtime;
		};
		std::vector<candidate> options;
		const auto add = [&](const std::string& path, std::uint64_t limit)
		{
			std::int64_t mtime = 0;
			if (!path.empty() && stat(path, mtime)) options.push_back({&path, limit, mtime});
		};
		for (const auto& path : paths) add(path, driver_cache::max_file);
		add(disk, driver_cache::legacy_limit);
		std::stable_sort(options.begin(), options.end(), [](const candidate& a, const candidate& b)
			{ return a.mtime > b.mtime; });
		for (const auto& entry : options)
			if (load(*entry.path, entry.limit)) return true;
		return false;
	}
}
