#pragma once
#include "uwp_lbp_online.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cmath>

namespace uwp_recovery
{
	enum class mode { lbp, all, off };
	inline std::atomic<mode> selected{mode::lbp};
	inline constexpr const char* label(mode value)
	{
		return value == mode::all ? "All games" : value == mode::off ? "Off" : "LittleBigPlanet";
	}
	inline constexpr mode parse(std::string_view text)
	{
		return text == label(mode::off) ? mode::off : text == label(mode::all) ? mode::all : mode::lbp;
	}
	inline bool enabled(mode value, std::string_view id, std::string_view title,
		bool buffered, bool manual_stretch, std::uint64_t base_us)
	{
		if (!buffered || manual_stretch || base_us < 75'000 || id.empty()) return false;
		return value == mode::all || (value == mode::lbp && uwp_lbp::supported(id, title));
	}

	using us = std::uint64_t;
	constexpr us capacity(us base) { return std::max<us>(base, 150'000); }

	// Per mixer, with no additional work on XAudio callbacks. The reserve
	// is increased only after an actual underrun. Restore the base on boot.
	struct reserve
	{
		us target = 0, baseline = 0, last_change = 0;

		void restart(us base, us missing, bool fresh)
		{
			if (fresh || !target) target = base;
			baseline = missing;
			last_change = 0;
		}

		float update(us timestamp, us queued, us missing, float current)
		{
			if (missing >= baseline && missing - baseline >= 8'000) target = capacity(target);
			if (!target || (last_change && timestamp - last_change < 5'000)) return current;

			// SoundTouch emits batches. Stay at native speed in the normal
			// operating band and gradually adjust by at most 1% per block.
			const float fill = static_cast<float>(queued) / static_cast<float>(target);
			const float goal = std::clamp(1.f + (fill - 0.78f) * 0.25f, 0.88f, 1.f);
			if (goal != 1.f && std::abs(goal - current) < 0.009f) return current;
			if (current == goal) return current;
			last_change = timestamp;
			return std::clamp(goal, current - 0.01f, current + 0.01f);
		}
	};

	// A previously silent port may stay silent. Once *any* audio is back,
	// a completely empty block gets its normal grace period again.
	inline constexpr unsigned after_mix(unsigned expected, unsigned active)
	{
		return active ? std::min(expected, active - 1) : 0;
	}

	// A count of silent ports cannot distinguish a quiet effects channel
	// from a newly late voice channel. Only protect ports written in the
	// preceding period, and only when the usual policy would give up.
	struct stream_grace
	{
		unsigned last_written{}, waiting{};

		bool defer(unsigned missing, us age, us period, us queued)
		{
			const unsigned late = missing & last_written;
			if (!late || queued < 50'000 || age >= 2 * period + period / 2) return false;
			waiting |= late;
			return true;
		}

		struct result { bool attempted, recovered; };
		result finish(unsigned written)
		{
			const result r{waiting != 0, (waiting & written) != 0};
			last_written = written;
			waiting = 0;
			return r;
		}
	};
}
