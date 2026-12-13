#pragma once

#include "uwp/app/uwp_pacing.h"
#include "util/atomic.hpp"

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
}
