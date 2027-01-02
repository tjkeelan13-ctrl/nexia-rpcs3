#pragma once

#include "uwp_addon_sources.h"
#include "uwp_title_fetch.h"

namespace uwp_addon
{
	// The metadata digest covers every byte, unlike the separate PS3 title
	// update digest. These small packages fit in memory, so do not even
	// stage them until both the whole file and the internal ID match.
	inline bool verify_package(std::string_view bytes, const source& item)
	{
		if (item.size != bytes.size() || bytes.size() < 192 || content_id(bytes) != item.id) return false;
		std::uint64_t declared = 0;
		for (unsigned i = 24; i < 32; ++i) declared = (declared << 8) | static_cast<unsigned char>(bytes[i]);
		if (declared != item.size) return false;
		unsigned char digest[20]{};
		sha1(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest);
		return uwp_title_updates::digest_matches(digest, item.sha1);
	}

	inline std::string download(const source& item, uwp_game_download::progress& prog,
		std::uint64_t free_bytes, const uwp_game_download::sink& write)
	{
		using uwp_game_download::phase;
		const auto url = official_url(item);
		if (url.empty() || item.size > (2u << 20) || !write) return "Invalid add-on listing.";
		if (!uwp_game_location::fits_package(item.size, free_bytes, std::nullopt))
			return "Free up space on your PS3 drive first.";
		prog.total = item.size;
		prog.received = 0;
		std::string bytes;
		bytes.reserve(static_cast<std::size_t>(item.size));
		const auto error = uwp_title_updates::detail::fetch(url, [&](const char* data, std::size_t count)
		{
			if (prog.state.load() != phase::receiving || count > item.size - bytes.size()) return false;
			bytes.append(data, count);
			prog.received += count;
			return true;
		}, &prog);
		if (prog.state.exchange(phase::checking) == phase::cancelled) return "Download cancelled.";
		if (!error.empty()) return "Could not download this add-on from PlayStation. " + error;
		if (!verify_package(bytes, item)) return "The file did not match the listed size, content ID or checksum. Nothing was installed.";
		if (!write(bytes.data(), bytes.size())) return "Could not save this add-on to the PS3 drive.";
		return {};
	}
}
