#include "uwp_game_download.h"
#include "uwp_addon_scan.h"
#include "uwp_game_location.h"
#include "uwp_tls.h"
#include "uwp_disc_zip.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <map>
#include <memory>
#include <string_view>
#include <thread>
#include <curl/curl.h>

namespace uwp_game_download
{
	namespace
	{
		using namespace std::literals;
		using uwp_game_location::reserve;
		constexpr std::size_t max_listing = 512 * 1024;
		constexpr std::size_t max_licenses = 512;
		constexpr std::size_t batch = 256 * 1024;
		constexpr auto invalid_file = "Use a direct file link to a PS3 ISO, PKG or ZIP containing one ISO. Web pages and split files cannot be installed.";
		constexpr auto invalid_url = "Enter an HTTPS link or a private address like 192.168.1.8:8000. Leave out any username or password.";

		bool private_address(std::string_view host)
		{
#ifdef NEXIA_TEST_LOOPBACK
			if (host == "127.0.0.1")
				return true;
#endif
			std::array<unsigned, 4> ip{};
			for (unsigned i = 0; i < 4; ++i)
			{
				const auto end = host.find('.');
				const auto part = host.substr(0, end);
				if (part.empty() || (part.size() > 1 && part.front() == '0') || (end == host.npos) != (i == 3))
					return false;
				const auto last = part.data() + part.size();
				const auto parsed = std::from_chars(part.data(), last, ip[i]);
				if (parsed.ec != std::errc{} || parsed.ptr != last || ip[i] > 255)
					return false;
				if (i != 3)
					host.remove_prefix(end + 1);
			}
			return ip[0] == 10 || (ip[0] == 192 && ip[1] == 168) || (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31);
		}

		bool prepare(std::string& url, bool folder)
		{
			if (url.empty() || url.size() > 2048 || url.find_first_of("\\#") != url.npos ||
				std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= 32 || c == 127; }))
				return false;
			if (url.find("://") == url.npos)
				url.insert(0, "http://");
			const bool local = url.starts_with("http://");
			if (!local && !url.starts_with("https://"))
				return false;

			const auto authority = std::string_view(url).substr(local ? 7 : 8);
			const auto host_port = authority.substr(0, authority.find_first_of("/?"));
			if (host_port.empty() || host_port.find('@') != host_port.npos || host_port.find('%') != host_port.npos)
				return false;
			if (local && !private_address(host_port.substr(0, host_port.find(':'))))
				return false;
			if (folder)
			{
				if (url.find('?') != url.npos)
					return false;
				if (!url.ends_with('/'))
					url += '/';
			}
			return true;
		}

		std::string extension(std::string_view name)
		{
			const auto dot = name.rfind('.');
			if (dot == name.npos || name.size() - dot > 5) return {};
			std::string ext(name.substr(dot));
			for (char& ch : ext)
				if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
			return ext;
		}

		// Read only simple same-directory links from an HTTP file index. Never execute HTML,
		// follow an index's external links, or use a remote filename for local storage.
		void read_index(std::string_view page, const std::string& base, std::vector<entry>& games)
		{
			struct license_hint
			{
				std::string url;
				bool standalone;
			};
			std::vector<entry> keys;
			std::map<std::string, license_hint> licenses;
			while (!page.empty())
			{
				const auto pos = page.find("href="sv);
				if (pos == page.npos)
					break;
				page.remove_prefix(pos + 5);
				if (page.empty() || (page.front() != '"' && page.front() != '\''))
					continue;
				const char quote = page.front();
				page.remove_prefix(1);
				const auto n = page.find(quote);
				if (n == page.npos)
					break;
				const auto link = page.substr(0, n);
				page.remove_prefix(n + 1);
				if (n < 5 || n > 512 || link.find_first_of("/\\:?&#\"'<>") != link.npos)
					continue;
				std::string name;
				for (std::size_t i = 0; i < n; ++i)
				{
					unsigned char c = link[i];
					if (c == '%')
					{
						if (i + 2 >= n)
							break;
						const auto p = link.data() + i + 1;
						const auto hex = std::from_chars(p, p + 2, c, 16);
						if (hex.ec != std::errc{} || hex.ptr != p + 2)
							break;
						i += 2;
					}
					if (c < 32 || c == 127 || c == '/' || c == '\\' || c == ':')
						break;
					name += static_cast<char>(c);
					if (i + 1 != n || name.size() < 5)
						continue;
					const auto ext = extension(name);
					const bool key = ext == ".dkey" || ext == ".key";
					if (!key && ext != ".iso" && ext != ".pkg" && ext != ".zip" && ext != ".rap")
						continue;
					std::string url = base + std::string(link);
					if (!prepare(url, false)) continue;
					if (ext == ".rap")
					{
						const auto id = uwp_addon::license_id(name);
						if (id.empty() || name != link) continue;
						// A private Game Share session can offer specifically selected
						// licenses without a package. Never enumerate unrelated RAPs
						// from ordinary web indexes. Browsing fetches no file contents.
						const bool selected = base.starts_with("http://") &&
							page.starts_with(" data-ps3-license=\"" + id + "\"");
						if (auto it = licenses.find(id); it != licenses.end())
						{
							if (it->second.url != url) it->second.url.clear(); // Ambiguous matches stay disabled.
							it->second.standalone &= selected;
						}
						else if (licenses.size() < max_licenses)
							licenses.emplace(id, license_hint{std::move(url), selected});
						continue;
					}
					auto& dest = key ? keys : games;
					if (dest.size() >= 128 || std::any_of(dest.begin(), dest.end(), [&](const entry& e) { return e.url == url; }))
						continue;
					auto& item = dest.emplace_back(entry{std::move(name), std::move(url)});
					if (ext == ".pkg")
					{
						// Nexia Game Share reads the header. Plain file listings may have an ID.pkg filename.
						constexpr auto marker = " data-ps3-content=\""sv;
						auto id = std::string_view(item.name).substr(0, item.name.size() - ext.size());
						if (page.starts_with(marker))
						{
							id = page.substr(marker.size());
							const auto end = id.find('"');
							if (end == id.npos) continue;
							id = id.substr(0, end);
						}
						if (uwp_addon::valid_id(id)) item.content_id = id;
					}
				}
			}
			std::map<std::string, unsigned> packages;
			for (const auto& game : games)
				if (!game.content_id.empty()) ++packages[game.content_id];
			for (auto& game : games)
			{
				if (extension(game.name) == ".pkg")
				{
					if (game.content_id.empty()) continue;
					// Keep both selectable files in the ordinary list. Do not
					// pick one arbitrarily for a catalog install or license import.
					if (packages.at(game.content_id) != 1) game.content_id.clear();
					else if (auto it = licenses.find(game.content_id); it != licenses.end()) game.license_url = it->second.url;
					continue;
				}
				const auto stem = game.name.substr(0, game.name.rfind('.'));
				for (const auto& key : keys)
				{
					if (key.name.substr(0, key.name.rfind('.')) == stem)
					{
						game.key_url = key.url;
						break;
					}
				}
			}
			for (const auto& [id, hint] : licenses)
				if (hint.standalone && !hint.url.empty() && !packages.contains(id))
					games.push_back(entry{id, {}, {}, id, hint.url});
			std::sort(games.begin(), games.end(), [](const entry& a, const entry& b) { return a.name < b.name; });
		}

		struct transfer
		{
			progress& prog;
			const sink& write;
			std::uint64_t free_bytes;
			bool listing;
			bool sidecar = false;
			CURL* curl = nullptr;
			format type = format::unknown;
			std::string buffer{};
			std::string error{};
			std::unique_ptr<disc_zip> archive{};
			std::optional<std::uint64_t> separate_install_free{};

			bool identify()
			{
				const std::string_view data = buffer;
				const auto size = prog.total.load();
				if (data.size() >= 32 && data.starts_with("\x7fPKG"sv))
				{
					std::uint64_t declared = 0;
					for (unsigned i = 24; i < 32; ++i)
						declared = (declared << 8) | static_cast<unsigned char>(data[i]);
					if (data[6] != 0 || data[7] != 1 || declared != size || size < 192)
						return false;
					if (!uwp_game_location::fits_package(size, free_bytes, separate_install_free))
					{
						error = "Check free space for both the download and the PS3 installation drive.";
						return false;
					}
					type = format::pkg;
					return true;
				}
				if (data.size() >= 0x8006 && data.substr(0x8001, 5) == "CD001" && size % 2048 == 0)
				{
					type = format::iso;
					return true;
				}
				return false;
			}

			bool flush()
			{
				if (buffer.empty())
					return true;
				if (type == format::unknown && buffer.starts_with("PK\x03\x04"))
				{
					archive = std::make_unique<disc_zip>(prog, write, free_bytes - reserve);
					type = format::iso;
				}
				if (archive)
				{
					error = archive->feed(buffer);
					buffer.clear();
					return error.empty();
				}
				if (type == format::unknown && !identify())
				{
					if (error.empty()) error = invalid_file;
					return false;
				}
				if (!write(buffer.data(), buffer.size()))
				{
					error = "The game drive stopped accepting writes. Check the connection and free space.";
					return false;
				}
				buffer.clear();
				return true;
			}

			std::size_t receive(const char* data, std::size_t count)
			{
				const auto done = prog.received.load();
				if (prog.state.load() != phase::receiving)
					return 0;
				if (!done)
				{
					long status = 0;
					curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
					if (status != 200)
						return 0;
					curl_off_t length = -1;
					curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
					if (!listing && (length < 192 || length > (64ll << 30)))
					{
						error = length < 0 ? "The server must provide the game file size. Try a direct file link or a shared folder." : invalid_file;
						return 0;
					}
					if (!listing && static_cast<std::uint64_t>(length) + reserve > free_bytes)
					{
						error = "The selected location has too little free space for this download.";
						return 0;
					}
					prog.total = length > 0 ? static_cast<std::uint64_t>(length) : 0;
				}
				if (done + count > (sidecar ? 34 : listing ? max_listing : prog.total.load()))
				{
					error = listing ? "That folder is too large. Share a folder containing only your PS3 games." : invalid_file;
					return 0;
				}
				buffer.append(data, count);
				if (!listing && buffer.size() >= batch && !flush())
					return 0;
				prog.received = done + count;
				return count;
			}
		};

		std::size_t receive(char* data, std::size_t size, std::size_t n, void* ctx)
		{
			return static_cast<transfer*>(ctx)->receive(data, size * n);
		}

		int cancelled(void* ctx, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
		{
			return static_cast<progress*>(ctx)->state.load() == phase::cancelled;
		}

		std::string fetch(std::string& url, transfer& t)
		{
			if (!prepare(url, t.listing && !t.sidecar))
				return invalid_url;
			std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
			CURL* c = t.curl = handle.get();
			if (!c)
				return "Unable to start a download.";
			t.buffer.reserve(batch + CURL_MAX_WRITE_SIZE);
			const bool local = url.starts_with("http://");
			const auto roots = uwp_tls::roots();
			curl_blob ca{const_cast<char*>(roots.data()), roots.size(), CURL_BLOB_NOCOPY};
			curl_easy_setopt(c, CURLOPT_URL, url.c_str());
			curl_easy_setopt(c, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
			curl_easy_setopt(c, CURLOPT_PROXY, "");
			curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &ca);
			curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
			if (!local && !t.listing)
			{
#if LIBCURL_VERSION_NUM >= 0x075500
				if (curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https") == CURLE_OK)
#else
				if (curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS)) == CURLE_OK)
#endif
					curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
				curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
			}
			curl_easy_setopt(c, CURLOPT_USERAGENT, "NexiaRPCS3/Xbox");
			curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 45L);
			curl_easy_setopt(c, CURLOPT_TIMEOUT, t.sidecar ? 8L : t.listing ? 30L : 0L);
			curl_easy_setopt(c, CURLOPT_BUFFERSIZE, static_cast<long>(batch));
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive);
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &t);
			curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
			curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancelled);
			curl_easy_setopt(c, CURLOPT_XFERINFODATA, &t.prog);
			auto result = curl_easy_perform(c);
			long status = 0;
			curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
			// Some sources reject the first GET but accept a second request for the
			// same address. Try once on a fresh connection, preserving signed URLs.
			// Never replay after accepting data, on cancellation, or for keys/licenses.
			const bool retry = !t.sidecar && status == 400 && result == CURLE_HTTP_RETURNED_ERROR &&
				!t.prog.received.load() && t.error.empty() && t.prog.state.load() == phase::receiving;
			if (retry)
			{
				std::this_thread::sleep_for(250ms);
				if (t.prog.state.load() == phase::receiving)
				{
					curl_easy_setopt(c, CURLOPT_FRESH_CONNECT, 1L);
					curl_easy_setopt(c, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
					result = curl_easy_perform(c);
					curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
				}
			}
			if (t.prog.state.exchange(phase::checking) == phase::cancelled)
				return "Download cancelled.";
			if (!t.error.empty())
				return t.error;
			if (retry && status == 400)
				return "The server rejected the address twice (HTTP 400). Check the address or send a fresh direct link.";
			if (status && status != 200)
				return "Server returned HTTP " + std::to_string(status) + ". Check the address and access to the file.";
			if (result != CURLE_OK || status != 200)
				return "The transfer failed. Check the server, Wi-Fi and link, then try again.";
			if (!t.listing && (!t.prog.received.load() || t.prog.received.load() != t.prog.total.load() || !t.flush()))
				return t.error.empty() ? invalid_file : t.error;
			return {};
		}
	}

	std::string read_sidecar(std::string url, bool license)
	{
		if (url.empty()) return {};
		progress state;
		const sink unused;
		transfer t{state, unused, 0, true, true};
		if (!fetch(url, t).empty()) return {};
		if (t.buffer.size() == 16) return t.buffer;
		if (license || extension(url) == ".rap") return {};
		while (t.buffer.size() > 32 && (t.buffer.back() == '\r' || t.buffer.back() == '\n')) t.buffer.pop_back();
		if (t.buffer.size() != 32 || t.buffer.find_first_not_of("0123456789abcdefABCDEF") != t.buffer.npos) return {};
		return t.buffer;
	}

	bool validate_source(std::string& url, bool folder)
	{
		return prepare(url, folder);
	}

	std::string browse(std::string url, progress& prog, std::vector<entry>& games)
	{
		games.clear();
		const sink unused;
		transfer t{prog, unused, 0, true};
		if (auto error = fetch(url, t); !error.empty())
			return error;
		read_index(t.buffer, url, games);
		return games.empty() ? "No matching files. Choose games, packages or personal licenses in Nexia Game Share." : std::string{};
	}

	std::string download(std::string url, progress& prog, std::uint64_t free_bytes, const sink& write, format& type,
		std::optional<std::uint64_t> separate_install_free)
	{
		type = format::unknown;
		transfer t{prog, write, free_bytes, false};
		t.separate_install_free = separate_install_free;
		if (auto error = fetch(url, t); !error.empty())
			return error;
		if (t.archive)
			if (auto error = t.archive->finish(); !error.empty()) return error;
		type = t.type;
		return {};
	}
}
