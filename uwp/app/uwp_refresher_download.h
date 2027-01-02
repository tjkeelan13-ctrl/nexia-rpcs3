#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include "uwp_game_uninstall_win.h"
#include "uwp_storage.h"
#include "uwp_tls.h"
#include "Crypto/utils.h"
#include <curl/curl.h>
#endif

namespace uwp_lbp::refresher
{
	// GitHub release asset 663183100. Change the version, size and checksum
	// together. No external input selects a release, destination or filename.
	inline constexpr const char* release_url =
		"https://github.com/LittleBigRefresh/Refresher/releases/download/v2.3.4/Refresher-windows-x64-Portable.zip";
	inline constexpr std::size_t archive_size = 5104781;
	inline constexpr std::string_view archive_hash = "b13b4fd8357de5cdd0194a5da3fc68e33de98bcdd12095d5cfd1ac66fcc676c5";

	inline std::string destination(std::string hdd)
	{
		std::replace(hdd.begin(), hdd.end(), '\\', '/');
		// D: is Xbox developer storage. Never prepare an unrelated USB drive
		// when the active PS3 installation is still on the console.
		if (hdd.empty() || hdd.front() < 'E' || hdd.front() > 'Z' ||
			hdd.substr(1) != ":/RPCS3/dev_hdd0/") return {};
		return hdd.substr(0, 3) + "RPCS3/Refresher-2.3.4-Windows.zip";
	}

	inline bool release_redirect(std::string_view url)
	{
		// Signed, short-lived GitHub redirect. Leave the query bytes intact.
		constexpr std::string_view prefix =
			"https://release-assets.githubusercontent.com/github-production-release-asset/581280236/";
		if (url.size() > 8192 || !url.starts_with(prefix)) return false;
		url.remove_prefix(prefix.size());
		const auto query = url.find('?');
		if (query == 0 || query == url.npos || query + 1 == url.size() ||
			url.substr(0, query).find_first_not_of("0123456789abcdefABCDEF-") != url.npos) return false;
		for (unsigned char c : url)
			if (c < 0x21 || c > 0x7e || c == '#' || c == '\\') return false;
		return true;
	}

	struct response
	{
		long status = 0;
		std::string redirect, bytes;

		static std::size_t append(char* data, std::size_t size, std::size_t count, void* opaque)
		{
			auto& out = static_cast<response*>(opaque)->bytes;
			if (!size || out.size() > archive_size || count > (archive_size - out.size()) / size) return 0;
			out.append(data, size * count);
			return size * count;
		}
	};

	enum class existing { absent, present, unavailable };

	// The production path never extracts or launches the Windows program.
	template <class Disk, class Request, class Hash>
	std::string save(const std::string& hdd, Disk& disk, Request request, Hash hash)
	{
		const auto path = destination(hdd);
		if (path.empty()) return "Use Download Refresher to get the Windows tool on your PC.";
		if (!disk.ready(path))
			return "Connect the USB drive holding your PS3 data and try again.";

		const auto verified = [&](const std::string& bytes)
		{
			return bytes.size() == archive_size && hash(bytes) == archive_hash;
		};
		response reply;
		const auto found = disk.read(path, reply.bytes);
		if (found == existing::present && verified(reply.bytes)) return {};
		if (found != existing::absent)
			return "Cannot verify the existing Refresher ZIP. Check the drive or move that file first. Nothing was overwritten.";

		if (!disk.space(path)) return "Refresher needs at least 6 MB free on the USB drive.";
		if (!request(release_url, reply)) return "Could not download Refresher from GitHub. Retry when connected.";
		if (reply.status == 301 || reply.status == 302 || reply.status == 303 || reply.status == 307 || reply.status == 308)
		{
			if (!release_redirect(reply.redirect)) return "GitHub returned an unexpected download address.";
			const std::string url = std::move(reply.redirect);
			reply = {};
			if (!request(url, reply)) return "Could not download the Refresher ZIP from GitHub. Try again.";
		}
		if (reply.status != 200 || !verified(reply.bytes))
			return "The Refresher download did not match the official release. No file was saved.";
		if (!disk.ready(path) || !disk.create(path, reply.bytes))
			return "Could not save Refresher. Check your USB drive, free space and existing files.";
		reply.bytes.clear();
		if (disk.read(path, reply.bytes) != existing::present || !verified(reply.bytes))
			return "Could not verify the saved ZIP. Do not open it. Check the USB drive.";
		return {};
	}

#ifdef _WIN32
	// Never enable automatic redirects. Check the sole redirect before
	// contacting another host, and never expose its temporary signed URL.
	inline bool fetch(const std::string& url, response& reply)
	{
		if (url != release_url && !release_redirect(url)) return false;
		const auto roots = uwp_tls::roots();
		curl_blob blob{const_cast<char*>(roots.data()), roots.size(), CURL_BLOB_NOCOPY};
		std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
		CURL* c = handle.get();
		if (!c || curl_easy_setopt(c, CURLOPT_URL, url.c_str()) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_PROXY, "") != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_USERAGENT, "NexiaRPCS3/Xbox") != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_TIMEOUT, url == release_url ? 35L : 90L) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(archive_size)) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, response::append) != CURLE_OK ||
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &reply) != CURLE_OK ||
			curl_easy_perform(c) != CURLE_OK ||
			curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &reply.status) != CURLE_OK) return false;
		char* redirect = nullptr;
		if (reply.status != 200 && curl_easy_getinfo(c, CURLINFO_REDIRECT_URL, &redirect) == CURLE_OK && redirect)
			reply.redirect = redirect;
		return true;
	}

	struct usb_drive
	{
		using win = uwp_game_uninstall::windows_disk;
		std::unique_ptr<win::item> root, game;

		bool ready(const std::string& path)
		{
			const auto parent = path.substr(0, path.rfind('/'));
			auto a = win::open(parent, true, false);
			auto b = win::open(parent + "/dev_hdd0", true, false);
			if (!a || !b || a->stamp.volume != b->stamp.volume) return false;
			if (root && (root->stamp.volume != a->stamp.volume || root->stamp.file != a->stamp.file ||
				game->stamp.file != b->stamp.file || game->stamp.created != b->stamp.created)) return false;
			root = std::move(a);
			game = std::move(b);
			return true;
		}

		static bool space(const std::string& path)
		{
			fs::device_stat st{};
			return fs::statfs(path.substr(0, 3), st) && st.avail_free >= (6u << 20);
		}

		existing read(const std::string& path, std::string& bytes) const
		{
			fs::stat_t st{};
			if (!fs::get_stat(path, st))
				return fs::g_tls_error == fs::error::noent ? existing::absent : existing::unavailable;
			if (st.is_directory || st.is_symlink || st.size != archive_size) return existing::unavailable;
			const auto pin = win::open(path, false, false);
			if (!pin || pin->stamp.volume != root->stamp.volume || pin->stamp.bytes != archive_size) return existing::unavailable;
			fs::file input{path};
			bytes.resize(archive_size + 1);
			DWORD got = 0;
			if (!input || !ReadFile(input.get_handle(), bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) ||
				got != archive_size) return existing::unavailable;
			bytes.resize(archive_size);
			return existing::present;
		}

		static bool create(const std::string& path, const std::string& bytes)
		{
			const auto temp = fs::generate_neighboring_path(path, 0);
			fs::file out{temp, fs::write_new};
			if (!out) return false;
			const bool ok = uwp_storage::write_all(out, bytes.data(), bytes.size()) && FlushFileBuffers(out.get_handle());
			out.close();
			if (ok && fs::rename(temp, path, false)) return true;
			fs::remove_file(temp);
			return false;
		}
	};
#endif
}

#ifdef _WIN32
namespace uwp_lbp
{
	inline std::string download_refresher(const std::string& hdd)
	{
		refresher::usb_drive disk;
		return refresher::save(hdd, disk, refresher::fetch, [](const std::string& bytes)
		{
			return sha256_get_hash(bytes.data(), bytes.size(), true);
		});
	}
}
#endif
