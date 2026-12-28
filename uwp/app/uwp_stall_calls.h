#pragma once

#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <mutex>
#include <cstdint>
#include <string_view>

namespace uwp_stall_calls
{
	using word = std::uint32_t;
	using wide = std::uint64_t;

	// Classify only current calls of blocked threads during a gap. Ignore
	// arguments, identifiers, last functions and all game-supplied text.
	constexpr word classify(std::string_view f)
	{
		if (f.starts_with('_')) f.remove_prefix(1);
		if (f == "sys_fs_disk_free" || f == "cellFsGetFreeSize") return 1u;
		if (f == "sys_fs_open" || f == "cellFsOpen") return 1u << 1;
		if (f == "sys_fs_read" || f == "cellFsRead" || f == "cellFsReadWithOffset") return 1u << 2;
		if (f == "sys_fs_fcntl" || f == "cellFsFcntl") return 1u << 3;
		if (f == "sys_fs_readdir" || f == "sys_fs_opendir" || f == "cellFsReaddir" || f == "cellFsOpendir") return 1u << 4;
		if (f == "sys_fs_stat" || f == "sys_fs_fstat" || f == "cellFsStat" || f == "cellFsFstat") return 1u << 5;
		if (f == "sys_fs_write" || f == "cellFsWrite" || f == "sys_fs_fsync" || f == "sys_fs_fdatasync") return 1u << 6;
		if (f.starts_with("sys_fs_") || f.starts_with("cellFs")) return 1u << 7;
		if (f.starts_with("cellSaveData")) return 1u << 8;
		if (f == "cellGameDataGetSizeKB" || f == "cellGameGetSizeKB" || f == "cellHddGameGetSizeKB") return 1u << 9;
		if (f.starts_with("cellGame") || f.starts_with("cellHddGame")) return 1u << 10;
		if (f.starts_with("sceNpTrophy")) return 1u << 11;
		if (f.starts_with("sceNp")) return 1u << 12;
		if (f.starts_with("sys_net_") || f.starts_with("cellNet") || f.starts_with("cellHttp") || f.starts_with("cellSsl"))
		{
			constexpr word net = 1u << 13;
			if (f.ends_with("_connect") || f.ends_with("_accept")) return net | (1u << 28);
			if (f.ends_with("_poll") || f.ends_with("_select")) return net | (1u << 29);
			if (f.ends_with("_recvfrom") || f.ends_with("_recvmsg") || f.ends_with("_recv")) return net | (1u << 30);
			if (f.ends_with("_sendto") || f.ends_with("_sendmsg") || f.ends_with("_send")) return net | (1u << 31);
			return net;
		}
		if (f.starts_with("sys_event_queue_")) return 1u << 14;
		if (f.starts_with("sys_event_") || f.starts_with("cellSpursEventFlag")) return 1u << 15;
		if (f.starts_with("sys_lwmutex_") || f.starts_with("sys_mutex_")) return 1u << 16;
		if (f.starts_with("sys_lwcond_") || f.starts_with("sys_cond_")) return 1u << 17;
		if (f.starts_with("sys_semaphore_")) return 1u << 18;
		if (f.starts_with("sys_spu_") || f.starts_with("cellSpurs")) return 1u << 19;
		if (f.starts_with("sys_ppu_thread_")) return 1u << 20;
		if (f.starts_with("sys_timer_")) return 1u << 21;
		if (f.starts_with("sys_rsx_") || f.starts_with("cellGcm") || f.starts_with("cellResc")) return 1u << 22;
		if (f.starts_with("cellAudio") || f.starts_with("cellAdec")) return 1u << 23;
		if (f.starts_with("cellVdec") || f.starts_with("cellDmux") || f.starts_with("cellSail")) return 1u << 24;
		if (f.starts_with("cellSysutil")) return 1u << 25;
		return f.empty() ? 1u << 26 : 1u << 27;
	}

	// Only the shell visits this table. Match the full ID every time.
	// Equal PCs alone cannot distinguish an unchanged sleep from a
	// fast loop re-entering the same syscall between observations.
	struct wait_detail
	{
		word recent_calls{}, counts{};
	};

	class sleep_observer
	{
		struct entry
		{
			wide stamp{};
			word id{}, scan{}, call{}, repeats{};
			bool changed{};
		};
		std::array<entry, 128> slots{};
		word epoch{}, scan{};
		wide baseline_ms{};
		word stable{}, recent{}, timed{}, restarted{}, first_call{}, calls{};

	public:
		void baseline(word generation, wide now)
		{
			epoch = generation;
			baseline_ms = now;
			slots.fill({});
		}

		void running(word id, wide stamp)
		{
			slots[id % slots.size()] = {stamp, id};
		}

		void begin(word generation, wide now, word index)
		{
			if (index == 1)
			{
				if (epoch != generation || !baseline_ms || now - baseline_ms > 4000) slots.fill({});
				baseline_ms = 0;
			}
			scan = index;
			stable = recent = timed = restarted = first_call = calls = 0;
		}

		bool observe(word id, wide stamp, word call, bool sleeping, bool first_slot)
		{
			auto& prev = slots[id % slots.size()];
			const bool adjacent = id && prev.id == id && prev.scan + 1 == scan;
			const bool entered = adjacent && prev.stamp != stamp && stamp;
			const bool parked = stamp && call && sleeping;
			const bool same = parked && adjacent && !entered && prev.call == call;
			const word repeats = same ? (std::min)(prev.repeats + 1, 3u) : word{parked};
			const bool changed = entered || (adjacent && prev.changed);
			prev = {stamp, id, scan, parked ? call : 0u, repeats, changed};
			if (entered && scan > 1) ++restarted;
			if (repeats < 3) return false;
			++stable;
			if (stamp & 1) ++timed;
			if (first_slot) first_call = static_cast<word>(std::bit_width(call));
			if (changed)
			{
				++recent;
				calls |= call;
			}
			return changed;
		}

		wait_detail read() const
		{
			if (scan < 3) return {};
			const auto six = [](word n){ return (std::min)(63u, n); };
			return {calls, (1u << 31) | six(stable) | (six(recent) << 6) | (six(timed) << 12) |
				(six(restarted) << 18) | (first_call << 24)};
		}
	};

	// New, persistent sleeps while frames still arrive. A stamp has
	// to change from a preceding scan and then survive three scans.
	// Publish only categories, never stamps, IDs or function names.
	struct transition_sleeps
	{
		std::atomic<word> mask{}, samples{};

		void record(wait_detail d)
		{
			if (!(d.counts >> 31)) return;
			const word c = d.recent_calls;
			const word bits = word{(c & 0x7ffu) != 0} | (word{(c & 0x3800u) != 0} << 1) |
				(((c >> 14) & 0x7fu) << 2) | (word{(c & (1u << 22)) != 0} << 9) |
				(word{(c & (3u << 23)) != 0} << 10) | (word{(c & 0x0e200000u) != 0} << 11);
			mask.fetch_or(bits, std::memory_order_relaxed);
			samples.fetch_add(1, std::memory_order_relaxed);
		}

		word snapshot(bool consume, std::atomic<word>& workers, std::atomic<word>& transfers)
		{
			const auto read = [consume](auto& n)
			{
				return consume ? n.exchange(0, std::memory_order_relaxed) : n.load(std::memory_order_relaxed);
			};
			return read(mask) | ((std::min)(15u, read(samples)) << 12) |
				((std::min)(255u, read(workers)) << 16) | ((std::min)(255u, read(transfers)) << 24);
		}
	};
	inline transition_sleeps quiet35;

	struct sample
	{
		word seen{}, common{}, age_ms{};
		wait_detail waits{};
	};

	// One shell writer. Only a strictly longer sampled gap displaces the
	// earlier one. A class in every sample need not refer to one thread.
	struct observer
	{
		word seen{}, common{};
		std::mutex gate;
		sample longest{}, worst{};
		word windows{};

		void reset()
		{
			std::lock_guard lock(gate);
			worst = longest = {};
			windows = 0;
		}

		void observe(word mask, bool first, wide ms, wait_detail waits = {})
		{
			seen = first ? mask : seen | mask;
			common = first ? mask : common & mask;
			const auto age = static_cast<word>((std::min)(ms, wide{UINT32_MAX}));
			std::lock_guard lock(gate);
			if (age > longest.age_ms) longest = {seen, common, age, waits};
		}

		// A long session can outlive the rolling gameplay inbox. Carry
		// its worst gap into every eighth quiet window with a separate
		// marker. Never count it as another incident or replace a new gap.
		sample read(bool consume, bool* repeated = nullptr)
		{
			std::lock_guard lock(gate);
			const bool replay = repeated && !longest.age_ms && worst.age_ms >= 3000 && (windows & 7u) == 7u;
			if (repeated) *repeated = replay;
			const auto result = replay ? worst : longest;
			if (consume)
			{
				if (longest.age_ms > worst.age_ms && repeated) worst = longest;
				longest = {};
				if (repeated) ++windows;
			}
			return result;
		}
	};

	inline observer gaps;
}
