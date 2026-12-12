#pragma once

// Waiting for a free slot must not prevent the interrupt handler from draining the
// event queue. The engine thread is exempt from the context lock. Context IDs can
// be reused during the wait, so reject a replacement with a different event port.
namespace sys_rsx_internal
{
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
