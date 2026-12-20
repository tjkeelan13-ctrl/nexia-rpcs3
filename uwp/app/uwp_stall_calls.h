#pragma once

#include <algorithm>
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
		if (f.starts_with("sys_net_") || f.starts_with("cellNet") || f.starts_with("cellHttp") || f.starts_with("cellSsl")) return 1u << 13;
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

	struct sample
	{
		word seen{}, common{}, age_ms{};
	};

	// One shell writer. Only a strictly longer sampled gap displaces the
	// earlier one. A class in every sample need not refer to one thread.
	struct observer
	{
		word seen{}, common{};
		std::mutex gate;
		sample longest{};

		void observe(word mask, bool first, wide ms)
		{
			seen = first ? mask : seen | mask;
			common = first ? mask : common & mask;
			const auto age = static_cast<word>((std::min)(ms, wide{UINT32_MAX}));
			std::lock_guard lock(gate);
			if (age > longest.age_ms) longest = {seen, common, age};
		}

		sample read(bool consume)
		{
			std::lock_guard lock(gate);
			const auto result = longest;
			if (consume) longest = {};
			return result;
		}
	};

	inline observer gaps;
}
