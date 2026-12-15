#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_output
{
	// Set once before starting either shell. Changing the saved preference
	// must never resize the Vulkan and XAML swapchains independently.
	inline std::atomic<bool> prefer_1080p{};
	// .68 and .69 stored only a positive opt-in. A separate opt-out
	// keeps both existing opt-ins and new installs on Normal.
	inline constexpr char classic_glass_marker[] = "lbp1_classic";
	inline std::atomic<bool> classic_lbp1{};
	inline constexpr char classic_effects_marker[] = "lbp1_classic_effects";
	inline std::atomic<bool> classic_effects{};
	inline constexpr bool paired_glass(std::string_view title, bool classic)
	{
		return !classic && title == "BCUS98148";
	}
	struct dimensions
	{
		std::uint32_t width, height;
		bool direct;
	};
	inline constexpr dimensions choose(bool xaml, bool full)
	{
		return xaml && !full ? dimensions{1280, 720, true} : dimensions{1920, 1080, false};
	}
	inline dimensions active = choose(false, true);
}
