#pragma once

#include <string>
#include <string_view>

namespace uwp_lbp::patchwork
{
	enum class provider { unknown, beacon, bonsai };

	struct status
	{
		provider server = provider::unknown;
		bool editable = false;
		bool join_key_set = false;
		std::string message;
		bool needs_repair = false;
	};

	// The shared Refresher configuration lives on the mounted dev_hdd0.
	// Inspecting files never changes them or tests a network connection.
	status inspect(const std::string& hdd);

	// Only call while no game is running. Empty result means success.
	// An empty join key restores Patchwork's randomized key.
	std::string set_provider(const std::string& hdd, provider target);
	std::string set_join_key(const std::string& hdd, std::string_view key);
	std::string recover(const std::string& hdd);
}
