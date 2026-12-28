#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

// LBP3 may keep rendering while a new PPU semaphore wait persists.
// Observe real queue operations. No guest values, pointers or IDs are
// published. Guest code never takes a diagnostic lock or waits here.
namespace uwp_transition_semaphore
{
	using word = std::uint32_t;
	using wide = std::uint64_t;
	using report = std::array<word, 2>;

	struct observer
	{
		// A PPU can only block on one semaphore at a time. Keep its exact
		// sleep stamp in the same atomic word as the observed queue state.
		static constexpr word capacity = 128;
		enum event : word
		{
			queued = 1, priority = 2, other = 4, selected = 8, expired = 16, returned = 32, watched = 64, primary = 128
		};
		static_assert(std::atomic<wide>::is_always_lock_free);
		std::atomic<bool> enabled{};
		std::array<std::atomic<wide>, capacity> slots{};
		std::atomic<word> armed{}, picks{}, timeouts{}, completions{}, flags{}, observations{}, competing{}, pending{};

		void begin(bool paired_lbp3)
		{
			enabled = false;
			for (auto& slot : slots) slot.store(0, std::memory_order_relaxed);
			snapshot(true);
			enabled.store(paired_lbp3, std::memory_order_release);
		}

		void enter(word id, wide stamp, bool by_priority)
		{
			// Never truncate the token. A zero or unavailable stamp is unknown.
			slots[id % capacity].store(stamp && stamp <= (UINT64_MAX >> 8) ?
				(stamp << 8) | queued | (by_priority ? word{priority} : 0u) : 0, std::memory_order_release);
		}

		// Called by the guest only inside the existing queue operations,
		// or on the blocked PPU itself just before a successful return.
		void note(word id, event action)
		{
			constexpr auto order = std::memory_order_relaxed;
			const auto prev = slots[id % capacity].fetch_or(action, order);
			if (!(prev & watched) || (prev & action)) return;
			if (action == selected) picks.fetch_add(1, order);
			if (action == expired) timeouts.fetch_add(1, order);
			if (action == returned) completions.fetch_add(1, order);
			if (action == other) flags.fetch_or(32u, order);
		}

		// Arm only once for a newly parked, persistent semaphore wait.
		// Keep sampling that same wait even if the loading animation stops
		// meeting the silent-loop test. Retire it at return or timeout.
		void sample(word id, wide stamp, bool recent, bool first)
		{
			constexpr auto order = std::memory_order_relaxed;
			auto& slot = slots[id % capacity];
			auto state = slot.load(std::memory_order_acquire);
			if (!stamp || (state >> 8) != stamp || !(state & queued) || (state & (expired | returned)))
			{
				if (recent) flags.fetch_or(128u, order);
				return;
			}
			if (!(state & watched))
			{
				if (!recent) return;
				const wide value = state | watched | (first ? word{primary} : 0u);
				if (!slot.compare_exchange_strong(state, value, order))
				{
					flags.fetch_or(128u, order);
					return;
				}
				state = value;
				armed.fetch_add(1, order);
				if (state & selected) picks.fetch_add(1, order);
			}
			observations.fetch_add(1, order);
			if (state & other) competing.fetch_add(1, order);
			if (state & selected) pending.fetch_add(1, order);
			flags.fetch_or(((stamp & 1) ? 2u : 1u) | ((state & priority) ? 8u : 4u) |
				((state & primary) ? 16u : 0u) | ((state & other) ? 32u : 0u) |
				((state & selected) ? 64u : 0u), order);
		}

		report snapshot(bool consume)
		{
			const auto read = [consume](auto& value)
			{
				constexpr auto order = std::memory_order_relaxed;
				return (std::min)(255u, consume ? value.exchange(0, order) : value.load(order));
			};
			return {read(armed) | (read(picks) << 8) | (read(timeouts) << 16) | (read(completions) << 24),
				read(flags) | (read(observations) << 8) | (read(competing) << 16) | (read(pending) << 24)};
		}
	};
	inline observer trace;

	// Only use empty gap counters on a tagged LBP3 automatic row.
	// Preserve the .37 fields and leave room for the report envelope.
	template<class Row>
	bool pack(Row& row, report values)
	{
		if (!(values[0] | values[1]) || row[523] != 3 || (row[351] & ~0xb00u) != 0x4e320003u ||
			row[387] || row[390] || row[391]) return false;
		unsigned bytes = 80 + 18;
		for (word n : row)
		{
			bytes += 2;
			while (n >= 10) { n /= 10; ++bytes; }
		}
		if (bytes > 4096) return false;
		row[351] |= 0x1000u;
		row[390] = values[0];
		row[391] = values[1];
		return true;
	}
}
