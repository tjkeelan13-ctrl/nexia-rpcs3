#pragma once

#include "uwp_diagnostics.h"
#include "uwp_gameplay.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <deque>
#include <cstring>
#include <optional>

namespace uwp_diagnostics
{
	using number = std::uint32_t;
	enum class event : number { none, stall, recovery, failure, interrupted, previous, test, gameplay };
	// An interrupted run can have no live draw at all. Sample independent
	// compiler and display activity on the monitor, including while frames
	// stop arriving. Preserve the normal draw, previous sequence and quit
	// extensions. The tag occupies the otherwise idle vertex count.
	struct work_sample
	{
		static constexpr number tag = 0x574b2300;
		// The error overlay can mark a game paused before the monitor
		// processes its fatal wake. Collect that final GPU sample anyway.
		static bool needed(const site_sample& sites, bool quitting, bool hold, bool crash)
		{
			const bool fight = uwp_impact::tagged(sites[17]);
			return !quitting && ((!hold && (sites[32] == 2 || sites[32] == 3 || fight)) || (crash && fight));
		}
		static constexpr number driver_site(number result)
		{
			constexpr number tag_site = (7u << 24) | (222u << 16);
			switch (result)
			{
			case 0x80070057u: return tag_site | 1;
			case 0x8007000eu: return tag_site | 2;
			case 0x887a0005u: return tag_site | 3;
			case 0x887a0006u: return tag_site | 4;
			case 0x887a0007u: return tag_site | 5;
			case 0x887a0001u: return tag_site | 6;
			default: return 0;
			}
		}
		number config{}, pending{}, active{}, readbacks{}, retries{}, throttled{};
		uwp_work::pipeline_sample driver{};
		instant render{};
		number memory_waiters{};

		static constexpr number pair(number lo, number hi)
		{
			return (std::min)(lo, 65535u) | ((std::min)(hi, 65535u) << 16);
		}

		void annotate(site_sample& sites, instant now) const
		{
			if ((sites[16] >> 4) || sites[20] || sites[23] || sites[24] || sites[26] ||
				(sites[32] != 2 && sites[32] != 3 && !uwp_impact::tagged(sites[17]))) return;
			// Only a tagged, idle LBP2 record uses the spare draw byte.
			// A real draw, FIFO failure or PPU fault always has precedence.
			if (sites[32] == 2) sites[33] = (std::min)(memory_waiters, 255u);
			const auto when = render >> 4;
			const auto age = when && when <= now ? (std::min)(now - when, instant{0xfffffff}) : 0;
			sites[23] = tag | (config & 15u);
			sites[24] = pair(pending, active);
			sites[28] = driver.oldest_ms;
			sites[29] = pair(driver.queued, driver.active);
			sites[30] = driver.longest_ms;
			sites[31] = when && when <= now ? static_cast<number>((age << 4) | (render & 15u)) : 0u;
			sites[35] = pair(readbacks, retries);
			sites[36] = driver.deferred;
			sites[37] = throttled;
		}
	};

	// A long gap between observations can make a single heartbeat look
	// healthy. Record the interval and its longest measured section. Any
	// section can include scheduler delays. This timer runs on the monitor.
	enum class poll_stage : number { none, sleep, log, session, gameplay, probe, marker, other };
	struct poll_timer
	{
		using clock = std::chrono::steady_clock;
		clock::time_point previous{}, cursor{};
		clock::duration longest{};
		poll_stage stage{};

		void mark(poll_stage completed, clock::time_point now = clock::now())
		{
			if (now - cursor > longest)
			{
				longest = now - cursor;
				stage = completed;
			}
			cursor = now;
		}

		void reset()
		{
			previous = cursor;
			longest = {};
			stage = {};
		}
	};

	// Watchdog sample[12], Xbox .80+. Keep the 27-column transport and
	// leave GPU HRESULT and error flags untouched. Low 11 bits count PPU
	// workers. Bit 11 indicates a live RSX event send retry after CELL_EBUSY.
	// Bits 12..16 indicate activity at the sample (DMA, submit,
	// readback, shell copy, Present). Bits 17..20 hold the cache saver phase.
	// Bits 21..27 count seconds between polls, capped at 127. Bits 28..30
	// identify the longest section. On .94+ bit 31 identifies a fatal
	// SPURS kernel message. No thread names or guest addresses are retained.
	struct poll_context
	{
		number busy{}, waits{}, saver{}, seconds{};
		poll_stage stage{};
		bool retrying{}, spurs{};

		constexpr number encode() const
		{
			return (std::min)(busy, 2047u) | (number(retrying) << 11) | ((waits & 31u) << 12) | ((saver & 15u) << 17) |
				((std::min)(seconds, 127u) << 21) | ((number(stage) & 7u) << 28) | (number(spurs) << 31);
		}

		static constexpr poll_context decode(number value)
		{
			return {value & 2047u, value >> 12 & 31u, value >> 17 & 15u,
				value >> 21 & 127u, poll_stage(value >> 28 & 7u), (value & 2048u) != 0, bool(value >> 31)};
		}
	};

	enum class native_fault : number { none, access, execution, stack, other, terminate, allocation, guard };

	// Xbox .81+ sample[11]. Preserve the separate live RSX/wait/saver
	// observations in [12], GPU HRESULT, pause bit and PUT/GET semantics.
	// Bits 0..10 gated workers, 11 fence wait, 12 flush wait, 13..15 XAML
	// phase, 16..20 seconds in that phase, 21..25 seconds in the longest
	// poll section (both capped at 31). 26/27 latch suspend/resume for this
	// boot, 28..30 classify a recovered unhandled native fault. On .94+
	// bit 31 indicates the SPU's specific STOP-zero and opcode-zero pair.
	struct host_context
	{
		number gated{};
		bool fence{}, flush{};
		shell_phase phase{};
		number phase_seconds{}, longest_seconds{}, lifecycle_bits{};
		native_fault fault{};
		bool zero_stop{};

		constexpr number encode() const
		{
			return (std::min)(gated, 2047u) | (number(fence) << 11) | (number(flush) << 12) |
				((number(phase) & 7u) << 13) | ((std::min)(phase_seconds, 31u) << 16) |
				((std::min)(longest_seconds, 31u) << 21) | ((lifecycle_bits & 3u) << 26) | ((number(fault) & 7u) << 28) |
				(number(zero_stop) << 31);
		}
		static constexpr host_context decode(number value)
		{
			return {value & 2047u, bool(value & 2048u), bool(value & 4096u), shell_phase(value >> 13 & 7u),
				value >> 16 & 31u, value >> 21 & 31u, value >> 26 & 3u, native_fault(value >> 28 & 7u), bool(value >> 31)};
		}
	};

	// Classify only fatal signals. The listener stores two bits and never
	// copies the crash message, the thread prefix or the mailbox contents.
	enum spu_context : number { zero_stop_seen = 1, spurs_seen = 2 };
	inline number spu_failure_context(std::string_view message, std::string_view prefix = {})
	{
		const bool zero = message.find("Unknown STOP code: 0x0 (op=0x0,") != message.npos;
		const bool kernel = prefix.find("CellSpursKernel") != prefix.npos || message.find("CellSpursKernel") != message.npos;
		return (zero ? zero_stop_seen : 0u) | (kernel ? spurs_seen : 0u);
	}

	struct thread_stamps
	{
		instant now{}, frame{}, main{}, overlay{}, present{}, shell{};

		// Never report an event older than this boot or the last pause.
		// A missing stamp (e.g. the legacy shell) retains the counter fallback.
		number age(instant stamp, number fallback, number elapsed) const
		{
			if (!stamp || !now) return fallback;
			return stamp >= now ? 0u : static_cast<number>((std::min)((now - stamp) / 1000, instant(elapsed)));
		}
	};

	struct observation
	{
		number frame{}, main{}, overlay{}, present{}, built{}, loaded{}, gated{}, busy{}, pending{};
		progress work{};
		number cached{}, prepared{}, queued{}, optimized{}, packets{}, decoded{}, output{}, errors{};
		number waits{}, saver{};
		bool retrying{};
		number poll_seconds{};
		poll_stage longest_stage{};
		thread_stamps stamps{};
		number longest_seconds{}, transitions{};
		bool fence{}, flush{};
		native_fault fault{};
		number spu_detail{};

		void finish_poll(poll_timer& timer, bool reset)
		{
			const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timer.cursor - timer.previous).count();
			poll_seconds = !reset && seconds >= 2 ? static_cast<number>(seconds) : 0u;
			longest_stage = poll_seconds ? timer.stage : poll_stage::none;
			longest_seconds = poll_seconds ? static_cast<number>(std::chrono::duration_cast<std::chrono::seconds>(timer.longest).count()) : 0;
			stamps.now = millis(timer.cursor);
			timer.reset();
		}
	};
	// One sample per ten seconds, faster under pressure and during gaps, plus
	// the most recent instant. All clocks are relative to game start.
	using sample = std::array<number, 27>;
	struct detector
	{
		observation last{};
		number frame_at{}, progress_at{}, main_at{}, overlay_at{}, present_at{}, sampled_at{}, resume_at{};
		bool stalled{}, failed{}, seen_present{}, seen_frame{};
		std::deque<sample> history;
		sample current{};
		sample peak_memory{};
		bool live{};

		explicit detector(observation baseline = {}) : last(baseline) {}

		// Capture what was active at the poll, even before a two-second
		// stall is detectable. Activity is context, never a failure flag.
		sample checkpoint() const
		{
			auto row = current;
			if (!live) return row;
			auto host = host_context::decode(row[11]);
			host.fence = last.fence;
			host.flush = last.flush;
			host.phase = shell_phase(last.stamps.shell & 7u);
			host.phase_seconds = last.stamps.age(last.stamps.shell >> 3, 0, row[0] - resume_at);
			auto ctx = poll_context::decode(row[12]);
			ctx.waits = last.waits;
			ctx.saver = last.saver;
			ctx.retrying = last.retrying;
			row[11] = host.encode();
			row[12] = ctx.encode();
			return row;
		}

		void remember(const sample& row)
		{
			if (!history.empty() && history.back()[0] == row[0])
				history.back() = row;
			else
				history.push_back(row);
			if (history.size() > 12) history.pop_front();
		}

		event tick(number now, const observation& o, bool hold, bool crashed)
		{
			const bool frame = last.frame != o.frame;
			const bool lifecycle_change = o.transitions != last.transitions;
			// A suspension that fit entirely between polls should leave its
			// timing evidence, but it must never be counted as a 90s freeze.
			const bool boundary = hold || lifecycle_change;
			// If the monitor itself was descheduled, the ordinary history
			// may be ten seconds behind. Preserve the poll before the gap.
			if (live && !boundary && now > current[0] && (o.poll_seconds >= 2 || crashed))
				remember(checkpoint());
			live = !boundary;
			seen_frame |= frame;
			const bool advanced = last.built != o.built || last.loaded != o.loaded ||
				last.work.pdone != o.work.pdone || last.work.ptotal != o.work.ptotal ||
				last.work.fdone != o.work.fdone || last.work.ftotal != o.work.ftotal ||
				last.prepared != o.prepared || last.optimized != o.optimized;
			if (boundary) resume_at = now;
			const auto elapsed = now - resume_at;
			const auto at = [&](instant stamp, number previous, bool changed)
			{
				return now - o.stamps.age(stamp, changed || boundary ? 0u : now - previous, elapsed);
			};
			frame_at = at(o.stamps.frame, frame_at, frame);
			if (advanced || boundary) progress_at = now;
			main_at = at(o.stamps.main, main_at, last.main != o.main);
			overlay_at = at(o.stamps.overlay, overlay_at, last.overlay != o.overlay);
			if (last.present != o.present) seen_present = true;
			present_at = at(o.stamps.present, present_at, last.present != o.present);
			last = o;
			const bool delayed = !hold && o.poll_seconds >= 2;
			const bool late = !hold && ((seen_frame && now - frame_at >= 2) || (seen_present && now - present_at >= 2));
			poll_context context{o.busy};
			host_context host{o.gated};
			host.lifecycle_bits = o.transitions & 3u;
			host.fault = o.fault;
			host.zero_stop = crashed && (o.spu_detail & zero_stop_seen);
			context.spurs = crashed && (o.spu_detail & spurs_seen);
			if (late || delayed || crashed)
			{
				host.fence = o.fence;
				host.flush = o.flush;
				host.phase = shell_phase(o.stamps.shell & 7u);
				host.phase_seconds = o.stamps.age(o.stamps.shell >> 3, 0, elapsed);
				host.longest_seconds = delayed ? o.longest_seconds : 0;
			}
			if (late || delayed)
			{
				context.waits = o.waits;
				context.saver = o.saver;
				context.retrying = o.retrying;
			}
			if (delayed)
			{
				context.seconds = o.poll_seconds;
				context.stage = o.longest_stage;
			}
			current = {now, o.frame, now - frame_at, now - progress_at, now - main_at, now - overlay_at,
				now - present_at, o.work.used_mib, o.work.limit_mib, o.built, o.loaded, host.encode(), context.encode(),
				o.work.pdone, o.work.ptotal, o.work.fdone, o.work.ftotal,
				// The main loop samples PUT/GET only during a no-frame gap. Drop
				// prior observations on progress, and retain the latest fresh
				// reading between polls of the same uninterrupted gap.
				boundary || frame ? 0u : o.pending ? o.pending : current[17], number(hold),
				o.cached, o.prepared, o.queued, o.optimized, o.packets, o.decoded, o.output, o.errors};
			if (live && current[7] > peak_memory[7]) peak_memory = checkpoint();
			const number previous_memory = history.empty() ? 0 : history.back()[7];
			const number change = o.work.used_mib > previous_memory ? o.work.used_mib - previous_memory : previous_memory - o.work.used_mib;
			const bool pressure = o.work.limit_mib && std::uint64_t{o.work.used_mib} * 100 >= std::uint64_t{o.work.limit_mib} * 85;
			if (history.empty() || ((delayed || lifecycle_change) && now > sampled_at) || now - sampled_at >= 10 ||
				(now - sampled_at >= 2 && (late || pressure || change >= 128)))
			{
				sampled_at = now;
				remember(checkpoint());
			}
			if (failed) return event::none;
			if (crashed)
			{
				failed = true;
				return event::failure;
			}
			if (boundary) return event::none;
			// Long loading screens are common. Continued compilation suppresses a no-frame alert.
			// The compositor also presents once a second while the game's last image is held.
			const bool frozen = (now - frame_at >= 90 && now - progress_at >= 90) ||
				(seen_present && now - present_at >= 90 && now - frame_at < 5);
			if (frozen && !stalled)
			{
				stalled = true;
				return event::stall;
			}
			if (stalled && !frozen && frame && (!seen_present || now - present_at < 5))
			{
				stalled = false;
				return event::recovery;
			}
			return event::none;
		}
	};

	// Use the same recognition for the live listener and a verified
	// previous-launch log. The renderer can split the name and prose
	// across lines. Do not infer an allocation failure from "memory" alone.
	inline number vulkan_reason(std::string_view s) noexcept
	{
		const auto has = [s](std::string_view term) { return s.find(term) != s.npos; };
		if (has("VK_ERROR_OUT_OF_DEVICE_MEMORY") || has("Out of video memory (VRAM)") ||
			has("Out of device memory") || has("out of device memory")) return 6;
		if (has("VK_ERROR_OUT_OF_HOST_MEMORY") || has("Out of host memory (system RAM)") ||
			has("Out of host memory") || has("out of host memory")) return 7;
		if (has("VK_ERROR_DEVICE_LOST")) return 8;
		return 0;
	}

	inline number classify(std::string_view s)
	{
		const auto has = [s](std::string_view term) { return s.find(term) != s.npos; };
		number bits = 0;
		if (const auto reason = vulkan_reason(s)) bits |= graphics | (reason == 8 ? device_lost : memory_error);
		if (has("GPU device was lost") || has("DEVICE_LOST") || has("DEVICE_REMOVED")) bits |= device_lost;
		if (has("Vulkan device lost, the renderer will be replaced: Timeout event (VK_TIMEOUT)")) bits |= graphics | device_lost;
		if (has("OUT_OF_HOST_MEMORY") || has("OUT_OF_DEVICE_MEMORY") || has("E_OUTOFMEMORY") || has("out of memory") || has("Out of memory") || has("out of video") ||
			has("bad_alloc") || has("allocation failed")) bits |= memory_error;
		if (has("PPU") || has("LLVM") || has("ppu_initialize")) bits |= ppu;
		if (has("Function aborted: cellSslCertificateLoader")) bits |= certificate_abort;
		if (has("Access violation reading location") || has("Access violation writing location") ||
			has("Access violation executing location")) bits |= guest_access;
		if (has("RSX") || has("Vulkan") || has("VK_") || has("FP CAL instruction")) bits |= graphics;
		if (has("SPU")) bits |= spu;
		if (has("Stopping emulator took too long")) bits |= stop_timeout;
		if (has("UWP stall: no new frame")) bits |= frame_gap;
		if (has("UWP stall: frames resumed")) bits |= resumed;
		if (has("Failed to load module")) bits |= link_error;
		return bits;
	}

	// Store the first fatal classification atomically with the fatal bit.
	// Never send a string, guest address, filename or hash of a message.
	// Later error categories can accumulate without changing this code.
	inline constexpr number signature_mask = 0x7fc0'0000u;
	inline number fatal_signature(std::string_view channel, std::string_view message,
		std::string_view prefix = {}) noexcept
	{
		const auto has = [&](std::string_view token) { return message.find(token) != message.npos; };
		const auto from = [&](std::string_view token)
		{
			return channel.find(token) != channel.npos || prefix.find(token) != prefix.npos;
		};
		const auto reason = [&]() -> number
		{
			if (has("Unknown STOP code: 0x0 (op=0x0,")) return 1;
			if (has("Unknown STOP code:")) return 2;
			if (has("Access violation reading location")) return 3;
			if (has("Access violation writing location")) return 4;
			if (has("Access violation executing location")) return 5;
			if (const auto vk = vulkan_reason(message)) return vk;
			if (has("DXGI_ERROR_DEVICE_REMOVED")) return 9;
			if (has("DXGI_ERROR_DEVICE_RESET")) return 10;
			if (has("DXGI_ERROR_DEVICE_HUNG")) return 11;
			if (has("DMA event did not signal")) return 12;
			if (has("VK_TIMEOUT")) return 13;
			if (has("vkCreateShaderModule")) return 14;
			if (has("vkCreateGraphicsPipelines")) return 15;
			if (has("vkQueueSubmit")) return 16;
			if (has("vkWaitForFences")) return 17;
			if (has("Stopping emulator took too long")) return 18;
			if (has("Failed to load module")) return 19;
			if (has("cellSslCertificateLoader")) return 20;
			if (has("E_OUTOFMEMORY")) return 21;
			if (has("bad_alloc")) return 22;
			if (has("allocation failed") || has("out of memory") || has("Out of memory")) return 23;
			if (has("GPU device was lost")) return 24;
			if (has("Verification failed") || has("ensure failed")) return 25;
			if (has("Unimplemented") || has("unimplemented")) return 26;
			if (has("illegal instruction") || has("Illegal instruction")) return 27;
			if (has("Unknown syscall")) return 28;
			if (has("stack overflow")) return 29;
			if (has("deadlock")) return 30;
			return 31;
		}();
		const number source =
			from("CellSpursKernel") || has("CellSpursKernel") ? 1 :
			from("SPU") ? 2 : from("PPU") ? 3 :
			has("vkCreateShaderModule") || has("vkCreateGraphicsPipelines") ? 4 :
			from("RSX") ? 5 : from("Vulkan") || has("VK_") ? 6 :
			from("XAudio") || from("cellAudio") ? 7 : from("cellVdec") ? 8 :
			from("cellAdec") ? 9 : from("LLVM") ? 10 :
			from("VM") ? 11 : from("SYS") ? 12 : from("HLE") ? 13 :
			channel.empty() && prefix.empty() ? 14 : 15;
		// Keep shader creation reasons unambiguous even if raised on an
		// SPU thread. For sources 1/2, 14 and 15 describe SPU faults.
		if (source == 1 || source == 2)
		{
			if (reason == 14 || reason == 15) return (4u << 27) | (reason << 22);
			if (reason == 31 && has("Compilation failed")) return (source << 27) | (14u << 22);
			if (reason == 2 && (has("Unknown STOP code: 0x1730 (") || message.ends_with("Unknown STOP code: 0x1730")))
				return (source << 27) | (15u << 22);
		}
		return (source << 27) | (reason << 22);
	}

	// The live monitor can distinguish a repeat of the LBP2 main-thread
	// fault from a different low-page read. Retain only a fixed category.
	struct lbp2_read_context
	{
		static constexpr number tag = 0x50343001u;
		static constexpr number signature = (3u << 27) | (3u << 22);
		counter first{};

		static number identify(std::string_view message, std::string_view prefix) noexcept
		{
			constexpr std::string_view read = "Access violation reading location 0x";
			constexpr std::string_view main_pc = "] Thread (main_thread) [0x";
			const auto start = prefix.find(main_pc);
			if (!prefix.starts_with("PPU[") || start == prefix.npos || !message.starts_with(read)) return 0;
			message.remove_prefix(read.size());
			prefix.remove_prefix(start + main_pc.size());
			number address{}, pc{};
			const auto value = std::from_chars(message.data(), message.data() + message.size(), address, 16);
			const auto site = std::from_chars(prefix.data(), prefix.data() + prefix.size(), pc, 16);
			if (value.ec != std::errc{} || address >= 4096 || site.ec != std::errc{} ||
				!message.substr(value.ptr - message.data()).starts_with(" (unmapped memory)") ||
				site.ptr - prefix.data() != 8 || !prefix.substr(8).starts_with("]")) return 0;
			return pc != 0x0013d2fcu ? 1u : address != 0x20u ? 2u : 3u;
		}

		void annotate(site_sample& sites) const noexcept
		{
			if (sites[32] != 2 || (sites[16] >> 4) || sites[20] || sites[23] || sites[24] || sites[26]) return;
			if (const auto code = first.load(std::memory_order_acquire))
			{
				sites[23] = tag;
				sites[24] = code;
				if (!sites[28]) sites[28] = spu_config.load(std::memory_order_relaxed) & 15u;
				if (!sites[29]) sites[29] = uwp_save_routes::incident_summary();
			}
		}
	};
	inline lbp2_read_context lbp2_read;

	inline void record_fatal(std::string_view channel, std::string_view message,
		std::string_view prefix, number detail) noexcept
	{
		const number mask = fatal | classify(channel) | classify(message) | (detail ? spu : 0u);
		const number signature = fatal_signature(channel, message, prefix);
		number observed = flags.load(std::memory_order_relaxed);
		while (!flags.compare_exchange_weak(observed,
			observed | mask | ((observed & signature_mask) ? 0u : signature),
			std::memory_order_release, std::memory_order_relaxed)) {}
		if (!(observed & signature_mask) && signature == lbp2_read_context::signature && game_code.load() == 2)
			lbp2_read.first.store(lbp2_read_context::identify(message, prefix), std::memory_order_release);
	}

	// Recovery calls this only on the bounded log segment AFTER verifying
	// its launch marker. Never classify text from the preceding game.
	struct terminal_evidence
	{
		number bits{}, spu_bits{};
	};
	inline terminal_evidence recover_first_fatal(std::string_view lines)
	{
		while (!lines.empty())
		{
			const auto nl = lines.find('\n');
			const auto line = lines.substr(0, nl);
			if (line.starts_with("·F ") && line.find("PAT:") == line.npos)
			{
				// A multi-line exception may put the Vulkan name below
				// the fatal header. Never join two logger records.
				const auto end_record = lines.find("\n·");
				const auto message = lines.substr(0, (std::min)(end_record, std::size_t{4096}));
				const number detail = spu_failure_context(line);
				const auto end = line.find("} ");
				const auto context = line.substr(0, end == line.npos ? 96 : end + 1);
				return {fatal | classify(message) | fatal_signature({}, message, context) | (detail ? spu : 0u), detail};
			}
			if (nl == lines.npos) break;
			lines.remove_prefix(nl + 1);
		}
		return {};
	}

	// The host exception filter emits a fixed marker to the guard log.
	// Never classify routine guest memory faults or arbitrary log text.
	inline native_fault read_native_fault(std::string_view log)
	{
		if (log == "native fault: access\n") return native_fault::access;
		if (log == "native fault: execution\n") return native_fault::execution;
		if (log == "native fault: stack\n") return native_fault::stack;
		if (log == "native fault: other\n") return native_fault::other;
		if (log == "native fault: terminate\n") return native_fault::terminate;
		if (log.starts_with("heap guard: out of memory: new of ")) return native_fault::allocation;
		if (log.starts_with("heap guard: ") && log.find(": block ") != log.npos) return native_fault::guard;
		return native_fault::none;
	}

	// Only classify explicit failures in the just-rotated logs. Ordinary boot
	// settings, shader/cache progress and unrelated historical logs are not faults.
	inline number recovered_faults(std::string_view core, std::string_view mesa, std::string_view heap)
	{
		number bits = 0;
		while (!core.empty())
		{
			const auto nl = core.find('\n');
			const auto line = core.substr(0, nl);
			if (line.starts_with("·F ") && line.find("PAT:") == line.npos)
				bits |= fatal | classify(line);
			else if (line.starts_with("·E "))
			{
				const auto found = classify(line);
				bits |= found & (memory_error | device_lost | link_error | stop_timeout);
				if (found & device_lost) bits |= found & graphics;
			}
			if (nl == core.npos) break;
			core.remove_prefix(nl + 1);
		}
		if (mesa.find("DXGI_ERROR_DEVICE_REMOVED") != mesa.npos || mesa.find("VK_ERROR_DEVICE_LOST") != mesa.npos)
			bits |= device_lost | graphics;
		if (mesa.find("E_OUTOFMEMORY") != mesa.npos || mesa.find("VK_ERROR_OUT_OF_DEVICE_MEMORY") != mesa.npos ||
			mesa.find("VK_ERROR_OUT_OF_HOST_MEMORY") != mesa.npos)
			bits |= memory_error | graphics;
		if (heap.starts_with("heap guard: "))
			bits |= heap_error | (classify(heap) & memory_error);
		if (read_native_fault(heap) != native_fault::none) bits |= fatal;
		return bits;
	}

	inline bool hex_string(std::string_view s, std::size_t n)
	{
		return s.size() == n && s.find_first_not_of("0123456789abcdef") == s.npos;
	}

	inline std::string encode(event kind, std::string_view id, std::string_view version, number bits, number gpu, const detector& d, const site_sample* sites = nullptr)
	{
		std::string result = std::to_string(number(kind)) + "|" + std::string(id) + "|" + std::string(version)
			+ "|" + std::to_string(bits) + "|" + std::to_string(gpu) + "|";
		const auto append = [&](const sample& values)
		{
			for (number v : values)
			{
				result += std::to_string(v);
				result += ',';
			}
			result.back() = ';';
		};
		// Preserve the highest observed memory sample without inventing
		// a timestamp or exceeding 12 historical rows plus the final row.
		const auto& peak = d.peak_memory;
		const bool include_peak = peak[7] && peak[0] < d.current[0] && peak[7] > d.current[7];
		bool pending = include_peak;
		const auto skip = include_peak && d.history.size() == 12 &&
			d.history.back()[0] < d.current[0] &&
			std::none_of(d.history.begin(), d.history.end(), [&](const auto& s) { return s[0] == peak[0]; });
		for (const auto& s : d.history)
		{
			if (s[0] == d.current[0] || (skip && &s == &d.history.front())) continue;
			if (pending && peak[0] <= s[0])
			{
				append(peak);
				pending = false;
				if (peak[0] == s[0]) continue;
			}
			append(s);
		}
		if (pending) append(peak);
		append(d.checkpoint());
		result.pop_back();
		// A crash can precede the first source checkpoint. Carry only
		// the bounded game code in that case, never a title or path.
		site_sample fallback{};
		if (!sites && kind >= event::stall && kind <= event::interrupted)
		{
			label_sites(fallback);
			if (fallback[32] || fallback[17]) sites = &fallback;
		}
		// Only extend the final sample. Even a maximum-width history
		// fits after dropping the oldest row, without losing the fault.
		if (sites)
		{
			const auto from = result.rfind('|') + 1;
			for (const auto v : *sites)
			{
				result += ',';
				result += std::to_string(v);
			}
			while (result.size() > 4096)
			{
				const auto sep = result.find(';', from);
				if (sep == result.npos) break;
				result.erase(from, sep - from + 1);
			}
		}
		return result;
	}

	// Gameplay summaries retain the first 30 counters. Keep the original
	// incident format and its 19/27-counter checkpoints fully compatible.
	inline std::string encode_gameplay(std::string_view id, std::string_view version, const uwp_gameplay::row& values, number context = 0)
	{
		std::string result = "7|" + std::string(id) + "|" + std::string(version) + "|" + std::to_string(context) + "|0|";
		// Keep the original 4 KiB cap and old pending reports. If a pathological
		// set of large counters overflows, preserve every pre-.99 measurement.
		std::size_t prefix = 0;
		for (unsigned i = 0; i < values.size(); ++i)
		{
			if (i == uwp_gameplay::compatible_width) prefix = result.size();
			result += std::to_string(values[i]);
			result += ',';
		}
		if (result.size() > 4097) result.resize(prefix);
		result.pop_back();
		return result;
	}

	// Revalidate files from LocalState before upload. An arbitrary log or malformed checkpoint
	// must never become a request body, even if copied over the queue by hand.
	inline bool valid(std::string_view s)
	{
		if (s.size() > 4096 || s.size() < 40 || s[0] < '1' || s[0] > '7' || s[1] != '|' ||
			!hex_string(s.substr(2, 32), 32) || s[34] != '|') return false;
		const bool gameplay = s.front() == '7';
		s.remove_prefix(35);
		const auto take = [&s](char sep, number max, number* out = nullptr)
		{
			number v{};
			const auto end = s.data() + s.size();
			auto r = std::from_chars(s.data(), end, v);
			if (r.ec != std::errc{} || v > max || (r.ptr - s.data() > 1 && s.front() == '0')) return false;
			if (out) *out = v;
			if (!sep) return r.ptr == end;
			if (r.ptr == end || *r.ptr != sep) return false;
			s.remove_prefix(r.ptr + 1 - s.data());
			return true;
		};
		for (int i = 0; i < 4; ++i) if (!take(i == 3 ? '|' : '.', 65535)) return false;
		number bits = 0;
		if (!take('|', report_mask, &bits) || (gameplay && (bits & ~certificate_mask)) ||
			!take('|', gameplay ? 0 : UINT32_MAX)) return false;
		if ((bits & signature_mask) && (!(bits & fatal) || !(bits >> 27) || !((bits >> 22) & 31u))) return false;
		if (gameplay)
		{
			uwp_gameplay::row counts{};
			const auto width = std::count(s.begin(), s.end(), ',') + 1;
			if (width != 30 && width != 42 && width != 60 && width != 78 && width != 92 &&
				width != 96 && width != 104 && width != 108 && width != 116 && width != 124 && width != 132 && width != 140 && width != 156 && width != 244 && width != 256 && width != 288 && width != 320 && width != 360 && width != 365 && width != 402 && width != 433 && width != 465 && width != 473 && width != 503 && width != 523 && width != 524 && width != static_cast<int>(counts.size())) return false;
			for (number j = 0; j < static_cast<number>(width); ++j)
			{
				const number max = j == 4 || j == 5 ? 1000 : j == 24 ? 250 : j == 25 || j == 30 || j == 55 ? 1 :
					j == 26 ? 1080 : j == 29 ? 5 : j == 523 ? 4 : UINT32_MAX;
				if (!take(j + 1 == width ? '\0' : ',', max, &counts[j])) return false;
			}
			if (counts[36] > counts[35]) return false;
			for (number j = 37; j <= 40; ++j) if (counts[j] > counts[2]) return false;
			// Total excess must cover at least the single worst interval.
			if (width >= 42 && ((counts[6] > 50'000) != (counts[2] > 0) ||
				(counts[2] ? counts[41] < counts[6] - 50'000 : counts[41] != 0))) return false;
			if (width >= 60)
			{
				if (counts[35] || counts[36] || counts[48] > counts[46]) return false;
				for (number j = 49; j <= 52; ++j) if (counts[j] > counts[2]) return false;
				if (counts[58] > counts[1] || counts[56] < counts[33] || counts[57] < counts[43] ||
					(counts[56] > uwp_pacing::sync_target) != (counts[58] != 0)) return false;
			}
			if (width >= 78)
			{
				if (counts[60] < 25 || counts[60] > 800 || counts[61] > counts[2] || counts[62] > counts[1] ||
					counts[63] < counts[13] || counts[64] < counts[63] || (counts[63] > 50'000) != (counts[62] > 0) ||
					counts[67] > counts[1] || (!counts[67] && counts[68]) || (!counts[69] != !counts[70]) ||
					counts[71] > counts[1] || counts[77] > counts[1] || counts[72] < counts[77] ||
					counts[72] > 2ull * counts[77]) return false;
			}
			if (width >= 92 && (counts[81] > counts[78] || counts[82] > counts[78] ||
				counts[85] > counts[77] || counts[86] > counts[71] || counts[87] > 63)) return false;
			if (width >= 96 && (counts[92] > counts[1] || counts[93] > counts[94] || counts[95] > counts[71])) return false;
			if (width >= 104 && (counts[102] > counts[101] || counts[102] > counts[78] ||
				counts[103] > counts[2] || counts[103] > counts[97])) return false;
			if (width >= 108 && counts[107] > counts[71]) return false;
			if (width >= 288 && (counts[259] > counts[1] || counts[259] > counts[258] ||
				counts[260] > counts[259] || counts[262] > counts[2] || counts[262] > counts[259] ||
				counts[277] > counts[259] || counts[278] > counts[1] || counts[284] > counts[259] ||
				counts[285] > counts[259] || counts[286] > counts[287] || counts[287] > counts[0])) return false;
			if (width >= 320 && (counts[288] > 31 || counts[299] > 64 || counts[306] > 63 ||
				(counts[316] & 255) > 4 || ((counts[316] >> 8) && ((counts[316] >> 8) < 8 || (counts[316] >> 8) > 10)) || counts[278] < counts[2] ||
				counts[317] > counts[278] - counts[2] || counts[318] > counts[278] - counts[2] ||
				counts[319] > counts[278] - counts[2])) return false;
			if (width >= 360 && (counts[320] > counts[0] || counts[321] > counts[6] ||
				counts[326] > counts[325] || counts[328] > counts[324] || counts[329] > 2 ||
				counts[330] > (counts[465] ? 3u : 2u) || counts[332] > 3 || counts[333] > counts[340] ||
				counts[334] > counts[342] || counts[335] > counts[258] || counts[336] > counts[93] ||
				counts[341] > 4 || counts[343] > 4 || counts[344] > 2ull * counts[1] + counts[465] ||
				counts[345] > counts[72] || counts[346] > counts[1] || counts[347] < counts[331] ||
				counts[348] < counts[325] || counts[349] < counts[326] || counts[349] > counts[348] ||
				counts[356] > counts[357])) return false;
			if (width >= 402 && (counts[375] > counts[72] || counts[376] > counts[72] || counts[377] > counts[72] ||
				counts[378] > counts[377] || counts[379] > 31 || counts[381] > counts[1] || counts[382] > counts[381] ||
				counts[382] > counts[2] || counts[385] > counts[2] || counts[386] > counts[2] ||
				counts[395] > 7 || counts[396] > 31 || counts[401] > 375)) return false;
			if (width >= 433 && (counts[416] > counts[377] || counts[417] > counts[344] ||
				counts[420] > 750 || counts[421] > counts[2] || counts[423] > counts[3])) return false;
			if (width >= 433)
				for (unsigned i = 424; i < 432; ++i)
					if (counts[i] > counts[2]) return false;
			if (width == 568)
			{
				std::uint64_t frames = 0, skipped = 0, fences = 0;
				for (int i = 528; i < 560; i += 8)
				{
					frames += counts[i];
					fences += counts[i + 6];
					skipped += counts[i + 7];
					if (counts[i + 7] > counts[i]) return false;
				}
				if (frames != counts[1] || skipped != counts[259] || uwp_gameplay::narrow(fences) != counts[64] ||
					counts[526] > counts[524] || counts[526] > counts[525] || counts[560] > counts[2] ||
					counts[561] > counts[41] || counts[562] > counts[262] || counts[562] > counts[430] ||
					counts[563] > counts[510] || counts[512] > counts[563] || counts[564] > counts[511]) return false;
			}
			if (width >= 523 && (counts[510] > counts[1] || counts[511] > counts[41] ||
				counts[512] > counts[510] || counts[512] > counts[28])) return false;
			if (width >= 503)
			{
				std::uint64_t excess = 0;
				for (unsigned i = 481; i <= 488; ++i) excess += counts[i];
				if (uwp_gameplay::narrow(excess) != counts[41] || counts[502] > counts[344] ||
					(!counts[387] && (counts[495] || counts[496] || counts[497]))) return false;
			}
			if (width >= 473 && (counts[465] > counts[1] || counts[465] * 3ull > counts[344] ||
				counts[466] > counts[377] || counts[467] > counts[1] || counts[470] > counts[469] ||
				counts[472] > counts[1])) return false;
			if (width >= 465 && (counts[433] > counts[1] || counts[434] > counts[433] || counts[435] > counts[434] ||
				counts[436] > counts[1] || counts[437] > counts[1] || counts[440] > 5 || counts[441] > 16 ||
				counts[441] > counts[1] || counts[443] > counts[442] || counts[453] > counts[443] ||
				counts[454] > counts[444] || counts[455] > 15 || counts[459] > 255 || counts[460] > 15 ||
				counts[463] > 7 || counts[464] > 3)) return false;
			const bool tail = width >= 402 && counts[29] == 4;
			return counts[0] >= (tail ? 1u : 5000u) && counts[1] >= (tail ? 1u : 2u) && counts[3] <= counts[2] && counts[2] <= counts[1] &&
				counts[4] <= counts[5] && (counts[26] == 720 || counts[26] == 1080) &&
				counts[27] <= counts[2] && counts[28] <= counts[2] && counts[29] != 0 &&
				(counts[29] != 5 || counts[0] >= 30'000);
		}
		const auto first = s.substr(0, s.find(';'));
		const auto base = std::count(first.begin(), first.end(), ',') + 1;
		for (int i = 0; i < 13; ++i)
		{
			const bool last_row = s.find(';') == s.npos;
			const auto width = last_row ? std::count(s.begin(), s.end(), ',') + 1 : base;
			const bool extended = last_row && (width == 47 || width == 59 || width == 60 || width == 66);
			if (width != 19 && width != 27 && !extended) return false;
			if (width != base && !(base == 27 && extended)) return false;
			for (int j = 0; j < width; ++j)
			{
				const char sep = j + 1 < width ? ',' : last_row ? '\0' : ';';
				number value{};
				const number ceiling = j == 18 ? 1u : (j == 17 || j == 61) ? 2u : j == 43 ? 239u :
					(j == 45 || j == 49 || j == 60) ? 255u : (j == 47 || j == 48) ? 10u :
					(j == 59 || j == 65) ? 4u : UINT32_MAX;
				if (!take(sep, ceiling, &value)) return false;
				if (j >= 27 && j < 43 && value && (!(value >> 24) || (value >> 24) > 11 ||
					!(value & 0xffffu) || !(value & 0xff0000u))) return false;
			}
			if (last_row) return true;
		}
		return false;
	}
	// The caller has matched the launch ID. A path launch may acquire
	// its game code only at on_run, after begin() or a monitor poll.
	// Never overwrite another game, a join index or an exit checkpoint.
	inline bool recover_impact(std::string& body, number v)
	{
		if (!uwp_impact::tagged(v) || !valid(body) || body.front() != '4') return false;
		const auto start = body.find_last_of("|;") + 1;
		const std::string_view last = std::string_view(body).substr(start);
		const auto width = std::count(last.begin(), last.end(), ',') + 1;
		if (width != 27 && width != 66) return false;
		const auto column = [&](unsigned n)
		{
			auto pos = start;
			for (unsigned i = 0; i < n; ++i) pos = body.find(',', pos) + 1;
			return pos;
		};
		auto updated = body;
		if (width == 27)
		{
			// Only the single, unpaused zero-time/zero-frame boot sample.
			if (body[start - 1] != '|' || !last.starts_with("0,0,") || body[column(18)] != '0') return false;
			site_sample sites{};
			sites[17] = v;
			for (const auto value : sites) updated += ',' + std::to_string(value);
		}
		else
		{
			if (body[column(59)] != '0') return false;
			const auto index = column(43);
			const auto from = body.find(',', index) + 1;
			const auto to = body.find(',', from);
			number step{}, prior{};
			std::from_chars(body.data() + index, body.data() + from - 1, step);
			std::from_chars(body.data() + from, body.data() + to, prior);
			if ((step >> 4) || (prior && (!uwp_impact::tagged(prior) || ((prior ^ v) & 3)))) return false;
			if (!prior && body[column(18)] != '0') return false;
			updated.replace(from, to - from, std::to_string(v));
		}
		if (!valid(updated)) return false;
		body.swap(updated);
		return true;
	}

	// On dashboard recovery the OS may not have persisted the last update.
	// Accept only a complete, checked record for this exact launch.
	inline bool recover_impact(std::string& body, std::string_view bytes)
	{
		if (bytes.size() != sizeof(uwp_impact::record) || body.size() < 34) return false;
		uwp_impact::record r{};
		std::memcpy(&r, bytes.data(), sizeof(r));
		return recover_impact(body, uwp_impact::unpack(r, std::string_view(body).substr(2, 32)));
	}

	// A receipt is only meaningful for an actual incident, not a gameplay
	// summary or pairing probe. The displayed version comes from validated data.
	inline std::string_view incident_version(std::string_view body)
	{
		if (!valid(body) || body.front() < '1' || body.front() > '4') return {};
		body.remove_prefix(35);
		return body.substr(0, body.find('|'));
	}

	inline std::optional<std::uint64_t> log_offset(std::string_view value)
	{
		if (value.empty() || (value.size() > 1 && value.front() == '0')) return {};
		std::uint64_t offset{};
		const auto end = value.data() + value.size();
		const auto parsed = std::from_chars(value.data(), end, offset);
		if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
		return offset;
	}

	// Local only. The optional Mesa offset extends the original id|core
	// bookmark. Reject both offsets if either field or the launch ID is bad.
	inline std::optional<std::uint64_t> recovery_offset(std::string_view checkpoint, std::string_view bookmark,
		std::optional<std::uint64_t>* mesa = nullptr)
	{
		if (mesa) mesa->reset();
		if (!valid(checkpoint) || checkpoint.front() != '4' || bookmark.size() < 34 ||
			bookmark.substr(0, 33) != checkpoint.substr(2, 33)) return {};
		bookmark.remove_prefix(33);
		const auto split = bookmark.find("|m=");
		const auto core = log_offset(bookmark.substr(0, split));
		if (core && split != bookmark.npos)
		{
			const auto driver = log_offset(bookmark.substr(split + 3));
			if (!driver) return {};
			if (mesa) *mesa = driver;
		}
		return core;
	}

	// Pending lines from another game may follow the saved file position.
	// Only accept the last complete, matching launch stamp in the lookahead.
	inline std::optional<std::size_t> session_log_start(std::string_view prefix, std::string_view id)
	{
		constexpr std::string_view stamp = "UWPIncident: Session ";
		const auto pos = prefix.rfind(stamp);
		if (pos == prefix.npos || !hex_string(id, 32)) return {};
		const auto start = pos + stamp.size();
		if (prefix.substr(start, id.size()) != id) return {};
		const auto after = start + id.size();
		const auto rest = prefix.substr(after);
		if (rest.starts_with("\r\n")) return after + 2;
		if (rest.starts_with("\n")) return after + 1;
		return {};
	}

	inline std::uint64_t tail_bytes(std::uint64_t size, std::uint64_t from, std::uint64_t limit)
	{
		return size > from ? (std::min)(size - from, limit) : 0;
	}

	inline terminal_evidence session_faults(std::string_view lines)
	{
		auto recovered = recover_first_fatal(lines);
		const auto bytes = tail_bytes(lines.size(), 0, 256 * 1024);
		recovered.bits |= recovered_faults(lines.substr(lines.size() - bytes), {}, {});
		return recovered;
	}

	// An independent copy of the initial checkpoint has no evidentiary
	// value on its own. Require the complete terminal suffix from this
	// boot or an exact last-chance marker. Never join different launches.
	inline std::array<char, 10> fatal_suffix(number bits, number detail) noexcept
	{
		std::array<char, 10> bytes{};
		bytes[0] = '!';
		for (unsigned i = 0; i < 8; ++i)
			bytes[1 + i] = "0123456789abcdef"[(bits >> ((7 - i) * 4)) & 15];
		bytes[9] = static_cast<char>('0' + (detail & 3));
		return bytes;
	}

	inline terminal_evidence recover_signal(std::string& checkpoint, std::string_view saved, native_fault native)
	{
		terminal_evidence out{};
		const auto at = saved.find('!');
		const auto header = saved.substr(0, at);
		if (header.empty() || header.front() != '4' || !valid(header)) return {};
		if (at != saved.npos)
		{
			if (saved.size() != at + 10 || saved.back() < '0' || saved.back() > '3' || !hex_string(saved.substr(at + 1, 8), 8)) return {};
			std::from_chars(saved.data() + at + 1, saved.data() + at + 9, out.bits, 16);
			out.spu_bits = saved.back() - '0';
			if (!(out.bits & fatal) || (out.bits & ~report_mask) ||
				((out.bits & signature_mask) && (!(out.bits >> 27) || !((out.bits >> 22) & 31u)))) return {};
		}
		else if (native == native_fault::none) return {};
		if (checkpoint.empty()) checkpoint.assign(header);
		if (!valid(checkpoint) || checkpoint.front() != '4' || checkpoint.compare(2, 32, header, 2, 32)) return {};
		return out;
	}

	// Preserve the interrupted event, original ID, build and all observations.
	// A native marker from .81+ annotates the final 27-column sample.
	inline std::string with_faults(std::string checkpoint, number extra, native_fault fault = native_fault::none, number detail = 0)
	{
		if ((!extra && fault == native_fault::none && !detail) || !valid(checkpoint) || checkpoint.front() != '4') return checkpoint;
		if (fault != native_fault::none || detail)
		{
			extra |= fatal;
			if (detail) extra |= spu;
			const auto row = checkpoint.find_last_of("|;") + 1;
			const auto last = std::string_view(checkpoint).substr(row);
			if (std::count(last.begin(), last.end(), ',') >= 26)
			{
				auto first = row;
				for (int i = 0; i < 11; ++i) first = checkpoint.find(',', first) + 1;
				const auto end = checkpoint.find(',', first);
				number encoded{};
				std::from_chars(checkpoint.data() + first, checkpoint.data() + end, encoded);
				auto host = host_context::decode(encoded);
				if (fault != native_fault::none) host.fault = fault;
				host.zero_stop |= bool(detail & zero_stop_seen);
				if (detail & spurs_seen)
				{
					const auto last_poll = checkpoint.find(',', end + 1);
					std::from_chars(checkpoint.data() + end + 1, checkpoint.data() + last_poll, encoded);
					auto poll = poll_context::decode(encoded);
					poll.spurs = true;
					checkpoint.replace(end + 1, last_poll - end - 1, std::to_string(poll.encode()));
				}
				checkpoint.replace(first, end - first, std::to_string(host.encode()));
			}
		}
		const auto from = checkpoint.find('|', 35) + 1;
		const auto to = checkpoint.find('|', from);
		number bits{};
		std::from_chars(checkpoint.data() + from, checkpoint.data() + to, bits);
		if (bits & signature_mask) extra &= ~signature_mask;
		checkpoint.replace(from, to - from, std::to_string(bits | (extra & report_mask)));
		return checkpoint;
	}
}
