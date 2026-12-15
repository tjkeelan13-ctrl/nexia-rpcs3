#pragma once

#include "uwp/app/uwp_pacing.h"
#include "util/atomic.hpp"
#include "Emu/Cell/timers.hpp"

namespace uwp_pacing
{
	// One RSX consumer. Sample before servicing the renderer. The atomic
	// compare inside wait closes the gap between checking and blocking.
	// Guest stores need no notification, the original timeout is retained.
	inline atomic_t<u32> generation{0};

	inline void notify_renderer_work()
	{
		if (active.load(std::memory_order_relaxed))
		{
			generation.fetch_add(1);
			generation.notify_one();
		}
	}

	template<class Site>
	inline void notify_label_write(u32 address, u32 size, Site site)
	{
		// Only the dynamically mapped PS3 context region can contain GCM
		// labels. No shared atomic access for main RAM or video memory.
		if (address < 0x1000'0000 || address >= 0xc000'0000) return;
		const auto label = static_cast<word>(watched_label.load(std::memory_order_relaxed));
		if (overlaps_label(label, address, size)) [[unlikely]]
		{
			const auto now = get_system_time();
			if (note_write(label, now)) uwp_guest_trace::publish_writer(now, site);
			label_signals.fetch_add(1, std::memory_order_relaxed);
			notify_renderer_work();
		}
	}

	inline void notify_label_write(u32 address, u32 size)
	{
		notify_label_write(address, size, [] { return uwp_guest_trace::writer_site{}; });
	}
}
