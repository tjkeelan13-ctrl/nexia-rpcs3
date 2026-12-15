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

		// The caller samples every 16th zero-duration yield. Share one scan
		// per 50 us across PPUs and stop after the first actual wake.
		template<typename Load, typename Notify>
		void poll(tick now, Load load, Notify notify)
		{
			tick due = next.load(std::memory_order_relaxed);
			if (now < due || !next.compare_exchange_strong(due, now + 50, std::memory_order_relaxed)) return;
			const auto first = scans.fetch_add(1, std::memory_order_relaxed);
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
				advanced.fetch_add(1, std::memory_order_relaxed);
				if (notify(line, stamp))
				{
					wakes.fetch_add(1, std::memory_order_relaxed);
					break;
				}
			}
		}
	};

	inline yield_observer yielded;

	inline std::array<std::uint32_t, 3> yield_snapshot()
	{
		return { yielded.scans.load(), yielded.advanced.load(), yielded.wakes.load() };
	}
}
