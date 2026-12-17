#pragma once

// Waiting for a free slot must not prevent the interrupt handler from draining the
// event queue. The engine thread is exempt from the context lock. Context IDs can
// be reused during the wait, so reject a replacement with a different event port.
namespace sys_rsx_internal
{
	// Evaluate the flags after the guest handler mask. A second VBlank
	// can survive without the primary bit. A mixed event stays urgent.
	constexpr bool dedicated_blank(bool dedicated, unsigned long long flags, unsigned long long blank_mask)
	{
		return dedicated && flags && !(flags & ~blank_mask);
	}

	// When a long load fills the 32-entry queue, retrying a VBlank every
	// 100 us competes with the PPU that must empty it. Only the dedicated
	// VBlank producer backs off. Flip, user and display events stay urgent.
	struct blank_pressure
	{
		unsigned retries{};
		unsigned burst{};

		unsigned retry_us(bool display_tick)
		{
			if (!display_tick) return 100;
			if (retries < 9) ++retries;
			return retries <= 2 ? 100 : retries <= 8 ? 500 : 1'000;
		}

		// A blocked producer may have hundreds of overdue notifications.
		// Let the consumer run between small groups without dropping a tick
		// or changing its timestamp. Normal frame pacing bypasses this path.
		bool yield_after_tick(bool active, unsigned long long lateness, unsigned long long period)
		{
			if (!active || !period || lateness / period < 8)
			{
				burst = 0;
				return false;
			}
			if (++burst < 4) return false;
			burst = 0;
			return true;
		}
	};

	template <typename Context, typename Lock, typename Wait, typename Relock, typename Find>
	bool wait_for_event_space(Context*& ctx, Lock* lock, Wait wait, Relock relock, Find find)
	{
		if (!lock || !lock->owns_lock())
		{
			wait();
			return true;
		}

		const auto id = ctx->id();
		const auto port = ctx->fw.rsx_event_port;
		ctx = nullptr;
		lock->unlock();
		wait();

		if (!relock(*lock))
			return false;
		auto* current = find(id);
		if (!current || current->fw.rsx_event_port != port)
			return false;
		ctx = current;
		return true;
	}
}
