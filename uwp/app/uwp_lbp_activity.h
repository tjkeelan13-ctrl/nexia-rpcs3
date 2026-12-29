#pragma once
#include "uwp_save_routes.h"
#include <string>

namespace uwp_lbp_activity
{
	using word = std::uint32_t;
	constexpr bool tracked(word title) { return title >= 1 && title <= 3; }

	// Activity is local to a PS3 user, never proof of any particular item.
	// Missing files can be normal at first launch or during save rotation.
	constexpr const char* describe(word mask)
	{
		using namespace uwp_save_routes;
		if (mask & (directory_error | transfer_error | open_error)) return "File error seen";
		if (mask & (little_write | little_rename)) return "Progress file updated";
		if (mask & (big_write | big_rename)) return "Content file updated";
		if (mask & (little_read | big_read)) return "Read only so far";
		if (mask & (created | opened_read | opened_write)) return "Opened";
		return "No file activity seen";
	}

	inline std::string status_for(word user)
	{
		const auto activity = uwp_save_routes::local_activity(user);
		std::string result = describe(activity & 65535u);
		const auto updates = activity >> 16;
		if (updates) result += "    /    Progress file changes " + std::to_string(updates);
		return result;
	}

	inline std::string summary()
	{
		using namespace uwp_save_routes;
		const auto p2 = player_two();
		std::string line = "LBP files    P1 ";
		line += describe(activity_for(uwp_profiles::active.load()));
		line += "    /    P2 ";
		line += p2 ? describe(activity_for(p2)) : "No assignment";
		return line;
	}

	// Preserve real gap data, earlier timing columns and the report limit.
	// Use the title saved with this window, never the next game's title.
	template<class Row>
	bool pack(Row& out, const uwp_save_routes::report& value)
	{
		const word title = out[523];
		if (!tracked(title) || !(value[0] | value[1]) || out[387] || out[392] || out[393]) return false;
		const word optional = title == 3 ? 0x3b00u : title == 2 ? 0x2900u : 0x900u;
		if ((out[351] & ~optional) != (0x4e320000u | title)) return false;
		unsigned bytes = 80 + 18;
		for (word n : out)
		{
			bytes += 2;
			while (n >= 10) { n /= 10; ++bytes; }
		}
		if (bytes > 4096) return false;
		out[351] |= 0x4000u;
		out[392] = value[0];
		out[393] = value[1];
		return true;
	}
}
