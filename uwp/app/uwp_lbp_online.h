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

	inline constexpr std::array<guide, 4> guides{{
		{"Beacon setup", "Open LBP Union and choose Patch RPCS3.", "https://www.lbpunion.com/beacon/"},
		{"Beacon account", "Open the Beacon community site to register or sign in.", "https://beacon.lbpunion.com/"},
		{"Bonsai setup", "Open the RPCS3 guide for Bonsai, formerly Refresh.", "https://docs.lbpbonsai.com/rpcs3.html"},
		{"Bonsai account", "Register with Bonsai before connecting in the game.", "https://lbp.lbpbonsai.com/register"}
	}};
}
