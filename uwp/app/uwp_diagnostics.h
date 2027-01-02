#pragma once

#include "uwp_spu_defaults.h"
#include "uwp_fifo_guard.h"
#include "uwp_impact.h"
#include "uwp_scanout.h"
#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

// Hot paths only publish counters. A terminal callback can additionally
// append one fixed classification to a handle prepared at launch.
namespace uwp_diagnostics
{
	using counter = std::atomic<std::uint32_t>;
	inline counter frames{}, main_loop{}, ui{}, presents{}, linked{}, compiled{}, waiting{}, compiling{}, rsx_pending{};
	inline counter flags{}, gpu_error{}, completed_geometry{};
	// Fixed categories in the private numeric inbox. Never transmit a
	// guest string, path or serial. Zero is deliberately unclassified.
	inline counter game_code{}, spu_config{};
	inline constexpr unsigned identify_game(std::string_view serial, std::string_view title)
	{
		if (uwp_spu::is_infamous(serial)) return 4;
		if (const auto edition = uwp_spu::mk9_edition(serial)) return 4 + edition;
		constexpr std::string_view first[] = {"BCUS98148", "BCUS98199", "BCUS98208", "NPUA80472",
			"BCES00141", "BCES00611", "NPEA00241", "BCJS30018", "NPJA00052"};
		constexpr std::string_view second[] = {"BCUS98245", "BCUS98372", "NPUA80662", "BCES00850",
			"BCES01086", "BCES01345", "BCES01346", "NPEA00324", "BCJS30058"};
		for (auto id : first) if (serial == id) return 1;
		for (auto id : second) if (serial == id) return 2;
		if (uwp_rsx::is_lbp3(serial)) return 3;

		// Unlisted editions must match the full name and a known suffix.
		// Exclude Karting, demos, inFamous 2 and Festival of Blood.
		if (title.size() > 160) return 0;
		char text[64]{};
		unsigned n = 0;
		for (unsigned char c : title)
		{
			if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
			if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
			{
				if (n == sizeof(text)) return 0;
				text[n++] = static_cast<char>(c);
			}
		}
		std::string_view name(text, n);
		if (name == "infamous") return 4;
		constexpr std::string_view prefix = "littlebigplanet";
		if (!name.starts_with(prefix)) return 0;
		name.remove_prefix(prefix.size());
		unsigned game = 1;
		if (!name.empty() && name.front() >= '1' && name.front() <= '3')
		{
			game = name.front() - '0';
			name.remove_prefix(1);
		}
		if (name.empty() || name == "gameoftheyearedition" || name == "goty" || name == "specialedition" ||
			name == "extrasedition" || name == "extras" || name == "marveledition" || name == "playstation3")
			return game;
		return 0;
	}
	inline counter fence_waits{}, flush_waits{}, native_failure{};

	// Record progress on the thread doing the work. Reading a counter
	// only after a late watchdog wake loses when the last change happened.
	// All stamps are local monotonic milliseconds. Only relative ages leave
	// the process. Each shell phase shares one atomic with its entry time.
	using instant = std::uint64_t;
	static_assert(std::atomic<instant>::is_always_lock_free);
	using steady = std::chrono::steady_clock;
	inline instant millis(steady::time_point time = steady::now())
	{
		return static_cast<instant>(std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count());
	}

	enum class shell_phase : unsigned { none, controller, frame_lock, acquire, waiting_frame, copy, present, idle };
	struct heartbeat
	{
		std::atomic<instant> stamp{};
		void beat(instant now = millis()) { stamp.store(now, std::memory_order_relaxed); }
		instant read() const { return stamp.load(std::memory_order_relaxed); }
	};
	inline heartbeat frame_beat, main_beat, overlay_beat, present_beat, shell_beat;
	// Last observed command milestone, independent of completed flips.
	enum class render_phase : unsigned { none, geometry, upload, flip, pipelines, submit, flush, present, returned,
		advance, trim, next_buffer, recording, sync, cache_end, cleanup };
	inline heartbeat render_beat, burst_beat;
	inline counter live_draws{}, live_upload{}, save_delays{}, vk_failure{};
	inline void render(render_phase phase, unsigned draws, unsigned bytes, instant now = millis())
	{
		live_draws.store(draws, std::memory_order_relaxed);
		live_upload.store(bytes, std::memory_order_relaxed);
		render_beat.stamp.store((now << 4) | static_cast<unsigned>(phase), std::memory_order_release);
	}

	inline bool allow_snapshot(unsigned count, unsigned& deferrals, instant now, instant frame, instant burst)
	{
		// No live snapshot if frame delivery stopped. Bound the extra
		// deferrals during continuous progress. Final save is independent.
		if (!count || !frame || now < frame || now - frame > 400) return false;
		if (deferrals < 2 && (count < 120 || (burst && (burst > now || now - burst < 2000))))
		{
			++deferrals;
			return false;
		}
		deferrals = 0;
		return true;
	}

	inline void enter_shell(shell_phase phase, instant now = millis())
	{
		shell_beat.beat((now << 3) | static_cast<unsigned>(phase));
		uwp_impact::events.shell(static_cast<unsigned>(phase));
	}

	// A complete suspend and resume can fall between polls. The serial
	// records repeated transitions, even after both flags have latched.
	inline counter lifecycle{};
	inline void lifecycle_edge(bool entering)
	{
		auto value = lifecycle.load(std::memory_order_relaxed);
		while (!lifecycle.compare_exchange_weak(value, (value + 4u) | (entering ? 1u : 2u),
			std::memory_order_release, std::memory_order_relaxed)) {}
	}
	// Low nibble is the current phase (0 idle). Generation bits above
	// the phase are local only and must never be included in a report.
	inline std::atomic<unsigned> saver_phase{};
	// Independent of the Vulkan saver. Both phases fit in one byte
	// in the numeric gap report. No thread names or addresses.
	enum class exit_step : unsigned { running, confirmed, queued, dispatched, stopping, joining, joined,
		final_queue, cleanup, objects, memory, jit, reset, callback, reports };
	inline std::atomic<exit_step> shutdown_step{exit_step::running};
	inline unsigned exit_status(unsigned saver)
	{
		return (saver & 15u) | (static_cast<unsigned>(shutdown_step.load(std::memory_order_relaxed)) << 4);
	}
	// Source checkpoints. Fixed file/operation enums and build-relative
	// line numbers only. Each subsystem updates a separate cache line.
	enum class lane : unsigned { draw, submit, main, display, audio, quit, cache, transfer };
	enum class unit : unsigned { draw = 1, render, present, main, audio, system, pipeline, frontend, xaml, swapchain, texture };
	struct alignas(64) marker { counter value{}; };
	inline std::array<marker, 8> locations{};
	inline counter join_index{};
	// Independent of the last fatal message. The renderer may have been
	// rebuilt (and the failing worker gone) by the time it is reported.
	inline std::atomic<instant> first_vk_site{};
	inline void at(lane where, unit file, unsigned op, unsigned line) noexcept
	{
		locations[static_cast<unsigned>(where)].value.store((static_cast<unsigned>(file) << 24) |
			((op & 255u) << 16) | (line & 65535u), std::memory_order_relaxed);
	}
	// A single RSX writer publishes the identity of each Vulkan draw.
	// No strings, resources, pointers or guest data enter this snapshot.
	// The reader discards a sample if the writer crosses it. Odd serials
	// denote a partial update. All payload accesses are atomic as well.
	struct draw_context
	{
		unsigned state{}, descriptor_sets{}, cuts{}, vertices{}, binds{}, colors{};
	};
	struct alignas(64) draw_probe
	{
		counter serial{}, kind{}, count{}, ranges{}, sets{}, upload{}, total{}, returned{};
		counter state{}, cuts{}, vertices{}, binds{};
		std::atomic<instant> started{};

		unsigned enter(unsigned op, unsigned line, unsigned shape, unsigned elements, unsigned recorded,
			unsigned changes, unsigned bytes, unsigned draws, instant start = millis(), draw_context context = {}) noexcept
		{
			constexpr auto order = std::memory_order_relaxed;
			const unsigned old = serial.load(order);
			const unsigned next = old + 2u ? old + 2u : 2u;
			serial.store(old + 1u, order);
			std::atomic_thread_fence(std::memory_order_release);
			kind.store(shape, order);
			count.store(elements, order);
			ranges.store(recorded, order);
			sets.store(changes, order);
			upload.store(bytes, order);
			total.store(draws, order);
			state.store(context.state | (context.descriptor_sets << 8) | (context.colors << 16), order);
			cuts.store(context.cuts, order);
			vertices.store(context.vertices, order);
			binds.store(context.binds, order);
			started.store(start, order);
			at(lane::draw, unit::draw, op, line);
			serial.store(next, std::memory_order_release);
			return next / 2u;
		}
		void leave(unsigned sequence) noexcept
		{
			returned.store(sequence, std::memory_order_release);
		}
	};
	inline draw_probe live_call;
	inline void clear_sites() noexcept
	{
		spu_config = 0;
		uwp_fifo::faults.summary = 0;
		for (auto& slot : locations) slot.value.store(0, std::memory_order_relaxed);
		join_index = 0;
		first_vk_site = 0;
		live_call.serial = 0;
		live_call.returned = 0;
	}
	struct site_sample : std::array<std::uint32_t, 39>
	{
		unsigned completed{}; // local only, excluded from the array on the wire
	};
	// Legacy inbox fields 59 and 523 accept only codes 0..4. During
	// gameplay the join index is idle. Preserve it throughout shutdown.
	inline void label_sites(site_sample& sites) noexcept
	{
		const unsigned game = game_code.load(std::memory_order_relaxed);
		sites[32] = game <= 4 ? game : 0;
		if (uwp_impact::tracked(game) && !(sites[16] >> 4) && !sites[17])
		{
			const auto v = uwp_impact::events.read();
			sites[17] = (v & 3) == game - 4 ? v : (uwp_impact::tag | (game - 4));
		}
	}

	inline site_sample last_sites(const site_sample& previous, std::uint32_t rsx_where = 0, instant stamp = millis()) noexcept
	{
		site_sample now{};
		constexpr auto order = std::memory_order_relaxed;
		const unsigned sequence = live_call.serial.load(std::memory_order_acquire);
		for (unsigned i = 0; i < 8; ++i)
		{
			now[i] = locations[i].value.load(std::memory_order_relaxed);
			now[i + 8] = previous[i];
		}
		// If a Vulkan call failed, preserve its first site instead of the
		// previous cache poll. The current eight checkpoints stay live.
		if (const auto site = first_vk_site.load(std::memory_order_acquire))
		{
			now[8 + static_cast<unsigned>(lane::cache)] = static_cast<unsigned>(site);
			if (site >> 32) now[8 + static_cast<unsigned>(lane::transfer)] = static_cast<unsigned>(site >> 32);
		}
		now[16] = exit_status(saver_phase.load(std::memory_order_relaxed));
		now[17] = join_index.load(std::memory_order_relaxed);
		// Only the phase. Never upload the method in the low 16 bits.
		now[18] = (rsx_where >> 16) & 255u;
		now[19] = live_draws.load(order);
		now.completed = live_call.returned.load(std::memory_order_acquire);
		now[25] = (now.completed - previous.completed) & 0x7fffffffu;
		now[27] = previous[26];
		label_sites(now);
		const unsigned op = (now[0] >> 16) & 255u;
		if (!(sequence & 1u) && sequence && sequence / 2u != now.completed && op >= 66 && op <= 73)
		{
			const auto shape = live_call.kind.load(order);
			const auto start = live_call.started.load(order);
			const auto count = live_call.count.load(order), recorded = live_call.ranges.load(order);
			const auto sets = live_call.sets.load(order), bytes = live_call.upload.load(order), draws = live_call.total.load(order);
			const auto state = live_call.state.load(order), cuts = live_call.cuts.load(order);
			const auto vertices = live_call.vertices.load(order), binds = live_call.binds.load(order);
			std::atomic_thread_fence(std::memory_order_acquire);
			if (sequence == live_call.serial.load(order))
			{
				now[20] = shape & 255u;
				now[21] = (shape >> 8) & 255u;
				now[22] = (shape >> 16) & 255u;
				now[23] = count;
				now[24] = recorded;
				now[26] = sequence / 2u;
				const auto age = stamp > start ? stamp - start : 0;
				now[28] = age > UINT32_MAX ? UINT32_MAX : static_cast<unsigned>(age);
				now[29] = sets;
				now[30] = bytes;
				now[31] = draws;
				now[33] = state & 255u;
				now[34] = (state >> 8) & 255u;
				now[35] = cuts;
				now[36] = vertices;
				now[37] = binds;
				now[38] = state >> 16;
			}
		}
		uwp_fifo::faults.annotate(now);
		return now;
	}

	inline bool hold_monitor(bool pause, bool suspend, exit_step step)
	{
		return suspend || (pause && step == exit_step::running);
	}

	struct monitor_state
	{
		bool quitting, hold, exit_changed;
	};

	inline monitor_state monitor_snapshot(const site_sample& current, unsigned previous_exit, bool pause, bool suspend)
	{
		// Decide from the same sample we will persist. A paused game can
		// enter Quit while the memory probe is blocked in WinRT.
		const auto step = static_cast<exit_step>(current[16] >> 4);
		const bool quitting = step != exit_step::running;
		return {quitting, hold_monitor(pause, suspend, step), quitting && previous_exit != (current[16] >> 4)};
	}

	// The per-session rsx_queue_busy flag can outlast the actual retry.
	inline counter event_retries{};
	struct event_retry
	{
		event_retry() { event_retries.fetch_add(1, std::memory_order_relaxed); }
		event_retry(const event_retry&) = delete;
		~event_retry() { event_retries.fetch_sub(1, std::memory_order_relaxed); }
	};
	// For a local repair check only. Never included in a diagnostic report.
	inline std::atomic<std::uint64_t> missing_roots{};
	inline counter spu_cached{}, spu_built{}, spu_queued{}, spu_optimized{};
	inline counter video_packets{}, video_decoded{}, video_output{}, video_errors{};
	inline std::atomic<bool> paused{}, suspended{};

	enum fault : std::uint32_t
	{
		fatal = 1, device_lost = 2, memory_error = 4, ppu = 8, graphics = 16,
		stop_timeout = 32, frame_gap = 64, resumed = 128, heap_error = 256, spu = 512, link_error = 1024,
		rsx_queue_busy = 2048, certificate_abort = 4096, guest_access = 8192
	};

	// Stable VkResult classes for wait/present, including positive
	// timeouts. A timeout alone does not prove a device loss or fatal.
	inline constexpr unsigned vk_class(int result) noexcept
	{
		return result == 2 ? 1 : result == -1 ? 2 : result == -2 ? 3 : result == -4 ? 4 : 5;
	}
	inline void present_error(int result) noexcept
	{
		const unsigned code = vk_class(result);
		if (code == 4) flags.fetch_or(device_lost | graphics, std::memory_order_relaxed);
		else if (code == 2 || code == 3) flags.fetch_or(memory_error | graphics, std::memory_order_relaxed);
		unsigned prior = vk_failure.load(std::memory_order_relaxed);
		while (prior != 4 && (!prior || prior == 1 || prior == 5 || code == 4))
			if (vk_failure.compare_exchange_weak(prior, code, std::memory_order_relaxed)) break;
	}

	// A retryable failure is evidence, never a fatal event by itself.
	// Unit 7 ops 201..205 identify graphics pipeline creation, 209..213
	// other escalated Vulkan calls. Reuse the wait/present result classes.
	inline void renderer_failure(int result, unsigned line, bool pipeline, unsigned state = 0) noexcept
	{
		if (!result) return;
		const unsigned code = vk_class(result);
		const unsigned site = (static_cast<unsigned>(unit::pipeline) << 24) |
			(((pipeline ? 200u : 208u) + code) << 16) | ((line & 65535u) ? (line & 65535u) : 1u);
		instant empty = 0;
		first_vk_site.compare_exchange_strong(empty, (instant{state} << 32) | site, std::memory_order_release, std::memory_order_relaxed);
		flags.fetch_or(graphics, std::memory_order_relaxed);
		present_error(result);
	}

	// No shader identifiers, descriptor addresses, or raw logs. Keep
	// state and site in the same atomic even with multiple compilers.
	inline constexpr unsigned pipeline_state(unsigned primitive, bool restart, unsigned colors,
		unsigned samples, unsigned blend_mask, bool logic, bool depth, bool stencil, bool coverage) noexcept
	{
		const unsigned packed = 0x8000u | (colors & 7u) | (unsigned(restart) << 3) |
			((samples & 15u) << 4) | ((blend_mask & 15u) << 8) | (unsigned(logic) << 12) |
			(unsigned(depth) << 13) | (unsigned(stencil) << 14);
		const unsigned op = 224u + (primitive & 15u) + (coverage ? 16u : 0u);
		return (static_cast<unsigned>(unit::pipeline) << 24) | (op << 16) | packed;
	}

	inline void pipeline_failure(int result, unsigned line, unsigned state = 0) noexcept
	{
		renderer_failure(result, line, true, state);
	}

	// Non-fatal context, accumulated for the current boot. No certificate
	// names, contents, addresses, error strings or game IDs are recorded.
	enum certificate_context : std::uint32_t
	{
		cert_sized = 1u << 14, cert_copied = 1u << 15, cert_empty = 1u << 16, cert_missing = 1u << 17,
		cert_io = 1u << 18, cert_no_buffer = 1u << 19, cert_short = 1u << 20, cert_address = 1u << 21
	};
	constexpr std::uint32_t certificate_mask = 0xffu << 14;
	constexpr std::uint32_t report_mask = 0x7fff'ffffu;

	// The server treats repeated incident IDs as one event. The two send
	// paths must still never race one another to read or delete a slot.
	inline constexpr bool priority_report(std::string_view body) noexcept
	{
		return body.starts_with("3|") || body.starts_with("4|");
	}

	// The exception filter stores a fixed category and its recovery marker
	// before notifying the existing monitor. No wait or allocation here.
	void wake_fatal_monitor() noexcept;

	struct progress
	{
		std::uint32_t pdone{}, ptotal{}, fdone{}, ftotal{}, used_mib{}, limit_mib{};
	};

	// Set once during bootstrap, before any renderer threads exist.
	inline bool redirected_mesa = false;
	bool rejected_guest_strip(long start, long end);
	struct rotated_logs { bool core{}, mesa{}, heap{}; };
	void initialize(std::string local, std::string config, rotated_logs rotated, progress (*probe)());
	void begin(unsigned game = 0);
	void running(unsigned game = 0, unsigned block = 0, unsigned decoder = 0);
	void stop();
	void signal_fatal(std::string_view channel, std::string_view message, std::string_view prefix = {});
	bool paired();
	// Call only after a completed test, outside the render/audio locks.
	bool queue_guest_trace(const std::string& csv);
	// The core log has just been flushed and the game has stopped.
	void queue_exit_log();
	std::string pair(std::string code);
	void disconnect();
	void retry();
	std::string status();
}
