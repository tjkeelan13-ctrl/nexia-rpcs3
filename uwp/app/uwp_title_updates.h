#pragma once

#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Only for the PS3 titlepatch feed. Never use a game title, user link or
// package filename as the authority of an update request or a local path.
namespace uwp_title_updates
{
	struct package
	{
		std::string title_id, version, url, sha1;
		std::uint64_t size{};
	};

	enum class source { live, bundled, archive };

	struct result
	{
		std::string error;
		std::vector<package> packages;
		std::string latest;
		source origin = source::live;
	};

	inline constexpr std::size_t manifest_limit = 512 * 1024;

	inline bool valid_id(std::string_view id)
	{
		return id.size() == 9 && id.substr(0, 4).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == id.npos
			&& id.substr(4).find_first_not_of("0123456789") == id.npos;
	}

	// APP_VER is normally NN.NN. Also accept N.NN, but never guess a
	// missing installed version: treating it as zero can downgrade game data.
	inline std::optional<unsigned> version_number(std::string_view v)
	{
		if ((v.size() != 4 && v.size() != 5) || v[v.size() - 3] != '.') return {};
		unsigned out = 0;
		for (std::size_t i = 0; i < v.size(); ++i)
		{
			if (i == v.size() - 3) continue;
			if (v[i] < '0' || v[i] > '9') return {};
			out = out * 10 + (v[i] - '0');
		}
		if (!out) return {};
		return out;
	}

	inline std::string manifest_url(std::string_view id)
	{
		if (!valid_id(id)) return {};
		return "https://a0.ww.np.dl.playstation.net/tpl/np/" + std::string(id) + "/" + std::string(id) + "-ver.xml";
	}

	inline bool valid_package(const package& p)
	{
		if (!valid_id(p.title_id) || !version_number(p.version) || p.size < 192 || p.size > (64ull << 30) ||
			p.sha1.size() != 40 || p.sha1.find_first_not_of("0123456789abcdef") != p.sha1.npos ||
			p.url.size() > 1024 || !p.url.ends_with(".pkg")) return false;

		std::string_view path(p.url);
		if (path.starts_with("https://")) path.remove_prefix(8);
		else if (path.starts_with("http://")) path.remove_prefix(7);
		else return false;
		const auto prefix = "b0.ww.np.dl.playstation.net/tppkg/np/" + p.title_id + "/";
		if (!path.starts_with(prefix)) return false;
		path.remove_prefix(prefix.size());
		if (path.size() <= 4) return false;
		const auto dot = path.size() - 4;
		return path.front() != '/' && path[dot - 1] != '/' && path.find("//") == path.npos
			&& path.substr(0, dot).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-/") == path.npos;
	}

	// pugixml permits duplicate attributes. Decline ambiguous field values.
	inline bool clear_attributes(const pugi::xml_node& node)
	{
		unsigned count = 0;
		for (const auto attr : node.attributes())
			if (++count > 32 || attr != node.attribute(attr.name())) return false;
		return true;
	}

	// Validate the complete manifest before offering any part of its chain.
	// A package may include localized titles or a secondary URL. Only the
	// primary digest/size/URL triple is used. Never merge different tracks.
	inline result parse(std::string_view xml, std::string_view id, std::string_view installed)
	{
		const auto previous = version_number(installed);
		if (!valid_id(id) || !previous) return {"Check the game ID and installed version before updating.", {}, {}};
		const auto bad = [] { return result{"The PS3 update list is incomplete or unsupported. Use Install for a local update.", {}, {}}; };
		if (xml.empty()) return {};
		if (xml.size() > manifest_limit || xml.find('\0') != xml.npos || xml.find("<!DOCTYPE") != xml.npos)
			return bad();
		pugi::xml_document doc;
		if (!doc.load_buffer(xml.data(), xml.size(), pugi::parse_default, pugi::encoding_utf8)) return bad();
		const auto root = doc.document_element();
		if (root.next_sibling() || !clear_attributes(root) || std::string_view(root.name()) != "titlepatch" || root.attribute("titleid").value() != id ||
			std::string_view(root.attribute("status").value()) != "alive") return bad();

		result out;
		const auto track = root.first_child();
		if (!track) return out;
		if (track.next_sibling() || std::string_view(track.name()) != "tag") return bad();
		for (const auto node : track.children())
		{
			if (std::string_view(node.name()) != "package" || !clear_attributes(node) || out.packages.size() >= 256) return bad();
			package entry{std::string(id), node.attribute("version").value(), node.attribute("url").value(),
				node.attribute("sha1sum").value()};
			for (char& c : entry.sha1)
				if (c >= 'A' && c <= 'F') c += 'a' - 'A';
			const std::string_view size(node.attribute("size").value());
			const auto end = size.data() + size.size();
			const auto parsed = std::from_chars(size.data(), end, entry.size);
			if (parsed.ec != std::errc{} || parsed.ptr != end || !valid_package(entry)) return bad();
			out.packages.push_back(std::move(entry));
		}
		if (out.packages.empty()) return out;
		std::sort(out.packages.begin(), out.packages.end(), [](const package& a, const package& b)
		{
			return *version_number(a.version) < *version_number(b.version);
		});
		for (std::size_t i = 1; i < out.packages.size(); ++i)
			if (version_number(out.packages[i - 1].version) == version_number(out.packages[i].version)) return bad();
		out.latest = out.packages.back().version;
		std::erase_if(out.packages, [&](const package& entry) { return *version_number(entry.version) <= *previous; });
		return out;
	}

	// PS3 PKG PackageDigest covers the header and data, excluding the last
	// 32 bytes. Compare against both the authenticated manifest digest and
	// the footer. Keep bounded state even when the footer straddles chunks.
	class package_stream
	{
		std::uint64_t length, received = 0;
		std::array<unsigned char, 32> header{}, footer{};

	public:
		explicit package_stream(std::uint64_t size) : length(size) {}

		template <typename Hash>
		bool append(const char* bytes, std::size_t count, Hash hash)
		{
			if (length < 192 || count > length - received) return false;
			if (received < header.size())
				std::memcpy(header.data() + received, bytes, (std::min)(count, header.size() - static_cast<std::size_t>(received)));
			const auto body = length - footer.size();
			const auto n = received < body ? static_cast<std::size_t>((std::min)(body - received, std::uint64_t(count))) : 0;
			if (n) hash(reinterpret_cast<const unsigned char*>(bytes), n);
			if (n < count) std::memcpy(footer.data() + (received + n - body), bytes + n, count - n);
			received += count;
			return true;
		}

		bool verified(const package& p, const std::array<unsigned char, 20>& digest) const
		{
			if (received != length || length != p.size || p.sha1.size() != 40 || std::memcmp(header.data(), "\x7fPKG", 4) ||
				header[4] != 0x80 || header[5] != 0 || header[6] != 0 || header[7] != 1) return false;
			std::uint64_t declared = 0;
			for (unsigned i = 24; i < 32; ++i) declared = (declared << 8) | header[i];
			if (declared != length || !std::equal(digest.begin(), digest.end(), footer.begin())) return false;
			constexpr char hex[] = "0123456789abcdef";
			for (std::size_t i = 0; i < digest.size(); ++i)
				if (hex[digest[i] >> 4] != p.sha1[2 * i] || hex[digest[i] & 15] != p.sha1[2 * i + 1]) return false;
			return std::all_of(footer.begin() + digest.size(), footer.end(), [](unsigned char c) { return c == 0; });
		}
	};
}
