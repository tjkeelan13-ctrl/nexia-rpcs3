#include "uwp_stall_capture.h"
#include <cassert>

using uwp_stall_capture::detector;
using uwp_stall_capture::event;

int main()
{
	detector d;
	// Startup compilation before the first guest frame never opens a gap.
	for (unsigned ms = 0; ms < 120'000; ms += 500)
		assert(d.tick(ms, 0, false, 0).kind == event::none);

	// Reproduce a long load with ongoing background work. Neither host
	// presents nor compiler counters are inputs to the guest-frame timer.
	for (unsigned ms = 0; ms <= 113'000; ms += 500)
	{
		const auto hit = d.tick(120'000 + ms, 729, false, 0);
		const auto expected = ms == 3'000 ? event::gap_3s : ms == 10'000 ? event::gap_10s :
			ms == 30'000 ? event::gap_30s : event::none;
		assert(hit.kind == expected);
		assert(hit.gap_ms == (expected == event::none ? 0u : ms));
	}
	const auto recovery = d.tick(233'500, 733, false, 0);
	assert(recovery.kind == event::recovered && recovery.gap_ms == 113'500);
	assert(d.tick(234'000, 734, false, 0).kind == event::none);
	assert(d.tick(235'500, 734, false, 0).kind == event::none);
	assert(d.tick(236'999, 734, false, 0).kind == event::none);
	assert(d.tick(237'000, 735, false, 0).kind == event::none);
	assert(d.tick(238'600, 735, false, 0).kind == event::none);
	const auto repeated = d.tick(240'100, 735, false, 0);
	assert(repeated.kind == event::gap_3s && repeated.gap_ms == 3'100);

	// Pause after the first capture. The owner keeps the last marker.
	// Neither opening the menu nor a frame on resume signals recovery.
	assert(d.tick(240'600, 735, true, 0).kind == event::none);
	assert(d.tick(254'000, 735, true, 0).kind == event::none);
	assert(d.tick(254'500, 736, false, 0).kind == event::none);
	assert(d.tick(256'000, 736, false, 0).kind == event::none);
	assert(d.tick(257'500, 736, false, 0).kind == event::gap_3s);
	assert(d.tick(258'000, 736, false, 11).kind == event::none);
	assert(d.tick(258'500, 737, false, 11).kind == event::none);

	// Even when both lifecycle flags already latched, the full serial
	// changes on another suspend/resume completed between polls.
	assert(d.tick(260'000, 737, false, 11).kind == event::none);
	assert(d.tick(261'500, 737, false, 19).kind == event::none);
	assert(d.tick(263'000, 737, false, 19).kind == event::none);
	assert(d.tick(264'500, 737, false, 19).kind == event::gap_3s);
	assert(d.tick(266'500, 738, false, 19).kind == event::none);
	assert(d.tick(270'000, 738, false, 19).kind == event::none);
	assert(d.tick(271'500, 738, false, 19).kind == event::none);
	assert(d.tick(273'000, 738, false, 19).kind == event::gap_3s);

	// Reset counters, backwards time, and a new boot at high steady uptime.
	assert(d.tick(273'500, 0, false, 19).kind == event::none);
	assert(d.tick(274'000, 1, false, 19).kind == event::none);
	assert(d.tick(275'500, 1, false, 19).kind == event::none);
	assert(d.tick(1, 1, false, 19).kind == event::none);
	d = {};
	constexpr std::uint64_t start = UINT32_MAX - 500u;
	assert(d.tick(start, 1, false, 0).kind == event::none);
	assert(d.tick(start + 1'500, 1, false, 0).kind == event::none);
	assert(d.tick(start + 3'000, 1, false, 0).kind == event::gap_3s);
}
