#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace uwp_pacing
{
	// A guest PPU polling a job with usleep(0) can still run when every
	// worker is parked. Only touch VM reservation metadata. This avoids
	// dereferencing guest pointers or keeping a sleeping thread alive.
	struct yield_observer
	{
		using tick = std::uint64_t;
		using value = std::uint32_t;
		struct alignas(64) slot { std::atomic<tick> key{}; };
		std::array<slot, 16> slots{};
		std::atomic<tick> next{};
		std::atomic<value> scans{}, advanced{}, wakes{};
		alignas(64) std::atomic<value> timed_scans{}, timed_advanced{}, timed_wakes{};
		alignas(64) std::atomic<value> timed{}, timed_30{}, timed_pending{}, timed_repeat{}, timed_late{}, timed_monitor{};
		std::atomic<value> handoff_us{}, handoff_due{};
		alignas(64) std::atomic<value> zero_samples{}, zero_pending{};
		std::atomic<value> deferred_checks{}, deferred_wakes{};

		// A collision just leaves the normal wait path in charge. The low
		// 32 stamp bits include both notifier generations. A wrap can at
		// most miss a hint. The SPU still checks the full stamp and bytes.
		struct parked
		{
			slot* entry{};
			parked(yield_observer& owner, value index, value line, tick stamp, bool eligible)
			{
				if (!eligible || !line || (line & 127)) return;
				auto& s = owner.slots[index % owner.slots.size()];
				tick empty = 0;
				if (s.key.compare_exchange_strong(empty, (stamp << 32) | line, std::memory_order_release,
					std::memory_order_relaxed)) entry = &s;
			}
			parked(const parked&) = delete;
			parked& operator=(const parked&) = delete;
			~parked() { if (entry) entry->key.store(0, std::memory_order_release); }
		};

		// Repeated short sleeps and every 16th zero-duration yield share
		// one scan per 50 us across PPUs. Stop at the first actual wake.
		template<typename Load, typename Notify>
		bool poll(tick now, Load load, Notify notify, bool positive = false)
		{
			tick due = next.load(std::memory_order_relaxed);
			if (now < due || !next.compare_exchange_strong(due, now + 50, std::memory_order_relaxed)) return false;
			const auto first = (positive ? timed_scans : scans).fetch_add(1, std::memory_order_relaxed);
			for (value i = 0; i < slots.size(); ++i)
			{
				auto& s = slots[(i + first) % slots.size()];
				const tick key = s.key.load(std::memory_order_acquire);
				if (!key) continue;
				const value line = static_cast<value>(key);
				const value stamp = static_cast<value>(key >> 32);
				const auto current = static_cast<value>(load(line));
				if ((current & 127) || !((current ^ stamp) & ~127u) ||
					s.key.load(std::memory_order_acquire) != key) continue;
				(positive ? timed_advanced : advanced).fetch_add(1, std::memory_order_relaxed);
				if (notify(line, stamp))
				{
					(positive ? timed_wakes : wakes).fetch_add(1, std::memory_order_relaxed);
					break;
				}
			}
			return true;
		}

		template<typename Acquire, typename Notify>
		bool poll_guest(tick now, bool positive, Acquire acquire, Notify notify)
		{
			return poll(now, [&](value line) { return acquire(line).load(); },
				[&](value line, value stamp)
				{
					if (auto* flag = notify(line, stamp, true))
					{
						flag->notify_all();
						return true;
					}
					return false;
				}, positive);
		}

		// PPU conditional stores can defer an SPU notification until LV2 sleep.
		// A zero sleep only yields, so let the owner deliver a matching deferred
		// notification while polling. Leave unrelated or stale requests to LV2.
		template<typename Ppu, typename Acquire, typename Notify>
		bool handoff_deferred(Ppu& ppu, Acquire acquire, Notify notify, bool measure)
		{
			const value address = ppu.res_notify;
			const value line = address & ~value{127};
			const tick stamp = ppu.res_notify_time;
			if (!line || line >= 0xc000'0000u || (stamp & 127)) return false;
			if (measure) deferred_checks.fetch_add(1, std::memory_order_relaxed);

			const tick key = (stamp << 32) | line;
			for (const auto& s : slots)
			{
				if (s.key.load(std::memory_order_acquire) != key) continue;
				// Only the immediately following, fully committed generation.
				if (acquire(line).load() != stamp + 128 || s.key.load(std::memory_order_acquire) != key)
					return false;
				// VM atomically claims the wake. A competing notifier can win.
				if (auto* flag = notify(address, stamp, true))
				{
					if (ppu.res_notify == address && ppu.res_notify_time == stamp)
					{
						ppu.res_notify = 0;
						ppu.res_notify_postpone_streak = 0;
					}
					flag->notify_all();
					if (measure) deferred_wakes.fetch_add(1, std::memory_order_relaxed);
					return true;
				}
				return false;
			}
			return false;
		}

		void sample_zero(bool pending)
		{
			zero_samples.fetch_add(1, std::memory_order_relaxed);
			if (pending) zero_pending.fetch_add(1, std::memory_order_relaxed);
		}
		void record_timer(tick request, tick elapsed, bool pending, bool repeated, bool monitored, tick handoff = 0)
		{
			timed.fetch_add(1, std::memory_order_relaxed);
			if (request == 30) timed_30.fetch_add(1, std::memory_order_relaxed);
			if (pending) timed_pending.fetch_add(1, std::memory_order_relaxed);
			if (repeated)
			{
				timed_repeat.fetch_add(1, std::memory_order_relaxed);
				if (elapsed >= request + 32) timed_late.fetch_add(1, std::memory_order_relaxed);
				if (monitored) timed_monitor.fetch_add(1, std::memory_order_relaxed);
				if (handoff)
				{
					handoff_us.fetch_add(static_cast<value>(handoff < request ? handoff : request), std::memory_order_relaxed);
					if (handoff >= request) handoff_due.fetch_add(1, std::memory_order_relaxed);
				}
			}
		}
	};

	inline yield_observer yielded;

	inline std::array<std::uint32_t, 18> yield_snapshot()
	{
		return { yielded.scans.load(), yielded.advanced.load(), yielded.wakes.load(),
			yielded.timed.load(), yielded.timed_30.load(), yielded.timed_pending.load(), yielded.timed_repeat.load(),
			yielded.timed_late.load(), yielded.timed_monitor.load(),
			yielded.timed_scans.load(), yielded.timed_advanced.load(), yielded.timed_wakes.load(),
			yielded.handoff_us.load(), yielded.handoff_due.load(), yielded.zero_samples.load(), yielded.zero_pending.load(),
			yielded.deferred_checks.load(), yielded.deferred_wakes.load() };
	}
}
