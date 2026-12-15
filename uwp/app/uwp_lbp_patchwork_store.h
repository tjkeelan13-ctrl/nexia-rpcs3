#pragma once

#include "uwp_lbp_patchwork.h"

#include <algorithm>
#include <optional>

namespace uwp_lbp::patchwork::detail
{
	// Refresher 2.3.4 bundles the RPCS3 build of Patchwork 1.3.
	// https://github.com/HugeSpaceship/Patchwork/releases/tag/1.3
	// https://github.com/LittleBigRefresh/Refresher/tree/v2.3.4/Refresher.Core/Patching/Steps/Common
	inline constexpr std::size_t module_size = 31372;
	inline constexpr std::string_view module_sha256 = "c849af910568ccfcb613917ff86371096b990c39ad5dcc51325aee3d4671440d";

	// Pinned AutoDiscover v3 game targets. Discovery uses HTTPS but the
	// games use HTTP. No RPCN data belongs here. Review both fields together
	// when updating. Never accept a redirect, arbitrary URL or host suffix.
	// https://beacon.lbpunion.com/autodiscover  (usesCustomDigestKey = false)
	// https://lbp.lbpbonsai.com/autodiscover    (usesCustomDigestKey = true)
	// https://infinitelbp.com/autodiscover      (usesCustomDigestKey = false)
	inline constexpr std::string_view beacon_url = "http://lighthouse.lbpunion.com/LITTLEBIGPLANETPS3_XML";
	inline constexpr std::string_view bonsai_url = "http://lbp.lbpbonsai.com/lbp";
	inline constexpr std::string_view infinite_url = "http://infinitelbp.com/LITTLEBIGPLANETPS3_XML";
	inline constexpr std::string_view bonsai_digest = "CustomServerDigest";
	static_assert(beacon_url.size() < 70 && bonsai_url.size() < 70 && infinite_url.size() < 70);

	inline constexpr auto url_file = "patchwork_url.txt";
	inline constexpr auto digest_file = "patchwork_digest.txt";
	inline constexpr auto key_file = "patchwork_lobby_password.txt";
	// A renamed URL is the server journal. It is always one of three exact
	// public strings. The key journal contains no key material.
	inline constexpr auto saved_url = "nexia-provider.pending";
	inline constexpr auto key_marker = "nexia-join.pending";
	inline constexpr auto saved_key = "nexia-join.previous";
	inline constexpr auto next_key = "nexia-join.next";
	inline constexpr std::string_view marker = "Nexia-Patchwork-Join-v1";
	inline constexpr auto interrupted = "An interrupted Patchwork change needs repair before playing.";
	inline constexpr auto failed = "Could not save Patchwork settings. Check the game drive and available space.";

	inline constexpr std::string_view endpoint(provider server)
	{
		switch (server)
		{
		case provider::beacon: return beacon_url;
		case provider::bonsai: return bonsai_url;
		case provider::infinite: return infinite_url;
		default: return {};
		}
	}

	inline provider identify(std::string_view url)
	{
		for (const auto server : providers)
			if (url == endpoint(server)) return server;
		return provider::unknown;
	}

	// Disk distinguishes missing (a successful read of an empty string)
	// from empty, oversized or unreadable files (a failed read).
	template <class Disk>
	struct store
	{
		Disk& disk;

		struct state
		{
			status info;
			provider url = provider::unknown;
			provider previous_url = provider::unknown;
			bool custom_digest = false;
			bool previous_key = false;
			bool staging = false;
		};

		state load() const
		{
			state current;
			auto& info = current.info;
			if (!disk.ready())
			{
				info.message = "Editing requires Refresher's Patchwork 1.3 for RPCS3 on the game drive.";
				return current;
			}

			info.message = "Unrecognized or unreadable Patchwork setup. Check it in Refresher.";
			const auto url = disk.read(url_file, 69);
			const auto digest = disk.read(digest_file, bonsai_digest.size());
			const auto backup = disk.read(saved_url, 69);
			const auto journal = disk.read(key_marker, marker.size());
			const auto key_size = disk.key_size(key_file);
			const auto saved_size = disk.key_size(saved_key);
			const auto staged = disk.key_staged();
			if (!url || !digest || (!digest->empty() && *digest != bonsai_digest) ||
				!backup || !journal || (!journal->empty() && *journal != marker) ||
				!key_size || *key_size > 15 || !saved_size || *saved_size > 15 || !staged)
				return current;

			current.url = identify(*url);
			current.previous_url = identify(*backup);
			current.custom_digest = !digest->empty();
			current.previous_key = *saved_size != 0;
			current.staging = *staged;
			info.join_key_set = *key_size != 0;
			const bool server_change = !backup->empty();
			const bool key_change = !journal->empty();
			// Recognize only states reachable by the sequences below. In
			// particular, never delete an unmarked key or an unfamiliar URL.
			if ((server_change && (current.previous_url == provider::unknown || key_change)) ||
				(current.url == provider::unknown && (!url->empty() || !server_change)) ||
				(!key_change && (current.previous_key || current.staging)) ||
				(current.previous_key && info.join_key_set && current.staging))
				return current;
			if (current.url != provider::unknown && current.custom_digest != (current.url == provider::bonsai))
			{
				info.message = "The Patchwork server and digest do not match. Repair them in Refresher.";
				return current;
			}
			if (server_change || key_change)
			{
				info.needs_repair = true;
				info.message = interrupted;
				return current;
			}
			info.server = current.url;
			info.editable = true;
			info.message = provider_name(info.server);
			info.message += info.join_key_set ? " - shared join key set." : " - randomized join key.";
			return current;
		}

		bool change_digest(bool custom) const
		{
			if (custom) return disk.create(digest_file, bonsai_digest);
			return disk.read(digest_file, bonsai_digest.size()) == bonsai_digest && disk.remove(digest_file);
		}

		// Resume from disk after a failed operation or an unplug. A complete
		// new file means installation succeeded and cleanup remains. Without
		// it, restore the old file before clearing any other evidence.
		std::string recover() const
		{
			const auto before = load();
			if (!before.info.needs_repair)
				return before.info.editable ? std::string{} : before.info.message;
			if (before.previous_url != provider::unknown)
			{
				if (before.url == provider::unknown)
				{
					const bool original = before.previous_url == provider::bonsai;
					if (before.custom_digest != original && !change_digest(original)) return interrupted;
					if (!disk.move(saved_url, url_file)) return interrupted;
				}
				else if (!disk.remove(saved_url)) return interrupted;
			}
			else
			{
				if (before.previous_key)
				{
					if (before.info.join_key_set)
					{
						if (!disk.remove(saved_key)) return interrupted;
					}
					else if (!disk.move(saved_key, key_file)) return interrupted;
				}
				if (before.staging && !disk.remove(next_key)) return interrupted;
				if (!disk.remove(key_marker)) return interrupted;
			}
			return {};
		}

		std::string rollback() const
		{
			return recover().empty() ? failed : interrupted;
		}

		std::string select(provider target) const
		{
			const auto url = endpoint(target);
			if (url.empty()) return "Choose Beacon, Bonsai or Infinite.";
			const auto before = load();
			if (!before.info.editable) return before.info.message;
			if (target == before.info.server) return {};

			// The UWP file broker may delete the destination of an overwrite
			// before attempting the move. Only use non-replacing moves. Keep
			// the old URL until the digest and new URL have both been installed.
			if (!disk.move(url_file, saved_url)) return failed;
			const bool custom = target == provider::bonsai;
			// Beacon and Infinite both use the default digest (no file).
			if ((custom != before.custom_digest && !change_digest(custom)) || !disk.create(url_file, url))
				return rollback();
			if (!disk.remove(saved_url)) return interrupted;
			return {};
		}

		std::string set_key(std::string_view key) const
		{
			// Patchwork 1.3 uses a 16-byte string buffer. Reserve its null
			// terminator and write exactly the entered bytes, no BOM or newline.
			// https://github.com/HugeSpaceship/Patchwork/blob/1.3/prx.c
			if (key.size() > 15 || !std::all_of(key.begin(), key.end(), [](char c)
			{
				return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
					(c >= '0' && c <= '9') || c == '-' || c == '_';
			}))
				return "Use 1 to 15 letters (A-Z, a-z), numbers, hyphens or underscores.";

			const auto before = load();
			if (!before.info.editable) return before.info.message;
			if (key.empty())
			{
				if (before.info.join_key_set && !disk.remove(key_file)) return failed;
				return {};
			}

			// A known staging name lets repair remove even a partial key
			// without reading its contents or leaving secrets in random files.
			if (!disk.create(key_marker, marker)) return failed;
			if (!disk.stage_key(key)) return rollback();
			if (before.info.join_key_set && !disk.move(key_file, saved_key)) return rollback();
			if (!disk.move(next_key, key_file)) return rollback();
			if (before.info.join_key_set && !disk.remove(saved_key)) return interrupted;
			if (!disk.remove(key_marker)) return interrupted;
			return {};
		}
	};
}
