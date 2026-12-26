#pragma once

#include "uwp_scene_prediction.h"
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

		// Recognize only fixed network error classes in emulator error
		// channels. Dialogs rendered by a game can be invisible here.
		enum : word { transport = 1u << 28, http_ssl = 1u << 29, handshake = 1u << 30 };
		std::atomic<word> network_kind{};

		static constexpr word classify_network(std::string_view name, std::string_view text)
		{
			if (name.starts_with("sys_net") || name.starts_with("cellNet")) return transport;
			if (!name.starts_with("cellHttp") && !name.starts_with("cellSsl")) return 0;
			const auto token = [text](std::string_view key)
			{
				const auto part = [](char c)
				{
					return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
				};
				const auto i = text.find(key);
				if (i == std::string_view::npos || (i && part(text[i - 1]))) return false;
				return i + key.size() == text.size() || !part(text[i + key.size()]);
			};
			return token("CELL_HTTPS_ERROR_HANDSHAKE") || token("0x80710a06") || token("0x80710A06")
				? http_ssl | handshake : http_ssl;
		}

		// A dominant "other" or an expected missing file can obscure
		// rarer problems. Keep numeric buckets only, without paths, file
		// names, message fingerprints or guest-generated identifiers.
		enum cause : word
		{
			missing_file, already_exists, failed_io, other_fs,
			program, image, memory, other_graphics,
			no_channel, loader, virtual_memory, threading,
			file_operation, unsupported, gpu_message, unknown, causes
		};
		std::array<std::atomic<word>, causes> reasons{};

		static constexpr cause reason(family group, std::string_view name, std::string_view message)
		{
			const auto text = message.substr(0, 384);
			const auto has = [text](std::string_view token) { return text.find(token) != std::string_view::npos; };
			if (group == storage)
			{
				if (has("CELL_ENOENT")) return missing_file;
				if (has("CELL_EEXIST")) return already_exists;
				if (has("CELL_EIO") || has("CELL_EACCES") || has("CELL_EPERM") || has("CELL_ENOSPC")) return failed_io;
				return other_fs;
			}
			if (group == graphics)
			{
				if (has("OUT_OF") || has("memory") || has("allocat")) return memory;
				if (has("ipeline") || has("hader") || has("rogram") || has("SPIR-V")) return program;
				if (has("exture") || has("mage") || has("urface") || has("ramebuffer") || has("format")) return image;
				return other_graphics;
			}
			if (group != other) return causes;
			if (name == "LDR" || name.starts_with("loader") || name == "SELF") return loader;
			if (name == "VM" || name.starts_with("sys_memory") || name.starts_with("sys_vm")) return virtual_memory;
			if (name.starts_with("sys_") || name == "Thread" || name == "HLE") return threading;
			if (name == "FS" || has("CELL_ENOENT") || has("CELL_EEXIST") || has("sys_fs_")) return file_operation;
			if (name.starts_with("RSX") || name.starts_with("VK") || has("VK_") || has("pipeline") || has("shader")) return gpu_message;
			if (has("TODO") || has("nimplemented") || has("nsupported")) return unsupported;
			return name.empty() ? no_channel : unknown;
		}

		// Five bits in the MK9 incident word. Keep the existing window
		// histograms stable while making a final "other" error actionable.
		static constexpr word impact_family(std::string_view name, std::string_view text)
		{
			const auto group = category(name);
			if (group != other) return group;
			if (name.starts_with("cellPad") || name == "sys_io" || name == "XInput" || name == "UWPInput") return 24;
			if (name.starts_with("LLVM") || name == "JIT") return 25;
			if (name.starts_with("D3D") || name == "Vulkan") return 26;
			if (name.starts_with("cellSnd") || name.starts_with("cellSurMixer") || name == "sys_audio") return 27;
			const auto label = reason(other, name, text);
			if (label == unsupported)
			{
				if (name.starts_with("cell")) return 28;
				if (name.starts_with("sce")) return 29;
				if (text.substr(0, 384).find("TODO") != text.npos) return 30;
			}
			return 16u + (label - no_channel);
		}

		std::array<word, 5> detail18(bool consume)
		{
			std::array<word, 5> data{};
			word highest = 0;
			for (word i = 0; i < causes; ++i)
			{
				const auto n = consume ? reasons[i].exchange(0, std::memory_order_relaxed) :
					reasons[i].load(std::memory_order_relaxed);
				if (n > highest)
				{
					highest = n;
					data[0] = ((std::min)(n, 0xffffffu) << 8) | i;
				}
				data[1 + i / 4] |= (std::min)(n, 255u) << (8 * (i % 4));
			}
			return data;
		}

		void record(std::string_view name, std::string_view text = {})
		{
			const auto group = category(name);
			bins[group].fetch_add(1, std::memory_order_relaxed);
			const auto label = reason(group, name, text);
			if (label == unsupported && uwp_shader::in_disk_link)
				uwp_shader::launch19.unsupported.fetch_add(1, std::memory_order_relaxed);
			if (label != causes) reasons[label].fetch_add(1, std::memory_order_relaxed);
			if (group == network) network_kind.fetch_or(classify_network(name, text), std::memory_order_relaxed);
		}

		word evidence(bool consume)
		{
			return consume ? network_kind.exchange(0, std::memory_order_relaxed) : network_kind.load(std::memory_order_relaxed);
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
