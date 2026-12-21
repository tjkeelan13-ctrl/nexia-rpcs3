#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>

namespace uwp_read_peak
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using sample = std::array<word, 3>;

	enum class mount : word { other, bdvd, hdd0, hdd1, usb };

	// Keep the split and request class from the same completed read, even if
	// more than one PPU is loading assets. Never hold the gate during I/O.
	// Setup includes the mount queue and scheduling delays. The remainder
	// includes copying to guest memory. Neither includes emulated drive waits.
	class observer
	{
		std::mutex gate;
		sample peak{};

	public:
		void observe(wide start, wide transfer, wide end, wide requested, wide done,
			mount drive, word type, bool positioned)
		{
			if (!requested || transfer < start || end < transfer || end - start < 20'000) return;
			const auto elapsed = static_cast<word>((std::min)(end - start, wide{UINT32_MAX}));
			const auto setup = static_cast<word>((std::min)(transfer - start, wide{UINT32_MAX}));
			const auto bytes = static_cast<word>((std::min)(requested, wide{0xffffff}));
			const auto detail = (bytes << 8) | (word{done < requested} << 6) | (word{positioned} << 5)
				| ((type & 3u) << 3) | static_cast<word>(drive);
			std::lock_guard lock(gate);
			if (elapsed > peak[0]) peak = {elapsed, setup, detail};
		}

		sample read(bool consume)
		{
			std::lock_guard lock(gate);
			const auto result = peak;
			if (consume) peak = {};
			return result;
		}
	};

	inline observer stats;
}
