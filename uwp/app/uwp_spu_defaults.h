#pragma once

#include <string_view>

namespace uwp_spu
{
	// Full releases of the 2011 game only. Don't match demos, other
	// Mortal Kombat games or arbitrary titles by their display names.
	inline constexpr unsigned mk9_edition(std::string_view serial)
	{
		if (serial == "BLUS30522" || serial == "BLES01132" ||
			serial == "NPUB30668" || serial == "NPEB00847") return 1;
		if (serial == "BLUS30902" || serial == "BLES01508") return 2;
		return 0;
	}

	inline constexpr bool lbp3_release(std::string_view serial)
	{
		constexpr std::string_view ids[] = {"BCUS98362", "NPUA81116", "BCES02068", "NPEA00515",
			"BCJS30095", "NPJA00123"};
		for (auto id : ids) if (serial == id) return true;
		return false;
	}

	// Applied before any explicit game settings. Keep the decoder and
	// verification policy independent of the recompiler block size.
	inline constexpr bool safe_blocks(std::string_view serial)
	{
		// LBP2 Special Edition shares the original game's Game Data ID.
		// Use the boot serial here. The original disc keeps its own policy.
		return serial == "BCUS98372" || mk9_edition(serial) || lbp3_release(serial);
	}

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
