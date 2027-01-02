#pragma once

#include <array>
#include <string_view>

namespace uwp_lbp
{
	// Limit the shortcut to the three PS3 platformers. The game metadata
	// cannot supply a path fragment or an address for a phone to open.
	inline bool supported(std::string_view id, std::string_view title)
	{
		if (id.size() != 9) return false;
		for (unsigned i = 0; i < id.size(); ++i)
		{
			if (i < 4 ? id[i] < 'A' || id[i] > 'Z' : id[i] < '0' || id[i] > '9')
				return false;
		}
		std::array<char, 80> normalized{};
		unsigned n = 0;
		for (unsigned char c : title)
		{
			if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
			if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
			{
				if (n == normalized.size()) return false;
				normalized[n++] = static_cast<char>(c);
			}
		}
		std::string_view name(normalized.data(), n);
		if (!name.starts_with("littlebigplanet")) return false;
		name.remove_prefix(std::string_view("littlebigplanet").size());
		if (name.starts_with("1") || name.starts_with("2") || name.starts_with("3"))
			name.remove_prefix(1);
		return name.empty() || name == "gameoftheyearedition" || name == "goty" ||
			name == "specialedition" || name == "extrasedition" || name == "marveledition" ||
			name == "extras" || name == "playstation3";
	}

	struct guide
	{
		const char* label;
		const char* detail;
		const char* address;
	};

	inline constexpr unsigned beacon_register = 1;
	inline constexpr unsigned beacon_approval = 2;
	inline constexpr unsigned refresher_release = 3;
	inline constexpr unsigned bonsai_setup = 4;
	inline constexpr unsigned bonsai_register = 5;
	inline constexpr unsigned infinite_account = 6;

	inline constexpr std::array<guide, 7> guides{{
		{"Beacon setup", "Open LBP Union and choose Patch RPCS3.", "https://www.lbpunion.com/beacon/"},
		{"Register with Beacon", "Use your exact RPCN name. Verify your email and set up 2FA.", "https://beacon.lbpunion.com/register"},
		{"Approve Beacon connection", "After the first 403, approve your RPCS3 request and retry.", "https://beacon.lbpunion.com/authentication"},
		{"Download Refresher", "Open the latest release for your computer on GitHub.", "https://github.com/LittleBigRefresh/Refresher/releases/latest"},
		{"Bonsai setup", "Open the RPCS3 guide for Bonsai, formerly Refresh.", "https://docs.lbpbonsai.com/rpcs3.html"},
		{"Bonsai account", "Register with Bonsai before connecting in the game.", "https://lbp.lbpbonsai.com/register"},
		{"Infinite account", "Refresher advises caution with Infinite. Use a separate password.", "https://infinitelbp.com/login"}
	}};
}
