#include "stdafx.h"
#include "uwp_watchdog.h"
#include "uwp_save_routes.h"
#include "uwp_present.h"
#include "uwp_rsx_transfer.h"
#include "uwp_storage.h"
#include "uwp_tls.h"
#include "uwp_trace_upload.h"
#include "uwp_automatic_reports.h"
#include "Emu/RSX/uwp_rsx_sampler.h"
#include "util/logs.hpp"

#include <bcrypt.h>
#include <memoryapi.h>
#include <new>
#include <curl/curl.h>
#include <roapi.h>
#include <chrono>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

LOG_CHANNEL(incident_log, "UWPIncident");

namespace uwp_diagnostics
{
	namespace
	{
		using namespace std::chrono_literals;
		using clock_type = std::chrono::steady_clock;
		constexpr number slots = 8, performance_slots = 12;
		// Separate quotas: neither game exits nor tests evict a queued trace.
		constexpr number trace_slots = 8, log_slots = 16, auto_start = trace_slots + log_slots;
		constexpr number boot_start = auto_start + 16, details = boot_start + 4;
		automatic_reports reports;
		constexpr char endpoint[] = "https://nexia-xbox-diagnostics.yummy-badge-3091.chatgpt.site/api/";
		std::string folder;
		std::mutex queue_mutex;
		std::mutex session_mutex; // boot/stop and durable heartbeat
		std::string token, notice, trace_notice, log_notice, live_log, live_mesa;
		std::atomic<bool> pending_details{true}, retry_details{};
		number detail_cursor{};
		// Only offsets and random correlation IDs are enqueued for extraction.
		// RPCS3.log is append-only within this process, including across games.
		struct log_request
		{
			std::string id;
			u64 start{}, end{};
			bool exit{};
			clock_type::time_point ready{};
			std::optional<u64> mesa_start{};
			u64 mesa_end{};
		};
		std::deque<log_request> log_requests;
		u64 log_begin{}, pairing_epoch{};
		std::optional<u64> driver_begin;
		bool paired_at_boot{}, have_log_begin{};
		std::string active_id; // session_mutex, stable only for this boot
		std::string latest_incident, acknowledged_incident, incident_notice;
		std::atomic<bool> enabled{}, wake{}, active{}, started{};
		counter generation{}, fatal_detail{};
		bool failure_saved{}; // session_mutex
		number cursor{}, perf_cursor{};
		progress (*read_work)() = nullptr;

		// Auto-reset events retain a wake across the gap between polling
		// and waiting. Created once, owned by the lifetime of the workers.
		// If creation fails the original timed poll and uploader take over.
		constinit std::atomic<HANDLE> fatal_signal{};
		static_assert(std::atomic<HANDLE>::is_always_lock_free);
		HANDLE urgent_signal{};
		// The first fatal listener can claim this pre-opened handle once.
		// Never reopen a file, format text or take a queue lock there.
		constinit std::atomic<HANDLE> fatal_file{};
		void disarm_fatal()
		{
			if (const auto handle = fatal_file.exchange(nullptr)) CloseHandle(handle);
			fs::remove_file(folder + "first-fatal.bin");
		}

		void arm_fatal(const std::string& initial)
		{
			disarm_fatal();
			if (!enabled) return;
			const auto file = folder + "first-fatal.bin";
			std::wstring path(file.size() + 1, L'\0');
			if (!MultiByteToWideChar(CP_UTF8, 0, file.c_str(), -1, path.data(), static_cast<int>(path.size()))) return;
			const auto handle = CreateFile2(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS, nullptr);
			if (handle == INVALID_HANDLE_VALUE) return;
			DWORD written{};
			if (WriteFile(handle, initial.data(), static_cast<DWORD>(initial.size()), &written, nullptr) && written == initial.size())
				fatal_file.store(handle);
			else CloseHandle(handle);
		}
		// The poller may itself go to sleep for several seconds before a
		// dashboard exit. Keep a single 40-byte record for paired MK9
		// launches. Mapped writes need no WriteFile/flush on game threads.
		// The ordinary watchdog continues if mapping is unavailable.
		uwp_impact::record* open_impact_locked()
		{
			const auto file = folder + "impact.bin";
			std::wstring path(file.size() + 1, L'\0');
			if (!MultiByteToWideChar(CP_UTF8, 0, file.c_str(), -1, path.data(), static_cast<int>(path.size()))) return nullptr;
			const auto handle = CreateFile2(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS, nullptr);
			if (handle == INVALID_HANDLE_VALUE) return nullptr;
			constexpr auto bytes = sizeof(uwp_impact::record);
			const auto mapping = CreateFileMappingFromApp(handle, nullptr, PAGE_READWRITE, bytes, nullptr);
			CloseHandle(handle);
			if (!mapping) return nullptr;
			auto* view = MapViewOfFileFromApp(mapping, FILE_MAP_WRITE, 0, bytes);
			CloseHandle(mapping);
			if (!view) return nullptr;
			auto* record = ::new (view) uwp_impact::record{};
			std::memcpy(record->id, active_id.data(), sizeof(record->id));
			return record;
		}

		bool close_impact_locked()
		{
			if (auto* view = uwp_impact::events.detach()) UnmapViewOfFile(view);
			const auto file = folder + "impact.bin";
			return !fs::is_file(file) || fs::remove_file(file) || !fs::is_file(file);
		}
		number newest_terminal{}; // queue_mutex

		void wait_or_poll(HANDLE signal, DWORD timeout)
		{
			if (!signal || WaitForSingleObjectEx(signal, timeout, FALSE) == WAIT_FAILED)
				std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
		}

		void wake_terminal()
		{
			if (urgent_signal) SetEvent(urgent_signal);
		}

		std::string random_id()
		{
			unsigned char bytes[16]{};
			if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
			std::string id;
			for (const unsigned char b : bytes)
			{
				constexpr char digits[] = "0123456789abcdef";
				id += digits[b >> 4];
				id += digits[b & 15];
			}
			return id;
		}

		std::string tail(const std::string& path, std::size_t limit, bool allow_larger = false, u64 from = 0)
		{
			fs::file file{path};
			if (!file) return {};
			const auto n = file.size();
			const auto count = tail_bytes(n, from, limit);
			if (!count || (!allow_larger && n - from > limit)) return {};
			if (n > count && file.seek(n - count) != n - count) return {};
			std::string data(static_cast<std::size_t>(count), '\0');
			if (file.read(data.data(), data.size()) != data.size()) return {};
			return data;
		}

		bool save(const std::string& file, const std::string& text)
		{
			const auto temp = file + ".tmp";
			{
				fs::file f{temp, fs::rewrite};
				if (!uwp_storage::write_all(f, text.data(), text.size())) return false;
			}
			return fs::rename(temp, file, true);
		}

		std::string slot(number index)
		{
			return folder + "pending-" + std::to_string(index) + ".txt";
		}

		std::string detail_slot(number index)
		{
			if (index < trace_slots) return folder + "pending-trace-" + std::to_string(index) + ".txt";
			if (index < auto_start) return folder + "pending-log-" + std::to_string(index - trace_slots) + ".txt";
			if (index < boot_start) return folder + "pending-gap-" + std::to_string(index - auto_start) + ".txt";
			return folder + "pending-boot-" + std::to_string(index - boot_start) + ".txt";
		}

		bool clear_bookmark()
		{
			bool clean = true;
			for (const auto* name : {"active-log.txt", "active-log.txt.tmp"})
			{
				const auto file = folder + name;
				if (fs::is_file(file) && !fs::remove_file(file) && fs::is_file(file)) clean = false;
			}
			return clean;
		}

		bool clear_details_locked()
		{
			++pairing_epoch;
			paired_at_boot = have_log_begin = false;
			driver_begin.reset();
			log_requests.clear();
			pending_details = false;
			trace_notice.clear();
			log_notice.clear();
			bool clean = clear_bookmark();
			if (!close_impact_locked()) clean = false;
			for (number i = 0; i < details; ++i)
			{
				const auto path = detail_slot(i);
				for (const auto& file : {path, path + ".tmp"})
					if (fs::is_file(file) && !fs::remove_file(file) && fs::is_file(file)) clean = false;
			}
			return clean;
		}

		bool save_detail_locked(const std::string& body, bool log)
		{
			auto& status = log ? log_notice : trace_notice;
			for (number i = log ? trace_slots : 0; i < (log ? auto_start : trace_slots); ++i)
			{
				const auto path = detail_slot(i);
				if (fs::is_file(path)) continue;
				if (body.empty() || !save(path, body))
				{
					status = log ? "Could not queue log counters." : "Could not queue the trace.";
					return false;
				}
				status = log ? "Log counters queued." : "Trace queued.";
				pending_details = true;
				return true;
			}
			status = log ? "Log queue full. Game log stays local." : "Trace queue full. Latest CSV stays local.";
			return false;
		}

		// Called under session_mutex only on a snapshot or a completed
		// startup. Upload, retry and deletion use the existing private queue.
		bool save_automatic(uwp_trace_upload::format kind, const std::string& csv)
		{
			if (csv.empty() || !enabled || active_id.empty()) return false;
			const bool boot = kind == uwp_trace_upload::format::boot_v1;
			const auto body = uwp_trace_upload::encode(boot ? active_id : random_id(), RPCS3_XBOX_VERSION, csv, kind);
			if (body.empty()) return false;
			std::lock_guard lock(queue_mutex);
			if (!enabled || !paired_at_boot) return false;
			for (number i = boot ? boot_start : auto_start; i < (boot ? details : boot_start); ++i)
			{
				const auto path = detail_slot(i);
				if (fs::is_file(path)) continue;
				if (!save(path, body))
				{
					log_notice = "Could not queue automatic counters.";
					return false;
				}
				pending_details = true;
				return true;
			}
			log_notice = "Automatic counter queue full.";
			return false;
		}

		void startup_snapshot()
		{
			if (reports.published || !enabled) return;
			const auto row = reports.startup(uwp_spu::read_startup_report());
			if (!row.empty()) reports.published = save_automatic(uwp_trace_upload::format::boot_v1, row);
		}

		// Both open logs can continue growing after the queue lock is
		// released. Never extend a sealed range, even on an exit capture.
		u64 driver_position(const std::string& path)
		{
			if (!path.empty())
				if (fs::file file{path}) return file.size();
			return 0;
		}

		std::string driver_tail(const log_request& job, const std::string& path, u64 limit = 64 * 1024)
		{
			if (!job.mesa_start || job.mesa_end <= *job.mesa_start || path.empty()) return {};
			fs::file file{path};
			if (!file || file.size() < job.mesa_end) return {};
			const auto count = std::min<u64>(job.mesa_end - *job.mesa_start, limit);
			const auto from = job.mesa_end - count;
			std::string text(static_cast<std::size_t>(count), '\0');
			if (file.seek(from) != from || file.read(text.data(), count) != count) return {};
			if (from > *job.mesa_start)
			{
				const auto end = text.find('\n');
				if (end == text.npos) return {};
				text.erase(0, end + 1);
			}
			return text;
		}

		// Monitor thread only, with session_mutex held. Do this once
		// after the first failed Vulkan call, with a last chance at a
		// fatal report. Never scan before this game's pairing bookmark.
		number driver_error(number& evidence)
		{
			log_request job{};
			{
				std::lock_guard lock(queue_mutex);
				if (!enabled || !paired_at_boot || !driver_begin) return 0;
				job.mesa_start = driver_begin;
			}
			job.mesa_end = driver_position(live_mesa);
			return uwp_log_upload::first_driver_error(driver_tail(job, live_mesa, 256 * 1024), &evidence);
		}

		// Extract counters from at most the final 4 MiB of this session's log.
		// Never open a saved game log belonging to an earlier pairing.
		std::string log_payload(const log_request& job, const std::string& path, std::string_view version,
			const std::string& driver_path, terminal_evidence* recovered = nullptr)
		{
			constexpr u64 limit = 4 * 1024 * 1024;
			if (job.end <= job.start) return {};
			fs::file file{path};
			if (!file || job.end > file.size()) return {};
			const auto count = std::min(job.end - job.start, limit);
			std::string raw(static_cast<std::size_t>(count), '\0');
			if (file.seek(job.end - count) != job.end - count || file.read(raw.data(), count) != count) return {};
			std::string_view lines = raw;
			if (job.end - count > job.start)
			{
				const auto end = lines.find('\n');
				if (end == lines.npos) return {};
				lines.remove_prefix(end + 1);
			}
			// No general text, paths, IDs, addresses or chat reach the queue.
			if (recovered)
			{
				// The rotated log spans games. Reuse the verified slice for
				// both the first fatal and the bounded error classification.
				if (lines.find("UWPIncident: Session ") != lines.npos) return {};
				*recovered = session_faults(lines);
			}
			const auto csv = uwp_log_upload::csv(lines, job.exit, driver_tail(job, driver_path));
			return uwp_trace_upload::encode(job.id, version, csv, uwp_trace_upload::format::log_v1);
		}

		void request_log_locked(const std::string& id, bool exit)
		{
			if (!enabled || !paired_at_boot) return;
			if (!have_log_begin || !uwp_trace_upload::valid_id(id) || log_requests.size() >= log_slots)
			{
				log_notice = "Game log counters unavailable for this capture.";
				return;
			}
			// Let the normal log writer drain without forcing a gameplay disk sync.
			// Exit follows sync_all, so earlier captures may be sealed immediately.
			log_request job{id, log_begin, 0, exit, clock_type::now() + (exit ? 0ms : 100ms)};
			job.mesa_start = driver_begin;
			if (exit) log_requests.push_front(std::move(job));
			else log_requests.push_back(std::move(job));
		}

		// Read from an open handle. Directory metadata may lag an open
		// writer, in particular on Xbox before RPCS3.log is closed.
		bool log_position(u64& end)
		{
			fs::file file{live_log};
			if (!file) return false;
			end = file.size();
			return true;
		}

		// Seal any captures before a title switch. An unreadable range is
		// discarded instead of falling through to another game's data.
		void seal_logs_locked()
		{
			u64 end{};
			if (!log_position(end) || !end)
			{
				std::erase_if(log_requests, [](const auto& job) { return !job.end; });
				log_notice = "Game log inaccessible.";
				return;
			}
			const auto mesa_end = driver_begin ? driver_position(live_mesa) : 0;
			for (auto& job : log_requests)
			{
				if (job.end) continue;
				job.end = end;
				job.mesa_end = mesa_end;
			}
		}

		// Called only on the diagnostics monitor, independent of HTTP retries
		// and outside the session, frame, audio and queue locks during parsing.
		void capture_log()
		{
			log_request job;
			u64 epoch{};
			{
				std::unique_lock lock(queue_mutex, std::try_to_lock);
				if (!lock || !enabled || suspended || log_requests.empty() || clock_type::now() < log_requests.front().ready) return;
				job = std::move(log_requests.front());
				log_requests.pop_front();
				epoch = pairing_epoch;
				if (!job.end)
				{
					log_position(job.end);
					if (job.mesa_start) job.mesa_end = driver_position(live_mesa);
				}
			}
			const auto body = log_payload(job, live_log, RPCS3_XBOX_VERSION, live_mesa);
			std::lock_guard lock(queue_mutex);
			if (enabled && epoch == pairing_epoch) save_detail_locked(body, true);
		}

		// The last server acknowledgement is independent of routine gameplay
		// traffic. It is restored after an app restart; no token is displayed.
		void refresh_incident_notice_locked()
		{
			incident_notice.clear();
			const auto version = incident_version(latest_incident);
			if (version.empty()) return;
			if (latest_incident == acknowledged_incident)
				incident_notice = "Latest incident acknowledged by private inbox (v" + std::string(version) + ").";
			else
				incident_notice = "Latest incident saved locally (v" + std::string(version) + "); delivery not yet confirmed.";
		}

		// Do not let routine gameplay samples evict failures during an outage.
		// Only consoles already paired to the owner's inbox collect these.
		bool discard_gameplay_locked()
		{
			uwp_gameplay::reports.clear();
			acknowledged_incident.clear();
			fs::remove_file(folder + "last-incident-ack.txt");
			refresh_incident_notice_locked();
			fs::remove_file(folder + "active-gameplay.txt");
			for (number i = slots; i < slots + performance_slots; ++i)
				if (fs::is_file(slot(i))) fs::remove_file(slot(i));
			return clear_details_locked();
		}

		// Caller holds queue_mutex. Performance summaries never displace
		// the separate crash queue.
		bool save_gameplay_locked(const std::string& body)
		{
			if (!valid(body) || body.front() != '7') return false;
			for (number i = 0; i < performance_slots; ++i)
			{
				const auto index = (perf_cursor + i) % performance_slots;
				const auto path = slot(slots + index);
				if (tail(path, 4096) == body) return true;
				if (!fs::is_file(path)) { perf_cursor = index; break; }
			}
			if (!save(slot(slots + perf_cursor), body))
			{
				notice = "Could not save gameplay counters. Check local storage.";
				return false;
			}
			perf_cursor = (perf_cursor + 1) % performance_slots;
			notice = "Gameplay summary queued.";
			wake = true;
			return true;
		}

		// No logging on the mixer, callback or present thread. Keep the
		// detailed intervals local. Only the existing numeric report goes
		// to the inbox, through the normal paired reporting path.
		void log_audio(const uwp_audio_observations::timeline& a, const uwp_gameplay::row& row)
		{
			const auto& w = a.writer;
			const auto& d = a.device;
			incident_log.always()("Audio timing v1 end_ms=%u window_ms=%u frames=%u intervals=%u slow=%u io=%u gfx=%u sync=%u "
				"first_source_ms=%u first_submit_ms=%u first_output_ms=%u lost=%u all=%u late=%u pending=%u wrap=%u pressure=%u "
				"failed_hold=%u next=%u eight=%u return_us=%u submits=%u late_calls=%u interval_us=%u callback_us=%u queue_start_us=%u rejected=%u",
				row[257], row[0], a.frames, a.count, a.slow, a.with_io, a.with_gfx, a.with_sync,
				a.first_source_ms, a.first_submit_ms, a.first_output_ms, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9],
				d[0], d[1], d[2], d[3], d[4], d[5]);
			a.visit([](const uwp_audio_observations::incident& e)
			{
				incident_log.always()("Audio interval v1 at_ms=%u frame=%u us=%u previous_us=%u flags=%u empty=%u partial=%u inserted=%u "
					"mixed=%u primary=%u other=%u lost=%u wake_us=%u hold_us=%u recovered=%u next=%u eight=%u return_us=%u wrap=%u "
					"blocked=%u mix_wait_us=%u vblank_us=%u demand_us=%u short_us=%u quiet_us=%u submits=%u late_calls=%u "
					"interval_us=%u callback_us=%u queue_start_us=%u queue_avg_us=%u queue_samples=%u gap_loops=%u media=%u "
					"pcm_taken=%u pcm_empty=%u pcm_errors=%u pictures=%u sync_us=%u read_us=%u skipped=%u shaders=%u spu=%u texture_us=%u",
					e.at_ms, e.frame, e.frame_us, e.previous_us, e.flags, e.empty, e.partial, e.injected,
					e.mixed, e.primary, e.other, e.entry_count, e.wake_us, e.hold_us, e.recovered, e.next_index, e.gap_returns, e.peak_return_us, e.wraps,
					e.blocked, e.mix_wait_us, e.vblank_us, e.demand_us, e.shortage_us, e.quiet_us, e.submissions, e.late_calls,
					e.callback_interval_us, e.callback_us, e.start_us, e.queue_us, e.queue_samples, e.loop_count, e.media_ticks,
					e.pcm_taken, e.pcm_empty, e.pcm_errors, e.pictures, e.sync_us, e.read_us, e.skipped, e.queued_shaders, e.active_spu, e.texture_us);
			});
		}

		// Caller holds queue_mutex. The last window must reach the disk
		// queue before a clean exit clears its checkpoint.
		void queue_gameplay_locked(progress memory)
		{
			if (!enabled) return;
			number context = 0;
			uwp_audio_observations::timeline audio{};
			auto pending = uwp_gameplay::reports.take(&context, &audio);
			if (!pending) return;
			(*pending)[7] = memory.used_mib;
			(*pending)[8] = memory.limit_mib;
			if (save_gameplay_locked(encode_gameplay(random_id(), RPCS3_XBOX_VERSION, *pending, context)))
				fs::remove_file(folder + "active-gameplay.txt");
			log_audio(audio, *pending);
			const auto& r = *pending;
			using layout = uwp_window_detail::totals;
			if (layout::has20(r[220]))
			{
				incident_log.always()("Window v20 end_ms=%u type=%u waits=%u successor=%u indexed=%u overlay=%u "
					"renderer=%u/%u/%u/%u transfer_ms=%u misses=%u", r[257], (r[220] & layout::type18) >> 20,
					r[266], r[268], r[270], r[272], r[274], r[276], r[280], r[282], r[311], r[313]);
			}
			if ((r[220] & (layout::detail18 | layout::detail19)) == (layout::detail18 | layout::detail19))
			{
				incident_log.always()("Window v19 end_ms=%u type=%u ring=%u lead=%u streams=%u uploads=%u renderer=%u/%u/%u/%u "
					"calls=%u driver_ms=%u lanes=%u progress=%u max_us=%u coalesced=%u",
					r[257], (r[220] & layout::type18) >> 20, r[109], r[111], r[129], r[131], r[133], r[137], r[141], r[143],
					r[145], r[147], r[149], r[151], r[153], r[155]);
			}
			if (r[220] & layout::detail18)
			{
				incident_log.always()("Window v18 end_ms=%u type=%u mixer=%u reserve=%u disk_overlap=%u disk_peak=%u slots=%u "
					"draw_layout=%u samplers=%u renderer=%u/%u/%u/%u error_peak=%u storage=%u graphics=%u other=%u/%u",
					r[257], (r[220] & layout::type18) >> 20, r[113], r[117], r[119], r[121], r[123],
					r[171], r[173], r[175], r[177], r[179], r[181], r[127], r[183], r[185], r[187], r[189]);
			}
			if (r[220] == uwp_window_detail::totals::tag)
			{
				incident_log.always()("Timing detail v1 end_ms=%u guest=%u/%u/%u/%u cube=%u/%u/%u/%u source=%u/%u/%u/%u mixer=%u/%u/%u/%u query=%u/%u/%u/%u/%u/%u",
					r[257], r[190], r[191], r[192], r[193], r[194], r[195], r[196], r[197],
					r[198], r[199], r[200], r[201], r[202], r[203], r[204], r[205],
					r[206], r[207], r[208], r[209], r[210], r[211]);
			}
		}

		void queue_gameplay(progress memory)
		{
			std::unique_lock guard(queue_mutex, std::try_to_lock);
			if (guard) queue_gameplay_locked(memory);
		}

		bool checkpoint_gameplay(progress memory, bool failure, bool urgent = false)
		{
			std::unique_lock guard(queue_mutex, std::defer_lock);
			if (failure || urgent) guard.lock();
			else if (!guard.try_lock()) return false;
			if (!enabled) return false;
			const auto path = folder + "active-gameplay.txt";
			number context = 0;
			if (auto pending = uwp_gameplay::reports.checkpoint(&context, true))
			{
				(*pending)[7] = memory.used_mib;
				(*pending)[8] = memory.limit_mib;
				const auto body = encode_gameplay(random_id(), RPCS3_XBOX_VERSION, *pending, context);
				if (valid(body) && !save(path, body) && !failure) return false;
			}
			if (failure && save_gameplay_locked(tail(path, 4096))) fs::remove_file(path);
			return true;
		}

		bool enqueue(const std::string& body)
		{
			if (!valid(body)) return false;
			std::lock_guard lock(queue_mutex);
			for (number i = 0; i < slots; ++i)
			{
				const auto path = slot((cursor + i) % slots);
				if (!fs::is_file(path)) { cursor = (cursor + i) % slots; break; }
				if (tail(path, 4096) == body) return true;
			}
			if (!save(slot(cursor), body))
			{
				notice = "Could not save a report. Check local storage.";
				return false;
			}
			if (priority_report(body)) newest_terminal = cursor;
			cursor = (cursor + 1) % slots;
			save(folder + "last.txt", body);
			if (!incident_version(body).empty())
			{
				latest_incident = body;
				save(folder + "last-incident.txt", body);
				refresh_incident_notice_locked();
			}
			notice = enabled ? "Report queued." : "Report saved on this Xbox.";
			wake = true;
			if (priority_report(body)) wake_terminal();
			return true;
		}

		// Startup only, before any threads are started. Consent is recorded
		// at game boot and revoked on disconnect, pairing change or normal
		// exit. Never scan RPCS3.game.log for a detailed capture.
		void recover_counters(const std::string& config, bool rotated, std::string_view checkpoint,
			terminal_evidence& evidence, std::optional<std::uint64_t>& mesa_begin, const std::string& driver_path)
		{
			const auto bookmark = tail(folder + "active-log.txt", 80);
			if (!clear_bookmark() || !enabled) return;
			const auto offset = recovery_offset(checkpoint, bookmark, &mesa_begin);
			if (!offset || !rotated || config.empty()) return;
			const std::string id(checkpoint.substr(2, 32));
			const auto path = config + "RPCS3.prev.log";
			fs::file previous{path};
			if (!previous || previous.size() <= *offset) return;
			const u64 end = previous.size();
			// The logger can be behind the append position at begin(). Only
			// accept a complete session stamp within a bounded lookahead.
			std::string prefix(static_cast<std::size_t>(std::min<u64>(end - *offset, 256 * 1024)), '\0');
			if (previous.seek(*offset) != *offset || previous.read(prefix.data(), prefix.size()) != prefix.size()) return;
			const auto start = session_log_start(prefix, id);
			if (!start) return;
			log_request job{id, *offset + *start, end, true};
			job.mesa_start = mesa_begin;
			if (mesa_begin) job.mesa_end = driver_position(driver_path);
			const auto body = log_payload(job, path, incident_version(checkpoint), driver_path, &evidence);
			if (!body.empty()) save_detail_locked(body, true);
		}

		// Read only bounded tails, converting recognized phrases into fixed counters. No strings from
		// the old log, even a fault message, are retained. Older versions did not have a watchdog.
		void recover(const std::string& local, const std::string& config, rotated_logs rotated)
		{
			const auto marker = folder + "active.txt";
			auto checkpoint = tail(marker, 4096);
			const auto guard = rotated.heap ? tail(local + "heap_guard.prev.log", 4096, true) : std::string{};
			const auto signal = enabled ? recover_signal(checkpoint, tail(folder + "first-fatal.bin", 4106),
				read_native_fault(guard)) : terminal_evidence{};
			terminal_evidence evidence{};
			std::optional<std::uint64_t> mesa_begin;
			const auto driver_path = rotated.mesa ? local + "mesa.prev.log" : std::string{};
			if (enabled) recover_impact(checkpoint, tail(folder + "impact.bin", sizeof(uwp_impact::record)));
			recover_counters(config, rotated.core, checkpoint, evidence, mesa_begin, driver_path);
			if (valid(checkpoint) && checkpoint.front() == '4')
			{
				// Preserve the last live sample even if the console terminated us without a callback.
				// Older Xbox builds did not bookmark Mesa. Keep the previous
				// bounded driver check in that case, independently of core.
				const number extra = recovered_faults({},
					rotated.mesa ? tail(driver_path, 64 * 1024, true, mesa_begin.value_or(0)) : std::string{},
					guard);
				// If the OS stopped us after the failure slot was committed
				// but before its companion log was sealed, never let a weaker
				// interruption claim the same ID before the actual fatal.
				const bool committed = valid(latest_incident) && latest_incident.front() == '3' &&
					latest_incident.compare(2, 32, checkpoint, 2, 32) == 0;
				const auto bits = signal.bits | (evidence.bits & ((signal.bits & signature_mask) ? ~signature_mask : ~0u));
				const bool incident_saved = committed || enqueue(with_faults(checkpoint, extra | bits,
					read_native_fault(guard), evidence.spu_bits | signal.spu_bits));
				if (incident_saved)
				{
					disarm_fatal();
					close_impact_locked();
				}
				bool gameplay_saved = true;
				{
					std::lock_guard lock(queue_mutex);
					const auto path = folder + "active-gameplay.txt";
					const auto body = tail(path, 4096);
					if (enabled && valid(body) && body.front() == '7')
						gameplay_saved = save_gameplay_locked(body);
					if (gameplay_saved) fs::remove_file(path);
				}
				if (incident_saved && gameplay_saved) fs::remove_file(marker);
			}
			else fs::remove_file(folder + "active-gameplay.txt");
			const auto seen = folder + "initialized";
			if (fs::is_file(seen)) return;
			const auto log = tail(config + "RPCS3.game.log", 512 * 1024, true);
			if (!log.empty() && checkpoint.empty())
			{
				detector d;
				number bits = classify(log);
				if (log.find("·F ") != log.npos || log.find("F {") != log.npos) bits |= fatal;
				if (rotated.heap)
					bits |= recovered_faults({}, {}, tail(local + "heap_guard.prev.log", 4096, true));
				// This is a hint from an earlier build. Do not call it a confirmed crash or
				// combine a menu-only run's memory readings with the saved game's log.
				if (bits && !enqueue(encode(event::previous, random_id(), "0.0.0.0", bits, 0, d))) return;
			}
			save(seen, "1");
		}

		std::size_t receive(char* data, std::size_t size, std::size_t count, void* user)
		{
			auto& response = *static_cast<std::string*>(user);
			if (!size || count > (256 - response.size()) / size) return 0;
			response.append(data, size * count);
			return size * count;
		}

		long post(const char* method, const std::string& body, const std::string& key, std::string& response)
		{
			CURL* curl = curl_easy_init();
			if (!curl) return 0;
			const auto url = std::string(endpoint) + method;
			const auto roots = uwp_tls::roots();
			curl_blob pem{const_cast<char*>(roots.data()), roots.size(), CURL_BLOB_NOCOPY};
			curl_slist* headers = curl_slist_append(nullptr, "Content-Type: text/plain");
			if (!key.empty()) headers = curl_slist_append(headers, ("X-Nexia-Token: " + key).c_str());
			curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
			curl_easy_setopt(curl, CURLOPT_USERAGENT, "NexiaXboxDiagnostics/1");
			curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &pem);
			curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
			curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
			curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
			curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
			curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
			curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive);
			curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
			long http = 0;
			if (curl_easy_perform(curl) == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
			curl_slist_free_all(headers);
			curl_easy_cleanup(curl);
			return http;
		}

		void pairing_expired_locked()
		{
			enabled = false;
			discard_gameplay_locked();
			token.clear();
			fs::remove_file(folder + "pairing");
			notice = "Pairing expired. Pair again to share saved reports.";
		}

		// Only upload to the same private paired origin. An old server must
		// acknowledge the exact capability before it receives any payload.
		void upload_detail(clock_type::time_point& next)
		{
			if (retry_details.exchange(false)) next = clock_type::now();
			if (!pending_details || uwp_guest_trace::active() || clock_type::now() < next) return;
			std::string key, body, path;
			uwp_trace_upload::format kind{};
			{
				std::lock_guard lock(queue_mutex);
				if (!enabled || suspended) return;
				for (number i = 0; i < details; ++i)
				{
					const number index = (detail_cursor + i) % details;
					const auto candidate = detail_slot(index);
					if (!fs::is_file(candidate)) continue;
					body = tail(candidate, uwp_trace_upload::max_bytes);
					using format = uwp_trace_upload::format;
					if (!uwp_trace_upload::valid(body, &kind) ||
						(index >= trace_slots && index < auto_start) != (kind == format::log_v1) ||
						(index >= auto_start && index < boot_start) != (kind == format::gap_v1) ||
						(index >= boot_start) != (kind == format::boot_v1))
					{
						(index >= trace_slots ? log_notice : trace_notice) = "Invalid report retained locally.";
						continue;
					}
					// Rotate on failure as well, so one rejected item cannot block others.
					detail_cursor = (index + 1) % details;
					path = candidate;
					break;
				}
				if (path.empty())
				{
					pending_details = false;
					return;
				}
				key = token;
			}
			const bool log = kind == uwp_trace_upload::format::log_v1 || uwp_trace_upload::automatic(kind);
			std::string response;
			const long capability = post("trace", std::string(uwp_trace_upload::probe(kind)), key, response);
			{
				std::lock_guard lock(queue_mutex);
				if (!enabled || suspended || token != key) return;
				if (capability == 401) return pairing_expired_locked();
				if (capability != 200 || response != "ready")
				{
					(log ? log_notice : trace_notice) = "Private inbox unavailable. Retry queued.";
					next = clock_type::now() + 1min;
					return;
				}
			}
			response.clear();
			const long http = post("trace", body, key, response);
			std::lock_guard lock(queue_mutex);
			if (token != key) return;
			if (http == 401) return pairing_expired_locked();
			auto& status = log ? log_notice : trace_notice;
			if (http == 200 && response == "saved")
			{
				if (tail(path, uwp_trace_upload::max_bytes) == body) fs::remove_file(path);
				status = log ? "Counters delivered." : "Trace delivered.";
				next = clock_type::now() + 1s;
			}
			else
			{
				status = log ? "Counters pending." : "Trace pending.";
				next = clock_type::now() + 1min;
			}
		}

		// Separate HTTP lanes keep a first fatal report out of the normal
		// retry interval and out of any in-flight 15 s trace transaction.
		// Never hold a lock during HTTP, and recheck the pairing and slot
		// after a request in case a user disconnected or the ring wrapped.
		void deliver_reports(bool urgent)
		{
			number first{};
			{
				std::lock_guard lock(queue_mutex);
				if (!enabled || suspended) return;
				if (urgent) first = newest_terminal;
			}
			for (number n = 0; n < (urgent ? slots : slots + performance_slots); ++n)
			{
				const number i = urgent ? (first + slots - n) % slots : n;
				std::string key, body;
				{
					std::lock_guard lock(queue_mutex);
					if (!enabled || suspended) return;
					body = tail(slot(i), 4096);
					if (!valid(body) || (urgent_signal && priority_report(body) != urgent)) continue;
					key = token;
				}
				std::string response;
				const long http = post("report", body, key, response);
				std::lock_guard lock(queue_mutex);
				if (token != key || !enabled) return;
				if (http == 200 && response == "saved")
				{
					if (tail(slot(i), 4096) == body) fs::remove_file(slot(i));
					if (body == latest_incident && !incident_version(body).empty())
					{
						acknowledged_incident = body;
						save(folder + "last-incident-ack.txt", body);
						refresh_incident_notice_locked();
					}
					notice = "Last report delivered.";
					continue;
				}
				if (http == 401) pairing_expired_locked();
				else notice = "Delivery pending. Retrying automatically.";
				return;
			}
		}

		[[noreturn]] void terminal_uploader()
		{
			// Also retry persisted failures at startup, including a launch
			// terminated between committing a report and receiving the ACK.
			for (;;)
			{
				deliver_reports(true);
				wait_or_poll(urgent_signal, suspended ? 1000u : 60000u);
			}
		}

		[[noreturn]] void uploader()
		{
			auto next = clock_type::now();
			auto next_trace = clock_type::now();
			for (;;)
			{
				std::this_thread::sleep_for(1s);
				if (!enabled || suspended) continue;
				if (wake.exchange(false) || clock_type::now() >= next)
				{
					next = clock_type::now() + 1min;
					deliver_reports(false);
				}
				upload_detail(next_trace);
			}
		}

		observation observe(number frame_base, number compile_base, number link_base, const progress* prior = nullptr)
		{
			// The memory probe can enter WinRT. Sample all the live atomics
			// afterwards so a delayed probe cannot mix old and new activity.
			// A fatal wake must not block on another call into WinRT. Use
			// the previous poll's memory and work totals for this session.
			const auto memory = prior ? *prior : read_work();
			observation current{frames - frame_base, main_loop, ui, presents, compiled - compile_base, linked - link_base,
				waiting, compiling, rsx_pending.exchange(0), memory, spu_cached, spu_built, spu_queued, spu_optimized,
				video_packets, video_decoded, video_output, video_errors, uwp_rsx::active_waits(),
				saver_phase.load(std::memory_order_relaxed) & 15u, event_retries.load(std::memory_order_relaxed) != 0};
			current.stamps = {0, frame_beat.read(), main_beat.read(), overlay_beat.read(), present_beat.read(), shell_beat.read()};
			current.transitions = lifecycle.load(std::memory_order_acquire);
			current.fence = fence_waits.load(std::memory_order_relaxed) != 0;
			current.flush = flush_waits.load(std::memory_order_relaxed) != 0;
			current.fault = native_fault(native_failure.load(std::memory_order_relaxed));
			current.spu_detail = fatal_detail.load();
			return current;
		}

		[[noreturn]] void monitor()
		{
			RoInitialize(RO_INIT_MULTITHREADED);
			const auto signal = fatal_signal.load(std::memory_order_acquire);
			const auto marker = folder + "active.txt";
			number seen = 0, base = 0, built = 0, loaded = 0, last_write = 0, last_gameplay = 0;
			bool tracking = false, held = false;
			poll_activity baseline{};
			uwp_audio_observations::gap_sample audio_base{};
			site_sample sites{};
			auto start = clock_type::now();
			detector d;
			bool checked_driver = false;
			number driver_result = 0, driver_evidence = 0;
			poll_timer timer;
			while (true)
			{
				timer.mark(poll_stage::other);
				wait_or_poll(signal, 500);
				timer.mark(poll_stage::sleep);
				if (enabled && !suspended && ((d.failed && seen == generation) ||
					(!(flags.load() & fatal) && !native_failure.load()))) capture_log();
				timer.mark(poll_stage::log);
				std::unique_lock session_guard(session_mutex);
				timer.mark(poll_stage::session);
				const number session = generation;
				if (active && native_failure.load(std::memory_order_relaxed)) flags.fetch_or(fatal);
				const bool crash = (flags.load() & fatal) != 0;
				if (enabled && !crash) queue_gameplay(d.last.work);
				timer.mark(poll_stage::gameplay);
				if (!active && !crash)
				{
					if (tracking) fs::remove_file(marker);
					tracking = false;
					continue;
				}
				const bool first = session != seen;
				if (first)
				{
					seen = session;
					checked_driver = false;
					driver_result = driver_evidence = 0;
					tracking = true;
					start = clock_type::now();
					base = frames;
					built = compiled;
					loaded = linked;
					last_write = last_gameplay = 0;
					held = false;
					d = crash ? detector{} : detector(observe(base, built, loaded));
				}
				if (!tracking || d.failed) continue;
				const auto previous_exit = first ? 0u : sites[16] >> 4;
				auto current = observe(base, built, loaded, crash ? &d.last.work : nullptr);
				// A fatal wake skips the memory probe but still needs a fresh phase.
				sites = last_sites(first ? site_sample{} : sites, rsx::g_uwp_rsx_where.observe());
				if (crash && enabled) lbp2_read.annotate(sites);
				const auto [quitting, hold, exit_changed] = monitor_snapshot(sites, previous_exit, paused, suspended);
				const auto trace = enabled ? &sites : nullptr;
				if (trace && work_sample::needed(sites, quitting, hold, crash))
				{
					constexpr auto order = std::memory_order_relaxed;
					const auto stamp = millis();
					const work_sample work{spu_config.load(order), uwp_spu::live_pending.load(order),
						uwp_spu::live_active.load(order), uwp_present::pending_readbacks.load(order),
						event_retries.load(order), uwp_spu::live_stall_deferred.load(order),
						uwp_work::graphics.snapshot(stamp), render_beat.read(), uwp_work::memory_waiters.load(order)};
					work.annotate(sites, stamp);
				}
				if (trace && quitting && (sites[16] >> 4) >= static_cast<number>(exit_step::objects))
					uwp_quit_progress::annotate(sites, uwp_teardown::read(), uwp_quit_progress::read());
				// Keep a real device-removal reason authoritative. A prior
				// PSO rejection need not explain an unrelated later fatal.
				const number device_result = gpu_error.load();
				const bool fight_loss = crash && uwp_impact::tagged(sites[17]) &&
					(device_result == 0x887a0005u || device_result == 0x887a0007u);
				if (trace && (!device_result || fight_loss) && !driver_result &&
					((!checked_driver && first_vk_site.load()) || (crash && (flags.load() & graphics))))
				{
					checked_driver = true;
					driver_result = driver_error(driver_evidence);
				}
				if (trace && driver_evidence && !sites[13]) sites[13] = driver_evidence;
				if (trace && fight_loss && !sites[13]) sites[13] = work_sample::driver_site(driver_result);
				const number latest_device_result = gpu_error.load();
				const number incident_gpu = latest_device_result ? latest_device_result : driver_result;
				timer.mark(poll_stage::probe);
				current.finish_poll(timer, first || hold || held);
				const auto elapsed = static_cast<number>(std::chrono::duration_cast<std::chrono::seconds>(timer.cursor - start).count());
				if (!hold && enabled && !crash) uwp_gameplay::reports.sample_memory(current.work.used_mib);
				const bool transition = d.last.transitions != current.transitions;
				const bool video_started = !d.last.packets && current.packets;
				const bool error_seen = d.last.errors != current.errors;
				const auto kind = d.tick(elapsed, current, hold || held, crash);
				// Quit may hang before the periodic uploader gets another turn.
				if (exit_changed && !hold && !crash && enabled)
				{
					const auto body = encode(event::interrupted, active_id, RPCS3_XBOX_VERSION, flags, incident_gpu, d, trace);
					if (valid(body) && save(marker, body)) last_write = elapsed;
				}
				const bool late = current.poll_seconds >= 2 && !transition && !first && !hold && !held;
				if (enabled && !hold)
				{
					const auto sampled = poll_activity::read(current);
					if (late)
					{
						// Save before optional reporting or log work. The process
						// may get just this one poll after a long scheduling gap.
						if (!crash)
						{
							const auto body = encode(event::interrupted, active_id, RPCS3_XBOX_VERSION, flags, incident_gpu, d, trace);
							if (valid(body) && save(marker, body)) last_write = elapsed;
						}
						uwp_gameplay::reports.monitor_gap(sampled.difference(baseline, current.stamps));
						if (!crash && checkpoint_gameplay(current.work, false, true)) last_gameplay = elapsed;
					}
					baseline = sampled;
				}
				else baseline = {};
				if (enabled && active && !crash)
				{
					startup_snapshot();
					// A confirmed Quit can itself stall while the emulator is
					// paused. Continue sampling that transition, never suspension.
					const auto prior = reports.w.start;
					const auto row = reports.tick(current, base + current.frame - reports.frame_base,
						suspended || ((hold || held) && !quitting), flags.load());
					if (!row.empty())
					{
						const auto now = uwp_audio_observations::gap_sample::read();
						const auto a = now.since(audio_base);
						audio_base = now;
						save_automatic(uwp_trace_upload::format::gap_v1, row);
						incident_log.always()("Audio frame gap v1 episode=%u interval_ms=%u requests=%u demand_us=%u short_us=%u "
							"quiet_us=%u mixed=%u empty=%u partial=%u primary=%u other=%u inserted=%u full=%u late=%u pcm=%u rejected=%u",
							reports.episode, uwp_audio_observations::change(reports.w.start, prior), a.requests,
							static_cast<number>(a.demand), static_cast<number>(a.missing), a.quiet, a.mixed, a.empty,
							a.partial, a.primary, a.other, a.inserted, a.full, a.late, a.pcm, a.failed);
					}
					else if (first || reports.w.start != prior) audio_base = uwp_audio_observations::gap_sample::read();
				}
				const bool changed = held != hold;
				held = hold;
				if (session != generation) continue;
				if (kind == event::failure)
				{
					// The terminal report, boot counters and bounded log use the
					// same launch ID. Nonterminal events keep independent IDs.
					const auto id = active_id.empty() ? random_id() : active_id;
					failure_saved = enqueue(encode(kind, id, RPCS3_XBOX_VERSION, flags, incident_gpu, d, trace));
					if (!failure_saved)
						save(marker, encode(event::interrupted, id, RPCS3_XBOX_VERSION, flags, incident_gpu, d, trace));
					// Only after committing the urgent incident touch other
					// queues. No HTTP or file activity on the failing thread.
					if (enabled) queue_gameplay(current.work);
					checkpoint_gameplay(current.work, true);
					if (active) startup_snapshot();
					// A fatal screen can remain open forever without on_stop.
					// Seal once and drain on this monitor outside the session
					// lock. The fatal listener never touches storage or HTTP.
					queue_exit_log();
					session_guard.unlock();
					capture_log();
					session_guard.lock();
					if (session == generation && failure_saved) fs::remove_file(marker);
					continue;
				}
				if (kind != event::none)
					enqueue(encode(kind, random_id(), RPCS3_XBOX_VERSION, flags, incident_gpu, d, trace));
				// A hard kill following a reported stall is a separate incident.
				if (hold)
				{
					if (changed || first) fs::remove_file(marker);
					continue;
				}
				const bool pressure = current.work.limit_mib && std::uint64_t{current.work.used_mib} * 100 >=
					std::uint64_t{current.work.limit_mib} * 85;
				const bool busy = current.busy || current.gated || current.pending || d.current[2] >= 2;
				// Continue fast samples during loading and high memory use.
				timer.mark(poll_stage::other);
				if (first || (changed && !exit_changed) || (quitting && elapsed != last_write) || transition || (current.poll_seconds && last_write != elapsed) || video_started || error_seen || kind == event::recovery ||
					elapsed - last_write >= (elapsed <= 180 || pressure || busy ? 1u : 2u))
				{
					const auto body = encode(event::interrupted, active_id.empty() ? random_id() : active_id, RPCS3_XBOX_VERSION, flags, incident_gpu, d, trace);
					if (valid(body) && save(marker, body)) last_write = elapsed;
				}
				timer.mark(poll_stage::marker);
				// Preserve very short windows following the first 30 s report or
				// a periodic boundary, as well as the normal five-second cadence.
				if (enabled && ((late && last_gameplay != elapsed) || elapsed - last_gameplay >= (busy || (current.work.limit_mib &&
					std::uint64_t{current.work.used_mib} * 10 >= std::uint64_t{current.work.limit_mib} * 7) ? 2u : 5u) ||
					(elapsed != last_gameplay && d.current[2] == 2) || video_started || error_seen) &&
					checkpoint_gameplay(current.work, false))
					last_gameplay = elapsed;
				timer.mark(poll_stage::gameplay);
			}
		}
	}

	// Exception path only. live_mesa is fixed at startup. This local check
	// requires neither a paired console nor the monitor or upload locks.
	bool rejected_guest_strip(long start, long end)
	{
		if (start < 0 || end <= start || end - start > 1024 * 1024 || live_mesa.empty()) return false;
		static std::mutex guard;
		static long consumed = 0;
		std::lock_guard lock(guard);
		if (start < consumed) return false;
		log_request job{};
		job.mesa_start = static_cast<u64>(start);
		job.mesa_end = static_cast<u64>(end);
		const auto data = driver_tail(job, live_mesa, 1024 * 1024);
		if (!uwp_log_upload::rejected_pixel_stage(data)) return false;
		consumed = end;
		return true;
	}

	void initialize(std::string local, std::string config, rotated_logs rotated, progress (*probe)())
	{
		if (local.empty()) return;
		folder = local + "diagnostics/";
		live_log = config.empty() ? std::string{} : config + "RPCS3.log";
		live_mesa = local + "mesa.log";
		if (!fs::create_path(folder) && !fs::is_dir(folder)) return;
		read_work = probe;
		latest_incident = tail(folder + "last-incident.txt", 4096);
		acknowledged_incident = tail(folder + "last-incident-ack.txt", 4096);
		refresh_incident_notice_locked();
		token = tail(folder + "pairing", 64);
		enabled = hex_string(token, 64);
		if (!enabled)
		{
			token.clear();
			// Never transfer reports from a previous pairing to a new owner.
			clear_details_locked();
		}
		constexpr DWORD access = EVENT_MODIFY_STATE | SYNCHRONIZE;
		fatal_signal.store(CreateEventExW(nullptr, nullptr, 0, access), std::memory_order_release);
		urgent_signal = CreateEventExW(nullptr, nullptr, 0, access);
		recover(local, config, rotated);
		started = true;
		std::thread(monitor).detach();
		if (urgent_signal) std::thread(terminal_uploader).detach();
		std::thread(uploader).detach();
	}

	void begin(unsigned game)
	{
		std::lock_guard session_guard(session_mutex);
		if (started)
		{
			if (!failure_saved && ((flags.load() & fatal) || native_failure.load()))
			{
				// A stop and restart can fit between monitor polls. Never
				// attach the new failure to an unrelated older checkpoint.
				const auto prior = tail(folder + "active.txt", 4096);
				if (valid(prior) && prior.front() == '4' && prior.compare(2, 32, active_id) == 0)
				{
					auto body = with_faults(prior, flags.load(), native_fault(native_failure.load()), fatal_detail.load());
					// A restart can beat the next monitor tick. The checked launch
					// still owns the recorder even if the mapping was unavailable.
					recover_impact(body, uwp_impact::events.read());
					body.front() = static_cast<char>('0' + number(event::failure));
					enqueue(body);
				}
				else
				{
					// The normal pause path removes the interruption marker.
					detector last;
					last.tick(0, observe(reports.frame_base, compiled, linked), false, true);
					enqueue(encode(event::failure, active_id.empty() ? random_id() : active_id,
						RPCS3_XBOX_VERSION, flags.load() | fatal, gpu_error, last));
				}
				checkpoint_gameplay(read_work(), true);
				queue_exit_log();
			}
			std::lock_guard lock(queue_mutex);
			fs::remove_file(folder + "active-gameplay.txt");
			close_impact_locked();
			if (!log_requests.empty()) seal_logs_locked();
			paired_at_boot = enabled.load();
			have_log_begin = paired_at_boot && !live_log.empty() && log_position(log_begin);
			driver_begin.reset();
			active_id = random_id();
			if (clear_bookmark() && have_log_begin && !active_id.empty())
			{
				auto bookmark = active_id + "|" + std::to_string(log_begin);
				// Mesa's stderr is unbuffered and shared across game launches.
				if (fs::file mesa{live_mesa})
				{
					driver_begin = mesa.size();
					bookmark += "|m=" + std::to_string(*driver_begin);
				}
				if (save(folder + "active-log.txt", bookmark)) incident_log.always()("Session %s", active_id);
			}
		}
		// Drain any pending failure using its original label before
		// publishing the selected title for the new launch.
		game_code.store(game <= 6 ? game : 0, std::memory_order_relaxed);
		uwp_spu::reset_startup_report();
		uwp_quit_progress::clear();
		shutdown_step = exit_step::running;
		clear_sites();
		uwp_save_routes::reset_session();
		reports.begin(active_id, millis(), frames.load());
		uwp_work::scene_ready_us.store(0, std::memory_order_relaxed);
		uwp_gameplay::reports.begin(reports.session, reports.boot);
		paused = false;
		failure_saved = false;
		fatal_detail = 0;
		lbp2_read.first = 0;
		flags = 0;
		missing_roots = 0;
		gpu_error = 0;
		native_failure = 0;
		render_beat.beat(0);
		burst_beat.beat(0);
		live_draws = live_upload = save_delays = vk_failure = 0;
		lifecycle = 0;
		rsx_pending = 0;
		spu_cached = 0;
		spu_built = 0;
		spu_queued = 0;
		spu_optimized = 0;
		video_packets = 0;
		video_decoded = 0;
		video_output = 0;
		video_errors = 0;
		++generation;
		active = true;
		// BootGame can terminate the app before the monitor first wakes.
		if (started && read_work)
		{
			detector initial;
			initial.tick(0, observe(frames, compiled, linked), false, false);
			const auto body = encode(event::interrupted, active_id.empty() ? random_id() : active_id, RPCS3_XBOX_VERSION, 0, 0, initial);
			if (valid(body))
			{
				arm_fatal(body);
				save(folder + "active.txt", body);
			}
		}
	}

	void running(unsigned game, unsigned block, unsigned decoder)
	{
		if (!active) begin(game);
		std::lock_guard session_guard(session_mutex);
		if (!active) return;
		if (game && game <= 6) game_code.store(game, std::memory_order_relaxed);
		spu_config.store((block & 3u) | ((decoder & 3u) << 2), std::memory_order_relaxed);
		const auto code = game_code.load(std::memory_order_relaxed);
		if (!uwp_impact::tracked(code) || !started) return;
		std::lock_guard lock(queue_mutex);
		if (enabled && paired_at_boot && !uwp_impact::events.read() && hex_string(active_id, 32)
			&& !(flags.load() & fatal) && !native_failure.load())
			uwp_impact::events.begin(open_impact_locked(), code, block, decoder);
	}

	void stop()
	{
		std::lock_guard session_guard(session_mutex);
		if (started && active) startup_snapshot();
		if (started && active && enabled && read_work)
		{
			// Keep a completed interval and its tail if the player quits
			// before the half-second monitor tick. Never wait for the network.
			const auto memory = read_work();
			const auto objects = uwp_teardown::read();
			const auto renderer = uwp_quit_progress::read();
			if (objects.phase)
				incident_log.always()("Quit timing v1 phase=%u objects=%u elapsed_ms=%u peak_family=%u peak_type=%u peak_ms=%u render_step=%u render_ms=%u",
					objects.phase, objects.total, objects.elapsed_ms, objects.peak_family, objects.peak_type, objects.peak_ms,
					renderer.peak_position, renderer.peak_ms);
			std::lock_guard lock(queue_mutex);
			queue_gameplay_locked(memory);
			uwp_gameplay::reports.boundary(true);
			queue_gameplay_locked(memory);
		}
		else uwp_gameplay::reports.boundary(true);
		active = false;
		paused = false;
		if (native_failure.load()) flags.fetch_or(fatal);
		if (started && !(flags.load() & fatal))
		{
			disarm_fatal();
			fs::remove_file(folder + "active.txt");
			std::lock_guard lock(queue_mutex);
			clear_bookmark();
			close_impact_locked();
			fs::remove_file(folder + "active-gameplay.txt");
		}
	}

	void wake_fatal_monitor() noexcept
	{
		// Quit also wakes this event and must keep its normal checkpoints.
		if ((flags.load(std::memory_order_relaxed) & fatal) || native_failure.load(std::memory_order_relaxed))
			uwp_impact::events.freeze();
		if (const auto signal = fatal_signal.load(std::memory_order_acquire)) SetEvent(signal);
	}

	void signal_fatal(std::string_view channel, std::string_view message, std::string_view prefix)
	{
		if (!active) return;
		const auto detail = spu_failure_context(message, prefix);
		if (detail) fatal_detail.fetch_or(detail);
		record_fatal(channel, message, prefix, detail);
		const auto handle = fatal_file.exchange(nullptr);
		wake_fatal_monitor();
		if (handle)
		{
			const auto bytes = fatal_suffix(flags.load(), fatal_detail.load());
			DWORD written{};
			WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
			CloseHandle(handle);
		}
	}

	bool paired() { return enabled; }

	bool queue_guest_trace(const std::string& csv)
	{
		u64 epoch{};
		{
			std::lock_guard lock(queue_mutex);
			if (!enabled || !paired_at_boot) return false;
			epoch = pairing_epoch;
		}
		const auto id = random_id();
		const auto body = uwp_trace_upload::encode(id, RPCS3_XBOX_VERSION, csv, uwp_trace_upload::format::trace_v2);
		std::lock_guard lock(queue_mutex);
		if (!enabled || epoch != pairing_epoch) return false;
		request_log_locked(id, false);
		return save_detail_locked(body, false);
	}

	void queue_exit_log()
	{
		std::lock_guard lock(queue_mutex);
		if (!enabled || !paired_at_boot) return;
		request_log_locked(active_id.empty() ? random_id() : active_id, true);
		seal_logs_locked();
		paired_at_boot = false;
	}

	void retry()
	{
		pending_details = true;
		retry_details = true;
		wake = true;
		wake_terminal();
	}

	std::string pair(std::string code)
	{
		if (!started) return "Local storage is unavailable.";
		if (code.size() != 8 || code.find_first_not_of("0123456789") != code.npos) return "Enter the eight digits shown on the pairing page.";
		std::string result;
		const long http = post("pair", code, {}, result);
		if (http == 403 || http == 429) return "Code invalid or expired. Create a new code on the pairing page.";
		if (http != 200 || !hex_string(result, 64)) return "Could not reach the private inbox. Check the connection and try again.";
		{
			std::lock_guard lock(queue_mutex);
			// Do not persist a replacement token until earlier private captures
			// have been removed, including after a failed prior disconnect.
			if (!discard_gameplay_locked()) return "Could not clear old diagnostics. Check local storage.";
			if (!save(folder + "pairing", result)) return "Could not save the pairing. Check local storage.";
			token = result;
			enabled = true;
			wake_terminal();
			notice = "Paired.";
		}
		if (!enqueue(encode(event::test, random_id(), RPCS3_XBOX_VERSION, 0, 0, detector{})))
			return "Paired, but the test could not be saved. Check local storage.";
		return "Paired. Automatic startup and stall reports begin on the next launch. Raw logs stay on this Xbox.";
	}

	void disconnect()
	{
		std::lock_guard lock(queue_mutex);
		enabled = false;
		discard_gameplay_locked();
		token.clear();
		if (!fs::remove_file(folder + "pairing") && fs::is_file(folder + "pairing"))
			notice = "Off for this session. Revoke the pairing on the website to block future uploads.";
		else notice = "Automatic uploads off.";
	}

	std::string status()
	{
		std::lock_guard lock(queue_mutex);
		if (!started) return "Local storage unavailable.";
		return std::string(enabled ? "Private reports, traces and log counters on. " : "Local only. Pair to share numeric test traces and log counters. ") + notice +
			(incident_notice.empty() ? std::string{} : "\n" + incident_notice) +
			(trace_notice.empty() ? std::string{} : " " + trace_notice) +
			(log_notice.empty() ? std::string{} : " " + log_notice);
	}
}
