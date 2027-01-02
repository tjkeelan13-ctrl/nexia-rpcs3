#pragma once

#include <cstdint>

namespace uwp_stall_capture
{
	enum class event : std::uint32_t { none, gap_3s, gap_10s, gap_30s, recovered };

	struct signal
	{
		event kind{};
		std::uint32_t gap_ms{};
	};

	// One detector per boot on the monitor thread. Only new guest frames
	// count as progress here. A busy compiler or a shell presenting the
	// last picture can keep the regular watchdog healthy during a long load.
	class detector
	{
		std::uint64_t last_poll{}, last_frame{};
		std::uint32_t previous_frames{}, previous_lifecycle{};
		event reported{};

	public:
		constexpr signal tick(std::uint64_t now_ms, std::uint32_t frames, bool hold, std::uint32_t lifecycle) noexcept
		{
			// Nominal polls are 500 ms apart. A delayed monitor cannot tell
			// which work stopped first. Start a fresh interval after a hole,
			// pause or lifecycle edge, including suspend/resume between polls.
			const bool boundary = !previous_frames || hold || frames < previous_frames ||
				lifecycle != previous_lifecycle || now_ms < last_poll || now_ms - last_poll >= 2'000;
			const bool advanced = frames > previous_frames;
			last_poll = now_ms;
			previous_frames = hold ? 0 : frames;
			previous_lifecycle = lifecycle;

			const std::uint64_t elapsed = boundary ? 0 : now_ms - last_frame;
			const auto duration = static_cast<std::uint32_t>(elapsed > UINT32_MAX ? UINT32_MAX : elapsed);
			if (boundary || advanced)
			{
				const bool resumed = !boundary && reported != event::none;
				last_frame = now_ms;
				reported = event::none;
				return resumed ? signal{event::recovered, duration} : signal{};
			}

			const auto stage = duration >= 30'000 ? event::gap_30s :
				duration >= 10'000 ? event::gap_10s : duration >= 3'000 ? event::gap_3s : event::none;
			if (stage == reported) return {};
			reported = stage;
			return {stage, duration};
		}
	};
}
