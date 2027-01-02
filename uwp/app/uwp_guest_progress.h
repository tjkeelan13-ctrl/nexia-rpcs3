#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string_view>

namespace uwp_guest_progress
{
	using word = std::uint32_t;

	// Only this summary crosses from the regular stall logger to the monitor.
	// Zero samples means unknown. RSX is 0 unknown, 1 drained, 2 pending.
	struct sample
	{
		word samples{}, ppu_ready{}, ppu_wait{};
		word ppu_sync{}, ppu_event{}, ppu_net{}, ppu_timer{}, ppu_file{}, ppu_media{}, ppu_gpu{}, ppu_other{};
		word spu_ready{}, spu_wait{}, rsx{}, motion{};
	};

	enum movement : word { ppu_changed = 1, spu_changed = 2, get_changed = 4, put_changed = 8, compared = 16 };

	// Classify only a waiting thread's current HLE call. The sticky last
	// function may have returned long before the stall. These categories
	// describe where a thread was observed, not the cause of its wait.
	constexpr word& group(sample& s, std::string_view f)
	{
		if (f.starts_with('_')) f.remove_prefix(1);
		if (f.starts_with("sys_event_") || f.starts_with("cellSpursEventFlag")) return s.ppu_event;
		if (f.starts_with("sys_mutex_") || f.starts_with("sys_lwmutex_") || f.starts_with("sys_cond_") ||
			f.starts_with("sys_lwcond_") || f.starts_with("sys_rwlock_") || f.starts_with("sys_semaphore_") ||
			f == "sys_ppu_thread_join" || f == "sys_spu_thread_group_join" || f.starts_with("cellSync") ||
			f.starts_with("cellSpurs")) return s.ppu_sync;
		if (f.starts_with("sys_net_") || f.starts_with("cellNet") || f.starts_with("cellHttp") ||
			f.starts_with("cellSsl") || f.starts_with("sceNp")) return s.ppu_net;
		if (f.starts_with("sys_timer_")) return s.ppu_timer;
		if (f.starts_with("sys_fs_") || f.starts_with("cellFs") || f.starts_with("cellSaveData")) return s.ppu_file;
		if (f.starts_with("cellVdec") || f.starts_with("cellAdec") || f.starts_with("cellDmux") ||
			f.starts_with("cellSail") || f.starts_with("cellAudio") || f.starts_with("cellPamf") ||
			f == "vdecEntry" || f == "adecEntry" || f == "dmuxEntry") return s.ppu_media;
		if (f.starts_with("sys_rsx_") || f.starts_with("cellGcm") || f.starts_with("cellResc")) return s.ppu_gpu;
		return s.ppu_other;
	}

	// Main thread only. Low ID bits select a slot. Compare full IDs across
	// adjacent observations so a recycled slot or a missing thread does not
	// register movement. Saved PCs can lag the JIT or revisit the same site.
	class observer
	{
		struct position
		{
			word id{}, pc{}, seen{};

			bool moved(word key, word value, word now)
			{
				const bool changed = seen && seen + 1 == now && id == key && pc != value;
				*this = {key, value, now};
				return changed;
			}
		};
		std::array<position, 128> ppus{};
		std::array<position, 2048> spus{};
		word get{}, put{};
		bool had_rsx{};
		sample current{};

	public:
		// Start at one for every new gap, even if the game never stopped.
		void begin(word index)
		{
			had_rsx = index > 1 && current.rsx;
			current = {};
			current.samples = index;
			if (index > 1) current.motion = compared;
			else
			{
				ppus.fill({});
				spus.fill({});
			}
		}

		void ppu(word id, word pc, bool waiting, const char* function)
		{
			if (ppus[id % ppus.size()].moved(id, pc, current.samples)) current.motion |= ppu_changed;
			if (waiting)
			{
				++current.ppu_wait;
				++group(current, function ? function : "");
			}
			else ++current.ppu_ready;
		}

		void spu(word id, word pc, bool waiting)
		{
			if (spus[id % spus.size()].moved(id, pc, current.samples)) current.motion |= spu_changed;
			++(waiting ? current.spu_wait : current.spu_ready);
		}

		void fifo(word read, word write)
		{
			current.rsx = read == write ? 1 : 2;
			if (had_rsx && get != read) current.motion |= get_changed;
			if (had_rsx && put != write) current.motion |= put_changed;
			get = read;
			put = write;
		}

		sample result() const { return current; }
	};

	// Never wait on the game from the watchdog. The writer holds this lock
	// only to copy counters, after all guest and renderer inspection. Reject
	// an in-flight observation that crossed a pause, suspend or new boot.
	inline std::mutex summary_mutex;
	inline std::atomic<word> generation{};
	inline sample latest{};

	inline void reset()
	{
		std::lock_guard lock(summary_mutex);
		latest = {};
		++generation;
	}

	inline void publish(word epoch, sample value)
	{
		std::lock_guard lock(summary_mutex);
		if (epoch == generation.load()) latest = value;
	}

	inline sample read()
	{
		std::unique_lock lock(summary_mutex, std::try_to_lock);
		return lock ? latest : sample{};
	}
}
