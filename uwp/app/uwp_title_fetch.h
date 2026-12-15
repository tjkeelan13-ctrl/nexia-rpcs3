#pragma once

#include "uwp_title_updates.h"
#include "uwp_game_download.h"
#include "uwp_game_location.h"
#include "uwp_tls.h"
#include "Crypto/sha1.h"
#include "Crypto/utils.h"
#include "Emu/vfs_config.h"
#include "Emu/Cell/Modules/cellSsl_loader.h"
#include "Utilities/File.h"

#include <curl/curl.h>
#include <memory>

namespace uwp_title_updates
{
	namespace detail
	{
		// PS3 update servers use the SCEI DNAS roots rather than public Web
		// PKI. Add only the five known roots, and only for this client. Pins
		// are SHA-256 of the unwrapped base64 DER from CA01.cer..CA05.cer,
		// cross-checked with RPCS3/discord-bot Clients/PsnClient/certificates.
		inline std::string firmware_roots()
		{
			static constexpr std::array<std::string_view, 5> pins{{
				"9db87b051e4b932530624abd284f3ca742513bacf2102ab743b36cfbd4033d48",
				"05ef7967fc1d38d60100d9dd36f0402c71151531bbedd2668c17aa15550bf38d",
				"026da1ffe36daf0431f4419c0d808b7dd27cbf699ab3a927f9102bf66dc03173",
				"806087146c5f43888c0b22877417022b8591509d9c191907bf635ff41efedddf",
				"b2c9918bad231212cebaf6be93ed5003511366c6528a699ec551926b9b934b55"
			}};
			const auto flash = g_cfg_vfs.get_dev_flash();
			std::string roots;
			for (unsigned i = 0; i < pins.size(); ++i)
			{
				fs::file cert{flash + cell_ssl::relative_path(i + 1)};
				if (!cert) continue;
				const auto size = cert.size();
				if (!size || size > 16384) continue;
				std::string bytes(static_cast<std::size_t>(size), '\0');
				if (cert.read(bytes.data(), size) != size) continue;
				std::string body;
				constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----", end = "-----END CERTIFICATE-----";
				if (bytes[0] == '\x30')
				{
					// Binary DER on some firmware images.
					constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
					unsigned bits = 0, value = 0;
					for (const unsigned char c : bytes)
					{
						value = (value << 8) | c;
						bits += 8;
						while (bits >= 6)
						{
							bits -= 6;
							body += alphabet[(value >> bits) & 63];
						}
					}
					if (bits) body += alphabet[(value << (6 - bits)) & 63];
					while (body.size() % 4) body += '=';
				}
				else
				{
					const auto first = bytes.find(begin), last = bytes.find(end);
					if (first == bytes.npos || last == bytes.npos || last <= first + begin.size()) continue;
					body = bytes.substr(first + begin.size(), last - first - begin.size());
					std::erase_if(body, [](char c) { return c == '\r' || c == '\n' || c == ' ' || c == '\t'; });
				}
				if (sha256_get_hash(body.data(), body.size(), true) != pins[i]) continue;
				roots += begin;
				roots += '\n';
				for (std::size_t pos = 0; pos < body.size(); pos += 64) roots += body.substr(pos, 64) + "\n";
				roots += end;
				roots += '\n';
			}
			return roots;
		}

		inline std::size_t receive(char* data, std::size_t size, std::size_t n, void* ctx)
		{
			if (!size || n > CURL_MAX_WRITE_SIZE / size) return 0;
			return (*static_cast<const uwp_game_download::sink*>(ctx))(data, size * n) ? size * n : 0;
		}

		inline int cancelled(void* ctx, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
		{
			return static_cast<uwp_game_download::progress*>(ctx)->state.load() == uwp_game_download::phase::cancelled;
		}

		// Private, fixed-host transport. Sony commonly lists plain HTTP for the
		// payload in its HTTPS XML. Never downgrade a URL, use a proxy, follow
		// redirects, or allow these URLs in the generic link downloader.
		inline std::string fetch(const std::string& url, const uwp_game_download::sink& sink,
			uwp_game_download::progress* progress = nullptr)
		{
			const bool secure = url.starts_with("https://");
			if (!secure && !progress) return "An authenticated PS3 update list is required.";
			std::string roots;
			if (secure)
			{
				roots = firmware_roots();
				if (roots.empty()) return "PS3 firmware certificates are missing. Repair firmware in Install and try again.";
				roots += uwp_tls::roots();
			}
			curl_blob blob{roots.data(), roots.size(), CURL_BLOB_NOCOPY};
			std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
			CURL* c = handle.get();
			if (!c) return "Unable to start the PS3 update request.";
			if ((secure && (curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob) != CURLE_OK ||
					curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
					curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK)) ||
				curl_easy_setopt(c, CURLOPT_URL, url.c_str()) != CURLE_OK ||
				curl_easy_setopt(c, CURLOPT_PROXY, "") != CURLE_OK ||
				curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
				curl_easy_setopt(c, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L) != CURLE_OK ||
				curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive) != CURLE_OK ||
				curl_easy_setopt(c, CURLOPT_WRITEDATA, &sink) != CURLE_OK)
				return "Could not configure the PS3 update connection.";
			curl_easy_setopt(c, CURLOPT_USERAGENT, "NexiaRPCS3/Xbox");
			curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
			curl_easy_setopt(c, CURLOPT_TIMEOUT, progress ? 0L : 30L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 45L);
			if (progress)
			{
				curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
				curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancelled);
				curl_easy_setopt(c, CURLOPT_XFERINFODATA, progress);
				curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 256L * 1024);
			}
			const auto rc = curl_easy_perform(c);
			long status = 0;
			curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
			if (rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CONNECT_ERROR || rc == CURLE_SSL_CACERT_BADFILE)
				return "Could not verify the PlayStation server. Check the console clock and firmware or use a local PKG.";
			if (status && status != 200) return "PlayStation update server returned HTTP " + std::to_string(status) + ".";
			if (rc != CURLE_OK || status != 200) return "PlayStation update transfer failed. Retry or use Install for a local PKG.";
			return {};
		}
	}

	inline result check(std::string_view title_id, std::string_view installed)
	{
		const auto url = manifest_url(title_id);
		if (url.empty() || !version_number(installed))
			return {"Check the game ID and installed version before updating.", {}, {}};
		std::string xml;
		const auto error = detail::fetch(url, [&](const char* data, std::size_t count)
		{
			if (count > manifest_limit - xml.size()) return false;
			xml.append(data, count);
			return true;
		});
		if (!error.empty()) return {error, {}, {}};
		return parse(xml, title_id, installed);
	}

	// The sink must be a temporary file discarded on any error. Do not
	// parse or install it before both digest and size checks have passed.
	inline std::string download(const package& p, uwp_game_download::progress& prog, std::uint64_t free_bytes,
		const uwp_game_download::sink& write, std::optional<std::uint64_t> separate_install_free = std::nullopt)
	{
		using uwp_game_download::phase;
		if (!valid_package(p) || !write) return "Invalid PS3 update. Check again.";
		if (!uwp_game_location::fits_package(p.size, free_bytes, separate_install_free))
			return "Free more space on the download and PS3 game drives.";
		prog.total = p.size;
		prog.received = 0;
		sha1_context ctx{};
		sha1_starts(&ctx);
		package_stream stream(p.size);
		std::string buffer;
		constexpr std::size_t batch = 256 * 1024;
		buffer.reserve(batch + CURL_MAX_WRITE_SIZE);
		bool disk_error = false;
		const auto error = detail::fetch(p.url, [&](const char* data, std::size_t count)
		{
			if (prog.state.load() != phase::receiving) return false;
			if (!stream.append(data, count, [&](const unsigned char* b, std::size_t n) { sha1_update(&ctx, b, n); }))
				return false;
			buffer.append(data, count);
			if (buffer.size() >= batch)
			{
				disk_error = !write(buffer.data(), buffer.size());
				if (disk_error) return false;
				buffer.clear();
			}
			prog.received += count;
			return true;
		}, &prog);
		if (prog.state.exchange(phase::checking) == phase::cancelled) return "Download cancelled.";
		constexpr auto disk_message = "Could not write the PS3 update. Check drive connection and free space.";
		if (disk_error) return disk_message;
		if (!error.empty()) return error;
		std::array<unsigned char, 20> digest{};
		sha1_finish(&ctx, digest.data());
		if (!stream.verified(p, digest)) return "PS3 update failed size or SHA-1 verification. Download it again.";
		if (!buffer.empty() && !write(buffer.data(), buffer.size())) return disk_message;
		return {};
	}
}
