#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>

namespace uwp_error_classes
{
	using word = std::uint32_t;

	// Fixed categories only. Do not retain formatted text, names, paths,
	// codes supplied by the guest or hashes derived from any of them.
	enum family : word
	{
		other, graphics, audio, movie, storage, save, game, trophy,
		network, online, event, synchronization, ppu, spu, system, patch, size
	};

	constexpr family category(std::string_view name)
	{
		if (name == "RSX" || name == "VK" || name == "sys_rsx" || name.starts_with("cellGcm")) return graphics;
		if (name.starts_with("cellAudio") || name.starts_with("cellAdec") || name == "XAudio2") return audio;
		if (name.starts_with("cellVdec") || name.starts_with("cellDmux") || name.starts_with("cellSail")) return movie;
		if (name == "cellFs" || name == "sys_fs" || name == "VFS") return storage;
		if (name.starts_with("cellSaveData")) return save;
		if (name.starts_with("cellGame") || name.starts_with("cellHddGame")) return game;
		if (name.starts_with("sceNpTrophy")) return trophy;
		if (name.starts_with("sys_net") || name.starts_with("cellNet") || name.starts_with("cellHttp") || name.starts_with("cellSsl")) return network;
		if (name.starts_with("sceNp") || name == "RPCN") return online;
		if (name.starts_with("sys_event")) return event;
		if (name.starts_with("sys_mutex") || name.starts_with("sys_lw") || name.starts_with("sys_cond") || name.starts_with("sys_semaphore")) return synchronization;
		if (name.starts_with("PPU") || name.starts_with("sys_ppu")) return ppu;
		if (name.starts_with("SPU") || name.starts_with("sys_spu") || name.starts_with("cellSpurs")) return spu;
		if (name == "SYS" || name == "cellSysutil") return system;
		if (name == "PAT") return patch;
		return other;
	}

	struct counts
	{
		std::array<std::atomic<word>, size> bins{};

		void record(std::string_view name)
		{
			bins[category(name)].fetch_add(1, std::memory_order_relaxed);
		}

		std::array<word, 2> read(bool consume)
		{
			word mask = 0, top = 0, highest = 0;
			for (word i = 0; i < bins.size(); ++i)
			{
				const auto n = consume ? bins[i].exchange(0, std::memory_order_relaxed) : bins[i].load(std::memory_order_relaxed);
				if (n) mask |= 1u << i;
				if (n > highest) { highest = n; top = i; }
				if (i == graphics) mask |= (std::min)(n, 65535u) << 16;
			}
			return {mask, ((std::min)(highest, 0xffffffu) << 8) | top};
		}
	};
	inline counts errors;
}
