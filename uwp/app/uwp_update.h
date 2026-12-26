#pragma once

#include <functional>
#include <string>

namespace uwp_update
{
	enum class status { unknown, checking, current, ahead, outdated, unavailable, limited };
	enum class request { started, running, too_soon, failed };

	struct report
	{
		status state = status::unknown;
		std::string latest;

		std::string badge() const
		{
			switch (state)
			{
			case status::checking: return "Checking...";
			case status::outdated: return "↑ Update " + latest;
			case status::current: return "Up to date";
			case status::ahead: return "Preview";
			case status::unavailable: return "? Check failed";
			case status::limited: return "? Try later";
			default: return {};
			}
		}

		bool needs_attention() const
		{
			return state == status::outdated || state == status::unavailable || state == status::limited;
		}

		std::string release_page() const
		{
			std::string url = "https://github.com/tjkeelan13-ctrl/nexia-rpcs3/releases";
			if (state == status::outdated) url += "/tag/v" + latest;
			return url;
		}
	};

	const std::string& app_version();
	report get_report();

	// Automatic checks run at launch and on return from long play sessions.
	// on_done runs once, on the worker thread or immediately on launch failure.
	request start(std::function<void()> on_done, bool manual = false);

	// Also used for dotted PS3 game versions with fewer components.
	int compare(const std::string& a, const std::string& b);
}
