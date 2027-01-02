#pragma once

#include "uwp_title_snapshot.h"
#include "uwp_title_updates.h"
#include "Crypto/sha1.h"

#include <iterator>

namespace uwp_title_updates
{
	struct archive_record
	{
		std::string_view serial, git_sha;
	};

	inline constexpr archive_record records[] =
	{
#include "uwp_title_blobs.inc"
	};

	inline const archive_record* archived(std::string_view serial)
	{
		const auto it = std::lower_bound(std::begin(records), std::end(records), serial,
			[](const archive_record& r, std::string_view id) { return r.serial < id; });
		return it != std::end(records) && it->serial == serial ? it : nullptr;
	}

	inline bool digest_matches(const unsigned char* digest, std::string_view expected)
	{
		constexpr char digits[] = "0123456789abcdef";
		if (expected.size() != 40) return false;
		for (unsigned i = 0; i < 20; ++i)
			if (digits[digest[i] >> 4] != expected[i * 2] || digits[digest[i] & 15] != expected[i * 2 + 1]) return false;
		return true;
	}

	// A fallback response is never trusted just because it came from GitHub.
	// Pin the exact original XML (including whitespace), then use the same
	// title, URL, ordering and package checks as the direct PlayStation path.
	inline bool matches_blob(std::string_view xml, const archive_record& record)
	{
		if (xml.empty() || xml.size() > manifest_limit) return false;
		const auto header = "blob " + std::to_string(xml.size());
		sha1_context ctx{};
		sha1_starts(&ctx);
		sha1_update(&ctx, reinterpret_cast<const unsigned char*>(header.c_str()), header.size() + 1);
		sha1_update(&ctx, reinterpret_cast<const unsigned char*>(xml.data()), xml.size());
		unsigned char digest[20]{};
		sha1_finish(&ctx, digest);
		return digest_matches(digest, record.git_sha);
	}

	inline result bundled(std::string_view id, std::string_view installed)
	{
		auto local = parse(snapshot_xml(id), id, installed);
		local.origin = source::bundled;
		return local;
	}

	template<typename Fetch>
	result lookup(std::string_view id, std::string_view installed, Fetch fetch)
	{
		const auto primary = manifest_url(id);
		if (primary.empty() || !version_number(installed))
			return {"This game needs a readable serial and installed version.", {}, {}};

		std::string xml;
		auto error = fetch(primary, xml);
		if (error.empty() && !xml.empty())
		{
			auto direct = parse(xml, id, installed);
			if (direct.error.empty() && !direct.latest.empty()) return direct;
			error = std::move(direct.error);
		}

		// Embedded descriptors are available even without a network connection.
		const auto* record = archived(id);
		if (const auto local = bundled(id, installed); local.error.empty() && !local.latest.empty()) return local;
		if (!record)
		{
			if (error.empty() || error == "PlayStation update server returned HTTP 404.") return {};
			return {error + " No backup list is available for " + std::string(id) + ". Try again later.", {}, {}};
		}

		const std::string suffix = std::string(id) + "/" + std::string(id) + "-ver.xml";
		for (const char* base : {
			"https://raw.githubusercontent.com/FlexBy420/sce-tmdb-scraper/07d4ac80ff47e82f4bca370b927d084a73a465fb/updates/PS3/",
			"https://raw.githubusercontent.com/jhonathanc/PS3XmlUpdates/cad23a3dc0a3880a1d0232c5e650f6beb97165b8/tpl/np/"})
		{
			xml.clear();
			if (!fetch(base + suffix, xml).empty() || !matches_blob(xml, *record)) continue;
			auto copy = parse(xml, id, installed);
			if (!copy.error.empty()) return copy;
			copy.origin = source::archive;
			return copy;
		}
		return {"Could not load a verified update list for " + std::string(id) + ". Check the network and retry.", {}, {}};
	}
}
