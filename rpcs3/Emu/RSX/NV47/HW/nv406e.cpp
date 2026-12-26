#include "stdafx.h"
#include "nv406e.h"
#include "nv47_sync.hpp"

#include "Emu/RSX/RSXThread.h"
#include "Emu/system_config.h"

#include "context_accessors.define.h"

#ifdef RPCS3_UWP
#include "Emu/RSX/uwp_rsx_wake.h"
#include "uwp/app/uwp_diagnostics.h"
#include "uwp/app/uwp_rsx_progress.h"
#include "uwp/app/uwp_scanout.h"
namespace rsx
{
	extern u32 g_uwp_rsx_idle_sleep_us; // RSXFIFO.cpp
}
#endif

namespace rsx
{
	namespace nv406e
	{
		void set_reference(context* ctx, u32 /*reg*/, u32 arg)
		{
			RSX(ctx)->sync();

			// Write ref+get (get will be written again with the same value at command end)
			auto& dma = *vm::_ptr<RsxDmaControl>(RSX(ctx)->dma_address);
			//dma.get.store(RSX(ctx)->fifo_ctrl->get_pos() + 4);
			dma.ref.store(arg);
		}

		void semaphore_acquire(context* ctx, u32 /*reg*/, u32 arg)
		{
			RSX(ctx)->sync_point_request.release(true);
			const u32 addr = get_address(ctx, REGS(ctx)->semaphore_offset_406e(), REGS(ctx)->semaphore_context_dma_406e());

			// Syncronization point, may be associated with memory changes without actually changing addresses
			ctx->graphics_state |= rsx::pipeline_state::fragment_program_needs_rehash;

			// Ensure atomic seq-cst memory ordering for FIFO GET update
			atomic_fence_seq_cst();

			const auto& sema = vm::_ref<RsxSemaphore>(addr);
			const auto& atomic_sema = vm::_ref<atomic_t<RsxSemaphore>>(addr);

			RSX(ctx)->last_sema_cmd = RSX(ctx)->fifo_ctrl->get_pos() - 4;
			RSX(ctx)->last_sema_addr = addr;

			if (sema == arg)
			{
				// Flip semaphore doesnt need wake-up delay
				if (addr != ctx->fw.label_addr + 0x10)
				{
					//RSX(ctx)->flush_fifo();
					RSX(ctx)->fifo_wake_delay(2);
				}

				return;
			}
			else
			{
				//RSX(ctx)->flush_fifo();
			}

			// vsh's own FIFO (set up right after sys_rsx_device_map) waits on a semaphore in the
			// device area (0x60000030) that lv1 initializes on real hardware and nothing in RPCS3
			// ever writes. It always hit the 1 s driver timeout, stalling the XMB boot; don't wait.
			if (const u32 dev = RSX(ctx)->device_addr; dev && addr >= dev && addr < dev + 0x100000)
			{
				rsx_log.warning("nv406e::semaphore_acquire on device semaphore 0x%X skipped (value=0x%x, expected=0x%x)", addr, u32{sema}, arg);
				return;
			}

			u64 start = get_system_time();
			u64 last_check_val = start;
#ifdef RPCS3_UWP
			const bool paced = uwp_pacing::active.load(std::memory_order_relaxed);
			const bool flip = addr == ctx->fw.label_addr + 0x10;
			const bool hardware = utils::has_um_wait();
			uwp_rsx::label_drain drain;
			auto& trace = uwp_rsx::scanout.tiles;
			uwp_pacing::label_watch watch;
			auto& timer = uwp_pacing::clock;
			auto& stats = uwp_pacing::work;
			timer.enter(start, flip, hardware, paced ? addr : 0u);
			if (paced && !flip) watch.arm(addr, !timer.known && g_uwp_rsx_idle_sleep_us == 200);
#endif

			while (sema != arg)
			{
				if (RSX(ctx)->test_stopped())
				{
					RSX(ctx)->state += cpu_flag::again;
#ifdef RPCS3_UWP
					timer.leave(stats, get_system_time());
#endif
					return;
				}

				if (ctx->fw.free_requested)
				{
					// lv2 waits for the context to be freed, which only happens once this method returns
					break;
				}

				if (const auto tdr = static_cast<u64>(g_cfg.video.driver_recovery_timeout))
				{
					const u64 current = get_system_time();

					if (current - last_check_val > 20'000)
					{
						// Suspicious amnount of time has passed
						// External pause such as debuggers' pause or operating system sleep may have taken place
						// Ignore it
						start += current - last_check_val;
					}

					last_check_val = current;

					if ((current - start) > tdr)
					{
#ifdef RPCS3_UWP
						bool hold = false;
						if (!flip && trace.lbp3() && tdr == uwp_rsx::label_drain::normal)
						{
							// A full queue can leave both VBlank and a second
							// RSX send waiting for the guest to run. Breaking
							// the wait here can expose unfinished frame data.
							const auto stamp = uwp_diagnostics::millis();
							const auto events = uwp_rsx_progress::read(stamp);
							const bool busy = uwp_rsx_progress::paired(events.active, events.kinds, events.age_ms);
							const bool recent = uwp_rsx_progress::recently_paired(stamp);
							const bool first = !drain.checked;
							hold = drain.defer(current, current - start, tdr, busy, trace.eligible, recent);
							if (first)
							{
								trace.expired.fetch_add(1, std::memory_order_relaxed);
								if (busy || recent) trace.paired.fetch_add(1, std::memory_order_relaxed);
								if (hold) trace.extended.fetch_add(1, std::memory_order_relaxed);
							}
						}
						if (!hold)
#endif
						{
							rsx_log.error("nv406e::semaphore_acquire has timed out. semaphore_address=0x%X", addr);
							break;
						}
					}
				}

				if (RSX(ctx)->external_interrupt_lock ||
					(RSX(ctx)->state & (cpu_flag::dbg_global_pause + cpu_flag::exit)) == cpu_flag::dbg_global_pause)
				{
					RSX(ctx)->cpu_wait({});
					continue;
				}

#ifdef RPCS3_UWP
				const auto ticket = paced ? uwp_pacing::generation.load() : 0u;
				timer.service(get_system_time());
#endif
				RSX(ctx)->renderer()->on_semaphore_acquire_wait();

#ifdef RPCS3_UWP
				const auto now = get_system_time();
				timer.resumed(stats, now);
				if (paced)
				{
					// A flip performed by the callback may already have cleared
					// the label. Never arm a monitor on the requested value.
					const auto observed = atomic_sema.load();
					const auto action = uwp_pacing::policy.next(now, now - start,
						g_uwp_rsx_idle_sleep_us, hardware, flip, observed == arg,
						ticket != uwp_pacing::generation.load(), timer.known);
					if (action == uwp_pacing::step::complete)
					{
						++stats.waits.released;
						break;
					}
					if (action == uwp_pacing::step::retry) continue;
					if (action == uwp_pacing::step::monitor)
					{
						utils::spin_on_cacheline_once(atomic_sema, observed, 100);
						continue;
					}

					// Recheck after publishing the label and before parking.
					if (atomic_sema.load() == arg)
					{
						++stats.waits.released;
						break;
					}
					uwp_pacing::generation.wait(ticket, atomic_wait_timeout{u64{g_uwp_rsx_idle_sleep_us} * 1000});
					const auto wake = get_system_time();
					const bool signaled = ticket != uwp_pacing::generation.load();
					timer.woke(stats, wake - now, signaled);
					watch.after_park(wake, wake - start, wake - now, signaled);
					continue;
				}

				// Retain the normal Xbox sleep policy outside the trilogy and
				// in Standard mode. Zero selects the upstream monitor loop.
				if (g_uwp_rsx_idle_sleep_us && now - start >= 1000)
				{
					thread_ctrl::wait_for(g_uwp_rsx_idle_sleep_us, false);
					timer.woke(stats, get_system_time() - now, false);
					continue;
				}
#endif

				// Wait until the value changes or until 100us pass.
				utils::spin_on_cacheline_once(atomic_sema, sema, 100);
			}

			RSX(ctx)->fifo_wake_delay();
			const auto end = get_system_time();
			const auto elapsed = end - start;
			RSX(ctx)->performance_counters.idle_time += elapsed;
#ifdef RPCS3_UWP
			if (drain.extended)
			{
				trace.extra_time(elapsed);
				if (!ctx->fw.free_requested && atomic_sema.load() == arg)
					trace.released.fetch_add(1, std::memory_order_relaxed);
			}
			timer.leave(stats, end);
#endif
		}

		void semaphore_release(context* ctx, u32 reg, u32 arg)
		{
			const u32 offset = REGS(ctx)->semaphore_offset_406e();

			if (offset % 4)
			{
				rsx_log.warning("NV406E semaphore release is using unaligned semaphore, ignoring. (offset=0x%x)", offset);
				return;
			}

			const u32 ctxt = REGS(ctx)->semaphore_context_dma_406e();

			// By avoiding doing this on flip's semaphore release
			// We allow last gcm's registers reset to occur in case of a crash
			if (const bool is_flip_sema = (offset == 0x10 && ctxt == CELL_GCM_CONTEXT_DMA_SEMAPHORE_R);
				!is_flip_sema)
			{
				RSX(ctx)->sync_point_request.release(true);
			}

			const u32 addr = get_address(ctx, offset, ctxt);

			// TODO: Check if possible to write on reservations
			if (ctx->fw.label_addr >> 28 != addr >> 28)
			{
				rsx_log.error("NV406E semaphore unexpected address. Please report to the developers. (offset=0x%x, addr=0x%x)", offset, addr);
				RSX(ctx)->recover_fifo();
				return;
			}

			if (addr == RSX(ctx)->device_addr + 0x30 && !arg)
			{
				// HW flip synchronization related, 1 is not written without display queue command (TODO: make it behave as real hw)
				arg = 1;
			}

			util::write_gcm_label<false, true>(ctx, reg, addr, arg);
		}
	}
}
