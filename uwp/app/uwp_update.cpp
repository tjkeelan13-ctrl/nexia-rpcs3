#include "stdafx.h"
#include "uwp_update.h"
#include "uwp_update_release.h"
#include "uwp_tls.h"
#include "util/logs.hpp"

#include <windows.h>
#include <curl/curl.h>

#include <chrono>
#include <mutex>

LOG_CHANNEL(upd_log, "Update");

namespace uwp_update
{
	namespace
	{
		// "latest" skips pre-releases, which is what the port publishes, so this lists them all.
		constexpr const char* c_url = "https://api.github.com/repos/tjkeelan13-ctrl/nexia-rpcs3/releases?per_page=10";
		constexpr usz c_max_answer = 2u << 20;

		const std::string g_app_version = RPCS3_XBOX_VERSION;
		std::mutex g_mutex;
		report g_report;
		using steady = std::chrono::steady_clock;
		steady::time_point g_last_check{};

		struct start_args
		{
			std::function<void()> on_done;
		};

		usz curl_append(char* data, usz size, usz n, void* user)
		{
			std::string& out = *static_cast<std::string*>(user);
			if (!size || n > (c_max_answer - out.size()) / size)
				return 0;
			out.append(data, size * n);
			return size * n;
		}

		std::string fetch(long& http)
		{
			std::string answer;
			CURL* c = curl_easy_init();
			if (!c)
				return answer;
			const std::string agent = fmt::format("RPCS3Xbox/%s", g_app_version);
			curl_slist* list = nullptr;
			list = curl_slist_append(list, "Accept: application/vnd.github+json");
			list = curl_slist_append(list, "X-GitHub-Api-Version: 2022-11-28");
			const std::string_view roots = uwp_tls::roots();
			curl_blob blob{const_cast<char*>(roots.data()), roots.size(), CURL_BLOB_NOCOPY};
			char error[CURL_ERROR_SIZE]{};
			curl_easy_setopt(c, CURLOPT_URL, c_url);
			curl_easy_setopt(c, CURLOPT_USERAGENT, agent.c_str());
			curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
			curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
			curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
			curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
			curl_easy_setopt(c, CURLOPT_ERRORBUFFER, error);
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_append);
			curl_easy_setopt(c, CURLOPT_WRITEDATA, &answer);
			const CURLcode res = curl_easy_perform(c);
			http = 0;
			if (res == CURLE_OK)
				curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
			else
				upd_log.warning("Update check failed: %s (%s)", curl_easy_strerror(res), error);
			curl_slist_free_all(list);
			curl_easy_cleanup(c);
			return answer;
		}

		void finish(report r, const start_args& args)
		{
			{
				std::lock_guard lock(g_mutex);
				g_report = std::move(r);
				g_last_check = steady::now();
			}
			if (args.on_done) args.on_done();
		}

		DWORD WINAPI check_thread(void* arg)
		{
			const std::unique_ptr<start_args> args(static_cast<start_args*>(arg));
			long http = 0;
			const std::string answer = fetch(http);
			report result;
			result.state = http == 429 || http == 403 ? status::limited : status::unavailable;
			if (http == 200)
			{
				result.latest = feed::reader(answer).newest();
				if (!result.latest.empty() && feed::parse_version(g_app_version))
				{
					const int cmp = compare(result.latest, g_app_version);
					result.state = cmp > 0 ? status::outdated : cmp < 0 ? status::ahead : status::current;
					upd_log.notice("Update check: installed %s, newest Xbox release %s", g_app_version, result.latest);
				}
				else
					upd_log.warning("Update check: no usable Xbox package information");
			}
			else if (http)
				upd_log.warning("Update check: GitHub answered %d", http);
			finish(std::move(result), *args);
			return 0;
		}
	}

	const std::string& app_version()
	{
		return g_app_version;
	}

	report get_report()
	{
		std::lock_guard lock(g_mutex);
		return g_report;
	}

	request start(std::function<void()> on_done, bool manual)
	{
		{
			std::lock_guard lock(g_mutex);
			const auto state = g_report.state;
			if (state == status::checking) return request::running;
			const auto interval = !manual ? std::chrono::hours(4) :
				state == status::limited ? std::chrono::minutes(5) :
				state == status::unavailable ? std::chrono::seconds(5) : std::chrono::seconds(60);
			if (state != status::unknown && steady::now() - g_last_check < interval) return request::too_soon;
			g_report = {status::checking, {}};
		}

		auto* args = new start_args{std::move(on_done)};
		// Give the TLS handshake enough stack space.
		if (const HANDLE h = CreateThread(nullptr, 2 * 1024 * 1024, check_thread, args, 0, nullptr))
		{
			CloseHandle(h);
			return request::started;
		}
		finish({status::unavailable, {}}, *args);
		delete args;
		return request::failed;
	}

	int compare(const std::string& a, const std::string& b)
	{
		usz i = 0, j = 0;
		while (i < a.size() || j < b.size())
		{
			u64 x = 0, y = 0;
			for (; i < a.size() && a[i] != '.'; i++)
				x = x * 10 + (a[i] - '0');
			for (; j < b.size() && b[j] != '.'; j++)
				y = y * 10 + (b[j] - '0');
			if (x != y)
				return x < y ? -1 : 1;
			i++;
			j++;
		}
		return 0;
	}
}
