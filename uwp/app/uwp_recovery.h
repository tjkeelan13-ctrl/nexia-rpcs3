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
		float smoothed = 1.f;
		bool cold = true, recovering = false;

		void restart(us base, us missing, bool fresh)
		{
			if (fresh || !target) target = base;
			baseline = missing;
			last_change = 0;
			cold = true;
			recovering = false;
		}

		float update(us timestamp, us queued, us missing, float current)
		{
			if (missing >= baseline && missing - baseline >= 8'000) target = capacity(target);
			if (!target || (last_change && timestamp - last_change < 5'000)) return current;

			// SoundTouch emits batches. Stay at native speed in the normal
			// operating band and gradually adjust by at most 1% per block.
			last_change = timestamp;
			const float fill = static_cast<float>(queued) / static_cast<float>(target);
			// Filter normal SoundTouch batch boundaries. React immediately to
			// a drained queue, and use separate entry and exit thresholds.
			smoothed = cold || fill < 0.35f ? fill : smoothed + (fill - smoothed) * 0.20f;
			cold = false;
			if (smoothed < 0.64f) recovering = true;
			if (smoothed >= 0.80f) recovering = false;
			const float goal = recovering ? std::clamp(1.f + (smoothed - 0.80f) * 0.20f, 0.88f, 1.f) : 1.f;
			if (goal != 1.f && std::abs(goal - current) < 0.009f) return current;
			if (current == goal) return current;
			return std::clamp(goal, current - 0.01f, current + 0.01f);
		}
	};

	// A low output queue must not make the PS3 mixer ask producers for
	// blocks at twice the normal rate. Carry minor host wake-up error into
	// the next deadline, never a whole stall. Freeze it while polling tags.
	struct block_clock
	{
		us due{}, previous{}, interval{};

		us period(us last, us nominal, us queued, us target)
		{
			if (interval && last == previous) return interval;
			const us shortfall = queued < target ? target - queued : 0;
			const us excess = queued > target ? queued - target : 0;
			const us adjusted = nominal - std::min(nominal / 20, shortfall / 100)
				+ std::min(nominal / 5, excess / 25);
			const us late = due && last > due ? std::min(last - due, nominal / 12) : 0;
			const us early = due > last ? std::min(due - last, nominal / 12) : 0;
			interval = adjusted + early - late;
			previous = last;
			due = last + interval;
			return interval;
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
		unsigned empty_run{}, cooldown{};

		bool defer(unsigned missing, us age, us period, us queued)
		{
			const unsigned late = missing & last_written;
			if (!late || cooldown || queued < 50'000 || age >= period + 1'000) return false;
			waiting |= late;
			return true;
		}

		struct result { bool attempted, recovered; };
		result finish(unsigned written)
		{
			const result r{waiting != 0, (waiting & written) != 0};
			if (cooldown) --cooldown;
			if (r.attempted && !r.recovered) cooldown = 32;
			if (written) empty_run = 0;
			last_written = written;
			waiting = 0;
			return r;
		}

		// Advance the game and notify its producers even when a block is
		// missing. Draw on the existing reserve for at most three periods.
		// Explicitly written silence always goes through the normal mix.
		bool bridge(us queued, us period)
		{
			if (empty_run >= 3) return false;
			++empty_run;
			return queued >= 50'000 + period;
		}
	};
}
