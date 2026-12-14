#include "stdafx.h"
#include "uwp_watchdog.h"
#include "uwp_storage.h"
#include "uwp_tls.h"
#include "uwp_trace_upload.h"

#include <bcrypt.h>
#include <curl/curl.h>
#include <roapi.h>
#include <chrono>
#include <mutex>
#include <thread>

namespace uwp_diagnostics
{
	namespace
	{
		using namespace std::chrono_literals;
		using clock_type = std::chrono::steady_clock;
		constexpr number slots = 8, performance_slots = 4, trace_slots = 3;
		constexpr char endpoint[] = "https://nexia-xbox-diagnostics.yummy-badge-3091.chatgpt.site/api/";
		std::string folder;
		std::mutex queue_mutex;
		std::mutex session_mutex; // boot/stop and durable heartbeat
		std::string token, notice, trace_notice;
		std::string latest_incident, acknowledged_incident, incident_notice;
		std::atomic<bool> enabled{}, wake{}, active{}, started{};
		counter generation{};
		number cursor{}, perf_cursor{};
		progress (*read_work)() = nullptr;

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

		std::string tail(const std::string& path, std::size_t limit, bool allow_larger = false)
		{
			fs::file file{path};
			if (!file) return {};
			const auto n = file.size();
			if (n > limit)
			{
				if (!allow_larger) return {};
				file.seek(n - limit);
			}
			std::string data(static_cast<std::size_t>(std::min<u64>(n, limit)), '\0');
			if (data.empty() || file.read(data.data(), data.size()) != data.size()) return {};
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

		std::string trace_slot(number index)
		{
			return folder + "pending-trace-" + std::to_string(index) + ".txt";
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
		void discard_gameplay_locked()
		{
			uwp_gameplay::reports.clear();
			for (number i = 0; i < trace_slots; ++i)
				if (fs::is_file(trace_slot(i))) fs::remove_file(trace_slot(i));
			trace_notice.clear();
			acknowledged_incident.clear();
			fs::remove_file(folder + "last-incident-ack.txt");
			refresh_incident_notice_locked();
			fs::remove_file(folder + "active-gameplay.txt");
			for (number i = slots; i < slots + performance_slots; ++i)
				if (fs::is_file(slot(i))) fs::remove_file(slot(i));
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

		void queue_gameplay(progress memory)
		{
			std::lock_guard guard(queue_mutex);
			if (!enabled) return;
			number context = 0;
			auto pending = uwp_gameplay::reports.take(&context);
			if (!pending) return;
			(*pending)[7] = memory.used_mib;
			(*pending)[8] = memory.limit_mib;
			if (save_gameplay_locked(encode_gameplay(random_id(), RPCS3_XBOX_VERSION, *pending, context)))
				fs::remove_file(folder + "active-gameplay.txt");
		}

		void checkpoint_gameplay(progress memory, bool failure)
		{
			std::lock_guard guard(queue_mutex);
			if (!enabled) return;
			const auto path = folder + "active-gameplay.txt";
			number context = 0;
			if (auto pending = uwp_gameplay::reports.checkpoint(&context))
			{
				(*pending)[7] = memory.used_mib;
				(*pending)[8] = memory.limit_mib;
				const auto body = encode_gameplay(random_id(), RPCS3_XBOX_VERSION, *pending, context);
				if (valid(body)) save(path, body);
			}
			if (failure && save_gameplay_locked(tail(path, 4096))) fs::remove_file(path);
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
			return true;
		}

		// Read only bounded tails, converting recognized phrases into fixed counters. No strings from
		// the old log, even a fault message, are retained. Older versions did not have a watchdog.
		void recover(const std::string& local, const std::string& config, rotated_logs rotated)
		{
			const auto marker = folder + "active.txt";
			const auto checkpoint = tail(marker, 4096);
			if (valid(checkpoint) && checkpoint.front() == '4')
			{
				// Preserve the last live sample even if the console terminated us without a callback.
				const number extra = recovered_faults(
					rotated.core ? tail(config + "RPCS3.prev.log", 256 * 1024, true) : std::string{},
					rotated.mesa ? tail(local + "mesa.prev.log", 64 * 1024, true) : std::string{},
					rotated.heap ? tail(local + "heap_guard.prev.log", 4096, true) : std::string{});
				const bool incident_saved = enqueue(with_faults(checkpoint, extra));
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
				if (!tail(local + "heap_guard.prev.log", 1024, true).empty()) bits |= heap_error;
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

		// Only upload to the same private paired origin. An old server must
		// explicitly acknowledge the capability probe before receiving a trace.
		void upload_trace(clock_type::time_point& next)
		{
			if (uwp_guest_trace::active() || clock_type::now() < next) return;
			std::string key, body, path;
			{
				std::lock_guard lock(queue_mutex);
				if (!enabled || suspended) return;
				for (number i = 0; i < trace_slots; ++i)
				{
					const auto candidate = trace_slot(i);
					if (!fs::is_file(candidate)) continue;
					body = tail(candidate, uwp_trace_upload::max_bytes);
					if (!uwp_trace_upload::valid(body))
					{
						trace_notice = "An invalid queued trace is retained locally.";
						continue;
					}
					path = candidate;
					break;
				}
				if (path.empty()) return;
				key = token;
			}
			std::string response;
			const long capability = post("trace", std::string(uwp_trace_upload::probe), key, response);
			if (capability != 200 || response != "ready")
			{
				std::lock_guard lock(queue_mutex);
				if (token == key) trace_notice = "Trace saved locally; private server has not enabled trace uploads.";
				next = clock_type::now() + 10min;
				return;
			}
			{
				std::lock_guard lock(queue_mutex);
				if (!enabled || suspended || token != key) return;
			}
			response.clear();
			const long http = post("trace", body, key, response);
			std::lock_guard lock(queue_mutex);
			if (token != key) return;
			if (http == 200 && response == "saved")
			{
				if (tail(path, uwp_trace_upload::max_bytes) == body) fs::remove_file(path);
				trace_notice = "Detailed trace delivered.";
				next = clock_type::now() + 1s;
			}
			else
			{
				trace_notice = "Detailed trace queued; delivery not acknowledged.";
				next = clock_type::now() + 1min;
			}
		}

		// Network timeouts never block a checkpoint or the emulator. Check that the file still
		// holds the acknowledged event before removing it, since the ring may have wrapped.
		[[noreturn]] void uploader()
		{
			auto next = clock_type::now();
			auto next_trace = clock_type::now();
			for (;;)
			{
				std::this_thread::sleep_for(1s);
				if (!enabled || suspended || (!wake.exchange(false) && clock_type::now() < next)) continue;
				next = clock_type::now() + 1min;
				for (number i = 0; i < slots + performance_slots; ++i)
				{
					std::string key, body;
					{
						std::lock_guard lock(queue_mutex);
						if (!enabled || suspended) break;
						key = token;
						body = tail(slot(i), 4096);
					}
					if (!valid(body)) continue;
					std::string response;
					const long http = post("report", body, key, response);
					std::lock_guard lock(queue_mutex);
					if (token != key) break;
					if (http == 200 && response == "saved")
					{
						if (tail(slot(i), 4096) == body) fs::remove_file(slot(i));
						if (!incident_version(body).empty())
						{
							acknowledged_incident = body;
							save(folder + "last-incident-ack.txt", body);
							refresh_incident_notice_locked();
						}
						notice = "Last report delivered.";
						continue;
					}
					if (http == 401)
					{
						enabled = false;
						discard_gameplay_locked();
						token.clear();
						fs::remove_file(folder + "pairing");
						notice = "Pairing expired. Pair again to share saved reports.";
					}
					else notice = "Delivery pending. Retrying automatically.";
					break;
				}
				upload_trace(next_trace);
			}
		}

		observation observe(number frame_base, number compile_base, number link_base)
		{
			return {frames - frame_base, main_loop, ui, presents, compiled - compile_base, linked - link_base,
				waiting, compiling, rsx_pending, read_work(), spu_cached, spu_built, spu_queued, spu_optimized,
				video_packets, video_decoded, video_output, video_errors};
		}

		[[noreturn]] void monitor()
		{
			RoInitialize(RO_INIT_MULTITHREADED);
			const auto marker = folder + "active.txt";
			number seen = 0, base = 0, built = 0, loaded = 0, last_write = 0, last_gameplay = 0;
			bool tracking = false, held = false;
			auto start = clock_type::now();
			detector d;
			while (true)
			{
				std::this_thread::sleep_for(500ms);
				std::lock_guard session_guard(session_mutex);
				if (enabled) queue_gameplay(d.last.work);
				const number session = generation;
				const bool crash = (flags.load() & fatal) != 0;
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
					tracking = true;
					start = clock_type::now();
					base = frames;
					built = compiled;
					loaded = linked;
					last_write = last_gameplay = 0;
					held = false;
					d = detector(observe(base, built, loaded));
				}
				if (!tracking || d.failed) continue;
				const bool hold = paused || suspended;
				const auto elapsed = static_cast<number>(std::chrono::duration_cast<std::chrono::seconds>(clock_type::now() - start).count());
				const auto current = observe(base, built, loaded);
				if (!hold && enabled) uwp_gameplay::reports.sample_memory(current.work.used_mib);
				const bool video_started = !d.last.packets && current.packets;
				const bool error_seen = d.last.errors != current.errors;
				const auto kind = d.tick(elapsed, current, hold || held, crash);
				const bool changed = held != hold;
				held = hold;
				if (session != generation) continue;
				if (kind == event::failure)
				{
					checkpoint_gameplay(current.work, true);
					if (enqueue(encode(kind, random_id(), RPCS3_XBOX_VERSION, flags, gpu_error, d)))
						fs::remove_file(marker);
					else
						save(marker, encode(event::interrupted, random_id(), RPCS3_XBOX_VERSION, flags, gpu_error, d));
					continue;
				}
				if (kind != event::none)
					enqueue(encode(kind, random_id(), RPCS3_XBOX_VERSION, flags, gpu_error, d));
				// A hard kill following a reported stall is a separate incident.
				if (hold)
				{
					if (changed || first) fs::remove_file(marker);
					continue;
				}
				if (enabled && (elapsed - last_gameplay >= 5 || video_started || error_seen))
				{
					checkpoint_gameplay(current.work, false);
					last_gameplay = elapsed;
				}
				const bool pressure = current.work.limit_mib && std::uint64_t{current.work.used_mib} * 100 >=
					std::uint64_t{current.work.limit_mib} * 85;
				const bool busy = current.busy || current.gated || current.pending || d.current[2] >= 2;
				// Continue fast samples during loading and high memory use.
				if (first || changed || video_started || error_seen || kind == event::recovery ||
					elapsed - last_write >= (elapsed <= 180 || pressure || busy ? 1u : 5u))
				{
					const auto body = encode(event::interrupted, random_id(), RPCS3_XBOX_VERSION, flags, gpu_error, d);
					if (valid(body) && save(marker, body)) last_write = elapsed;
				}
			}
		}
	}

	void initialize(std::string local, std::string config, rotated_logs rotated, progress (*probe)())
	{
		if (local.empty()) return;
		folder = local + "diagnostics/";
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
			for (number i = 0; i < trace_slots; ++i)
				if (fs::is_file(trace_slot(i))) fs::remove_file(trace_slot(i));
		}
		recover(local, config, rotated);
		started = true;
		std::thread(monitor).detach();
		std::thread(uploader).detach();
	}

	void begin()
	{
		std::lock_guard session_guard(session_mutex);
		if (started)
		{
			if (flags.load() & fatal)
			{
				const auto prior = tail(folder + "active.txt", 4096);
				if (valid(prior) && prior.front() == '4') enqueue(with_faults(prior, flags.load()));
				checkpoint_gameplay(read_work(), true);
			}
			std::lock_guard lock(queue_mutex);
			fs::remove_file(folder + "active-gameplay.txt");
		}
		uwp_gameplay::reports.begin();
		paused = false;
		flags = 0;
		missing_roots = 0;
		gpu_error = 0;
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
			const auto body = encode(event::interrupted, random_id(), RPCS3_XBOX_VERSION, 0, 0, initial);
			if (valid(body)) save(folder + "active.txt", body);
		}
	}

	void running()
	{
		if (!active) begin();
	}

	void stop()
	{
		std::lock_guard session_guard(session_mutex);
		uwp_gameplay::reports.boundary(true);
		active = false;
		paused = false;
		if (started && !(flags.load() & fatal))
		{
			fs::remove_file(folder + "active.txt");
			std::lock_guard lock(queue_mutex);
			fs::remove_file(folder + "active-gameplay.txt");
		}
	}

	void signal_fatal(std::string_view channel, std::string_view message)
	{
		if (active) flags.fetch_or(fatal | classify(channel) | classify(message));
	}

	bool paired() { return enabled; }

	bool queue_guest_trace(const std::string& csv)
	{
		std::string key;
		{
			std::lock_guard lock(queue_mutex);
			if (!enabled) return false;
			key = token;
		}
		const auto body = uwp_trace_upload::encode(random_id(), RPCS3_XBOX_VERSION, csv);
		if (body.empty()) return false;
		std::lock_guard lock(queue_mutex);
		if (!enabled || token != key) return false;
		for (number i = 0; i < trace_slots; ++i)
		{
			const auto path = trace_slot(i);
			if (fs::is_file(path)) continue;
			if (!save(path, body))
			{
				trace_notice = "Trace remains local; could not queue the upload.";
				return false;
			}
			trace_notice = "Detailed trace queued.";
			wake = true;
			return true;
		}
		trace_notice = "Trace queue full; latest CSV retained locally.";
		return false;
	}

	void retry() { wake = true; }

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
			if (!save(folder + "pairing", result)) return "Could not save the pairing. Check local storage.";
			discard_gameplay_locked();
			token = result;
			enabled = true;
			notice = "Paired.";
		}
		if (!enqueue(encode(event::test, random_id(), RPCS3_XBOX_VERSION, 0, 0, detector{})))
			return "Paired, but the test could not be saved. Check local storage.";
		return "Paired. A test and any saved diagnostic reports are queued. Refresh the pairing page to confirm delivery.";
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
		return std::string(enabled ? "Crash and gameplay reports on. " : "Local reports only. ") + notice +
			(incident_notice.empty() ? std::string{} : "\n" + incident_notice) +
			(trace_notice.empty() ? std::string{} : " " + trace_notice);
	}
}
