#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_output
{
	// Set once before starting either shell. Changing the saved preference
	// must never resize the Vulkan and XAML swapchains independently.
	inline std::atomic<bool> prefer_1080p{};
	inline constexpr bool paired_glass(std::string_view title)
	{
		return title == "BCUS98148";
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
