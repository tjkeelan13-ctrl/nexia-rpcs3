#include "uwp_guest_progress.h"

#include <cassert>
#include <thread>

int main()
{
	namespace gp = uwp_guest_progress;
	static_assert(sizeof(gp::sample) == 15 * sizeof(gp::word));
	gp::observer g;
	g.begin(1);
	g.ppu(1, 42, true, "_sys_lwcond_queue_wait");
	g.ppu(2, 42, true, "sys_spu_thread_group_join");
	g.ppu(3, 42, true, "sys_event_queue_receive");
	g.ppu(4, 42, true, "sys_net_bnet_poll");
	g.ppu(5, 42, true, "sceNpLookupWaitAsync");
	g.ppu(6, 42, true, "sys_timer_usleep");
	g.ppu(7, 42, true, "cellFsRead");
	g.ppu(8, 42, true, "cellVdecGetPicture");
	g.ppu(9, 42, true, "sys_rsx_context_attribute");
	g.ppu(10, 42, true, nullptr);
	g.ppu(11, 42, true, "unknown");
	g.ppu(12, 42, false, "sys_event_queue_receive");
	g.spu(1, 0, true);
	g.spu(2, 16, false);
	g.fifo(0, 20);
	auto s = g.result();
	assert(s.samples == 1 && s.ppu_ready == 1 && s.ppu_wait == 11);
	assert(s.ppu_sync == 2 && s.ppu_event == 1 && s.ppu_net == 2 && s.ppu_timer == 1);
	assert(s.ppu_file == 1 && s.ppu_media == 1 && s.ppu_gpu == 1 && s.ppu_other == 2);
	assert(s.spu_ready == 1 && s.spu_wait == 1 && s.rsx == 2 && !s.motion);

	g.begin(2);
	g.ppu(1, 84, false, nullptr);
	g.spu(1, 0, false);
	g.fifo(20, 20);
	s = g.result();
	assert(s.samples == 2 && s.ppu_wait == 0 && !s.ppu_sync && s.rsx == 1);
	assert(s.motion == (gp::compared | gp::ppu_changed | gp::get_changed));

	// Slot recycled with a new generation, and one returning after a gap.
	g.begin(3);
	g.ppu(1 + 4096, 42, false, nullptr);
	g.ppu(2, 84, true, "sys_mutex_lock");
	g.spu(1, 4, false);
	g.fifo(20, 40);
	assert(g.result().motion == (gp::compared | gp::spu_changed | gp::put_changed));
	g.begin(4);
	assert(!g.result().rsx && g.result().motion == gp::compared);
	g.begin(5);
	g.fifo(99, 99);
	assert(g.result().motion == gp::compared);

	// A new frame or new game starts a fresh comparison interval.
	g.begin(1);
	g.ppu(1, 100, true, "sys_event_flag_wait");
	g.spu(1, 100, false);
	g.fifo(20, 40);
	assert(!g.result().motion);
	g.begin(2);
	g.ppu(1, 100, true, "sys_event_flag_wait");
	g.spu(1, 100, false);
	g.fifo(20, 40);
	assert(g.result().motion == gp::compared);

	const auto old = gp::generation.load();
	gp::publish(old, g.result());
	assert(gp::read().samples == 2);
	gp::reset();
	gp::publish(old, g.result());
	assert(!gp::read().samples);
	const auto epoch = gp::generation.load();
	gp::publish(epoch, g.result());
	assert(gp::read().ppu_event == 1);
	{
		// A busy writer must never block the monitor.
		std::lock_guard lock(gp::summary_mutex);
		std::thread monitor([] { assert(!gp::read().samples); });
		monitor.join();
	}
	assert(gp::read().samples == 2);
	gp::publish(epoch, {});
	assert(!gp::read().samples);
}
