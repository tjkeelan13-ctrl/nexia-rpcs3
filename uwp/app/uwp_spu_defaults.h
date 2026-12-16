#pragma once

#include <string_view>

namespace uwp_spu
{
	inline constexpr bool is_infamous(std::string_view serial)
	{
		// Only full-game serials. The demo, sequel and Festival of Blood
		// have separate executables and do not inherit this policy.
		constexpr std::string_view titles[] = {
			"BCAS20074", "BCAS20180", "BCES00220", "BCES00591", "BCES00609",
			"BCJS30037", "BCJS70018", "BCKS10082", "BCKS10172", "BCUS90943",
			"BCUS98119", "NPEA00252", "NPEA00257", "NPHA80103", "NPUA80480"
		};
		for (const auto id : titles)
			if (serial == id) return true;
		return false;
	}
}
