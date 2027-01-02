#include "stdafx.h"
#include "VKPipelineCompiler.h"
#include "VKRenderPass.h"
#include "vkutils/device.h"
#include "Utilities/Thread.h"
#include "Emu/system_config.h"

#include "util/sysinfo.hpp"

#include "Emu/Cell/timers.hpp"

#include <functional>
#include <thread>

#ifdef RPCS3_UWP
#include "Crypto/sha256.h"
#include "Emu/system_utils.hpp"
#include "uwp/app/uwp_rsx_transfer.h"
#include "uwp/app/uwp_ready_draw.h"
#include "uwp/app/uwp_pacing.h"
#include "uwp/app/uwp_shader_cache.h"
#include "uwp/app/uwp_driver_cache_keys.h"
#include "uwp/app/uwp_diagnostics.h"
#include "uwp/app/uwp_quit_progress.h"
#include "uwp/app/uwp_spu_startup_report.h"
#include <array>
#include <windows.h>
// Stencil masks and depth bias are baked into the pipelines instead of being dynamic state
// (LocalState/dynamic_stencil_bias turns it off, uwp_main.cpp). Dozen on the Xbox's D3D12
// (no IndependentFrontAndBackStencilRefMask, no DynamicDepthBias) can't make those dynamic: it
// builds a D3D12 PSO per value set at the first draw that uses it, on the RSX thread, which
// stalled Portal 2 for 0.1-4 s at a time. Baked in, the PSO is made when the pipeline is
// created, which is on the async pipeline compiler threads.
bool g_uwp_static_pipeline_state = true;

// Dozen keeps the SPIR-V -> DXIL translation of every pipeline in the VkPipelineCache, which RPCS3
// creates empty at each boot: on the Xbox that is 0.4-1.5 s of CPU per pipeline, ~750 pipelines
// (8 minutes of compile) in a Portal 2 session with warm caches. Kept per game in this file
// (VKGSRender.cpp sets it), loaded at start and saved in the background after new pipelines.
std::string g_uwp_pipeline_cache_path;
bool g_uwp_pso_library = false;
#endif

namespace vk
{
	// Global list of worker threads
	std::unique_ptr<named_thread_group<pipe_compiler>> g_pipe_compilers;
	int g_num_pipe_compilers = 0;
	atomic_t<int> g_compiler_index{};
	VkPipelineCache g_pipeline_cache = VK_NULL_HANDLE;

#ifdef RPCS3_UWP
	atomic_t<u64> g_uwp_pipelines_created = 0; // VKProgramPipeline.cpp
	enum uwp_saver_phase : u32 { uwp_saver_waiting, uwp_saver_getting, uwp_saver_checking, uwp_saver_quota, uwp_saver_open, uwp_saver_writing, uwp_saver_closing, uwp_saver_renaming, uwp_saver_stat };

	// A detached worker must not publish its state into a later game.
	// Tag both the generation and phase in a single compare/exchange.
	static std::atomic<unsigned> g_saver_generation{0};

	// A slow USB write can outlive the renderer. Its file and completion
	// counters must never point at the next renderer's cache.
	struct cache_save_state
	{
		const std::string path, local;
		std::mutex capture;
		bool stopping = false;
		std::atomic<bool> superseded{false};
		unsigned generation = 0;
		atomic_t<u64> saved{0}, since{0};
		atomic_t<u32> phase{uwp_saver_waiting};
		// Only the saver touches these while it is running. A zero byte
		// count means no previous successful snapshot is available.
		std::vector<u8> baseline;
		fs::stat_t committed{};
		std::string committed_path;

		cache_save_state(const std::string& file, const std::string& cache) : path(file), local(cache) {}
		void set_phase(uwp_saver_phase value)
		{
			since = get_system_time();
			phase = value;
			if (generation)
			{
				auto& gauge = uwp_diagnostics::saver_phase;
				unsigned token = gauge.load(std::memory_order_relaxed);
				while ((token & ~15u) == generation && !gauge.compare_exchange_weak(token,
					generation | static_cast<unsigned>(value), std::memory_order_relaxed)) {}
			}
		}
	};

	using cache_worker = named_thread<std::function<void()>>;
	using driver_cache = uwp_shader::driver_cache;
	static std::mutex g_local_cache_write;
	static std::shared_ptr<cache_save_state> g_cache_state;
	static std::unique_ptr<cache_worker> g_uwp_cache_saver;
	struct pending_write
	{
		std::string path, local;
		std::unique_ptr<cache_worker> worker;
	};
	static std::vector<pending_write> g_pending_writes;

	// The storage wrapper opens a synchronous handle, including on brokered
	// drives. Check short transfers here instead of making cache I/O fatal.
	static bool uwp_keep_snapshot(usz bytes)
	{
		const auto probe = rpcs3::utils::g_uwp_app_memory;
		u64 limit = 0;
		const u64 used = probe ? probe(&limit) : 0;
		return used && limit > used && driver_cache::keep_baseline(bytes, (limit - used) >> 20,
			rpcs3::utils::uwp_compile_gate::headroom_mb);
	}

	static bool uwp_load_pipeline_cache(const std::string& path, u64 limit, cache_save_state* state,
		const VkPhysicalDeviceProperties& device)
	{
		if (path.empty()) return false;
		fs::file file{path};
		if (!file) return false;
		const u64 size = file.size();
		if (!uwp_shader::has_driver_payload<VkPipelineCacheHeaderVersionOne>(size) || size > limit) return false;
		std::vector<u8> initial(size);
		DWORD read = 0;
		if (!ReadFile(file.get_handle(), initial.data(), static_cast<DWORD>(size), &read, nullptr) || read != size)
			return false;
		VkPipelineCacheHeaderVersionOne header{};
		std::memcpy(&header, initial.data(), sizeof(header));
		if (header.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
			header.headerSize != sizeof(header) ||
			!uwp_shader::compatible_driver(header, device)) return false;
		VkPipelineCacheCreateInfo info{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
		info.initialDataSize = initial.size();
		info.pInitialData = initial.data();
		if (vkCreatePipelineCache(*g_render_device, &info, nullptr, &g_pipeline_cache) != VK_SUCCESS)
		{
			g_pipeline_cache = VK_NULL_HANDLE;
			rsx_log.warning("UWP: the driver refused the saved pipeline cache at %s", path);
			return false;
		}
		// Keep the validated bytes, not a copy. Replaying a warm pipeline
		// often leaves the entire driver blob identical.
		if (state && uwp_keep_snapshot(initial.capacity()))
		{
			fs::stat_t stamp{};
			if (fs::get_stat(path, stamp) && !stamp.is_directory && !stamp.is_symlink && stamp.size == size)
			{
				state->baseline = std::move(initial);
				state->committed = stamp;
				state->committed_path = path;
			}
		}
		rsx_log.notice("UWP: pipeline cache: loaded %u KB from %s", size >> 10, path);
		return true;
	}

	static bool uwp_commit_pipeline_cache(cache_save_state& session, const std::vector<u8>& data, bool local, u64& wrote,
		uwp_pacing::cache_write_budget* pacing = nullptr)
	{
		const auto& path = local ? session.local : session.path;
		if (path.empty() || session.superseded.load()) return false;
		// The snapshot has already released session.capture. Give reads
		// already in flight priority before taking the quota lock or opening
		// the scratch file. Recheck between chunks for new arrivals.
		const auto yield_to_reads = [&]
		{
			if (!pacing) return !session.superseded.load();
			return pacing->yield_to_reads([&]
			{
				return !session.superseded.load(std::memory_order_relaxed) &&
					thread_ctrl::state() != thread_state::aborting &&
					uwp_diagnostics::shutdown_step.load(std::memory_order_relaxed) == uwp_diagnostics::exit_step::running;
			}, []
			{
				return uwp_pacing::graphics_audio_pressure(get_system_time());
			}, [](u32 delay)
			{
				uwp_diagnostics::at(uwp_diagnostics::lane::cache, uwp_diagnostics::unit::pipeline, 84, __LINE__ + 1);
				thread_ctrl::wait_for(delay);
			});
		};
		if (!yield_to_reads()) return false;
		std::unique_lock budget(g_local_cache_write, std::defer_lock);
		if (local)
		{
			// A pending write may outlive its renderer. Serialize the quota
			// check and the replacement, but never queue shutdown behind it.
			if (!budget.try_lock() || session.superseded.load() || data.size() > driver_cache::max_file) return false;
			session.set_phase(uwp_saver_quota);
			const auto dir = fs::get_parent_dir(path);
			fs::device_stat st{};
			if (!fs::create_path(dir) || fs::is_symlink(dir) || !fs::statfs(dir, st) ||
				!driver_cache::fits(data.size(), fs::get_dir_size(dir, 4096), st.avail_free)) return false;
		}

		session.set_phase(uwp_saver_open);
		const std::string tmp = path + ".tmp";
		if (fs::is_symlink(tmp) || fs::is_symlink(path)) return false;
		fs::file file{tmp, fs::rewrite + fs::lock};
		if (!file) return false;
		session.set_phase(uwp_saver_writing);
		const bool written = driver_cache::write_snapshot(data.size(), [&](usz offset, usz size) -> usz
		{
			if (!yield_to_reads()) return 0;
			DWORD bytes = 0;
			const bool complete = uwp_pacing::write_cache_chunk([&]
			{
				uwp_diagnostics::at(uwp_diagnostics::lane::cache, uwp_diagnostics::unit::pipeline, 54, __LINE__ + 1);
				return WriteFile(file.get_handle(), data.data() + offset, static_cast<DWORD>(size), &bytes, nullptr) && bytes == size;
			}, [] { return get_system_time(); });
			return complete ? bytes : 0;
		}, [&] { return session.superseded.load(std::memory_order_relaxed); });
		session.set_phase(uwp_saver_closing);
		file.close();
		wrote = get_system_time();
		uwp_diagnostics::at(uwp_diagnostics::lane::cache, uwp_diagnostics::unit::pipeline, 55, __LINE__ + 1);
		session.set_phase(uwp_saver_renaming);
		if (written && !session.superseded.load() && fs::rename(tmp, path, true)) return true;
		fs::remove_file(tmp);
		return false;
	}

	// Copy before relinquishing Vulkan ownership. A detached file writer
	// can only see a byte vector and a session-local cache path.
	static bool uwp_capture_allowed(u64 age_us)
	{
		return uwp_work::capture_allowed(age_us, uwp_work::busy.load(std::memory_order_relaxed),
			uwp_work::memory_waiters.load(std::memory_order_relaxed),
			uwp_work::graphics.snapshot(uwp_diagnostics::millis()));
	}

	static void uwp_snapshot(std::vector<u8>& data, u64 limit, bool background = false)
	{
		for (int attempt = 0; attempt < 3; attempt++)
		{
			usz size = 0;
			if (vkGetPipelineCacheData(*g_render_device, g_pipeline_cache, &size, nullptr) != VK_SUCCESS || !size)
				return;

			if (size > limit)
			{
				rsx_log.error("UWP: pipeline cache is %u MB, not saving it", size >> 20);
				return;
			}

			// Room for pipelines that finish between the two calls
			const auto capacity = size + (size >> 4);
			if (background)
			{
				// The size query itself may have overlapped fresh work. Release
				// a failed attempt before allocating a larger replacement.
				if (data.capacity() < capacity) std::vector<u8>{}.swap(data);
				const auto probe = rpcs3::utils::g_uwp_app_memory;
				u64 cap = 0;
				const u64 used = probe ? probe(&cap) : 0;
				if (!uwp_capture_allowed(UINT64_MAX) || !used || used >= cap ||
					!uwp_work::capture_fits(capacity, cap - used, rpcs3::utils::uwp_compile_gate::headroom_mb))
				{
					uwp_diagnostics::save_delays.fetch_add(1, std::memory_order_relaxed);
					return;
				}
			}
			data.resize(capacity);
			size = data.size();

			if (const VkResult r = vkGetPipelineCacheData(*g_render_device, g_pipeline_cache, &size, data.data()); r == VK_SUCCESS)
			{
				data.resize(uwp_shader::has_driver_payload<VkPipelineCacheHeaderVersionOne>(size) ? size : 0);
				break;
			}

			data.clear();
		}
	}

	static void uwp_store_snapshot(cache_save_state& session, std::vector<u8>& data,
		u64 start, u64 count, u64 got, bool background)
	{
		// A warm start or a rebuilt pipeline is not evidence of new
		// cache contents. Always compare every byte, then verify the file
		// is still there. No hash pass, reread or change to disk format.
		if (data == session.baseline)
		{
			const auto& path = session.committed_path;
			fs::stat_t current{};
			if (fs::get_stat(path, current) && !current.is_directory && !current.is_symlink &&
				current.size == session.committed.size && current.mtime == session.committed.mtime &&
				current.ctime == session.committed.ctime)
			{
				session.saved = count;
				if (!background || !uwp_keep_snapshot(session.baseline.capacity()))
					std::vector<u8>{}.swap(session.baseline);
				rsx_log.notice("UWP: unchanged pipeline cache, skipped %u KB write (%u pipelines, %.0f ms total)",
					data.size() >> 10, count, (get_system_time() - start) / 1000.);
				return;
			}
		}
		std::vector<u8>{}.swap(session.baseline);
		const auto checked = get_system_time();
		u64 wrote = checked;
		uwp_pacing::cache_write_budget pacing;
		const bool local = uwp_commit_pipeline_cache(session, data, true, wrote, background ? &pacing : nullptr);
		// Retain the old destination for low space or unusually large caches.
		// Only the detachable worker may write to it, never a synchronous stop.
		// A busy game is not a local storage failure. Never restart an
		// interrupted snapshot on the game drive. Keep its dirty count.
		if (local || (background && !pacing.deferred && uwp_commit_pipeline_cache(session, data, false, wrote, &pacing)))
		{
			const auto& path = local ? session.local : session.path;
			session.set_phase(uwp_saver_stat);
			const usz committed_kb = data.size() >> 10;
			session.committed = {};
			fs::stat_t persisted{};
			if (background && uwp_keep_snapshot(data.capacity()) && fs::get_stat(path, persisted) && !persisted.is_directory &&
				!persisted.is_symlink && persisted.size == data.size())
			{
				session.committed = persisted;
				session.committed_path = path;
				session.baseline.swap(data);
			}
			session.saved = count;
			const auto end = get_system_time();
			const auto log = end - start >= 1'000'000 ? &rsx_log.warning : &rsx_log.notice;
			(*log)("UWP: saved the pipeline cache (%u KB, %u pipelines made this session) in %.0f ms (%.0f ms getting it, %.0f ms checking it, %.0f ms writing it, %.0f ms committing it) on %s [%s]",
				committed_kb, count, (end - start) / 1000., (got - start) / 1000., (checked - got) / 1000., (wrote - checked) / 1000., (end - wrote) / 1000.,
				local ? "LocalState" : "cache drive", background ? "background" : "final");
		}
		else if (pacing.deferred)
			uwp_diagnostics::save_delays.fetch_add(1, std::memory_order_relaxed);
		else
			rsx_log.warning("UWP: pipeline cache update skipped, previous snapshot retained (%.0f ms)", (get_system_time() - got) / 1000.);
	}

	static void uwp_save_pipeline_cache(cache_save_state& session, bool background = false)
	{
		// Stop must wait for Vulkan access, but not for a slow drive. Close
		// the race between observing an idle worker and starting its read.
		std::unique_lock capture(session.capture);
		if (background && session.stopping) return;
		const auto start = get_system_time();
		const u64 count = g_uwp_pipelines_created;
		std::vector<u8> data;
		session.set_phase(uwp_saver_getting);

		uwp_diagnostics::at(uwp_diagnostics::lane::cache, uwp_diagnostics::unit::pipeline, 53, __LINE__ + 1);
		uwp_snapshot(data, background ? driver_cache::legacy_limit : driver_cache::max_file, background);

		if (data.empty())
			return;

		// Timed apart: most saves take 0.1-0.3 s, but some took 7 s, 34 s (F1) and 254 s (Portal 2, with
		// the cache on a USB drive), and a stop waits for a save that is running. On 0.1.35.0 one write
		// took 969 s (GTA V, 11 MB) and a Portal 2 stop waited 173 s+ on one, so write and rename are timed
		// apart too. From here on only local copies are used: a stop may leave this thread writing.
		const auto got = get_system_time();
		session.set_phase(uwp_saver_checking);
		capture.unlock();

		// The normal final save used to run even the quota scan,
		// write and rename synchronously during shutdown. Only the Vulkan
		// snapshot requires this thread. Reuse the pending-path guard so
		// a restart cannot race a second writer on the same scratch file.
		if (!background && !session.local.empty() && g_pending_writes.size() < 4)
		{
			auto bytes = std::make_shared<std::vector<u8>>(std::move(data));
			g_pending_writes.push_back({session.path, session.local, std::make_unique<cache_worker>("VK Final Cache",
				[owner = g_cache_state, bytes, start, count, got]()
				{
					uwp_store_snapshot(*owner, *bytes, start, count, got, false);
				})});
			return;
		}
		uwp_store_snapshot(session, data, start, count, got, background);
	}

	static const char* uwp_saver_phase_name(u32 phase)
	{
		switch (phase)
		{
		case uwp_saver_getting: return "getting the cache data";
		case uwp_saver_checking: return "checking the snapshot";
		case uwp_saver_quota: return "checking local space";
		case uwp_saver_open: return "opening the temporary file";
		case uwp_saver_writing: return "writing the file";
		case uwp_saver_closing: return "closing the file";
		case uwp_saver_stat: return "checking the saved file";
		case uwp_saver_renaming: return "renaming the file";
		default: return "waiting";
		}
	}
#endif

#ifdef RPCS3_UWP
	uwp_work::draw_queue<pipe_compiler::pipe_compiler_job> pipe_compiler::s_draws;
	void pipe_compiler::clear_draw_queue()
	{
		s_draws.clear();
		const auto stats = uwp_work::shared_draws<pipe_compiler_job>.clear();
		if (stats.peak)
			rsx_log.notice("UWP: gameplay pipeline queue: %u claimed, %u by helpers, %u from beyond first 64, %u normal priority, peak %u waiting, longest queue wait %.1f ms",
				stats.claimed, stats.helpers, stats.deep, stats.promoted, stats.peak, stats.longest_us / 1000.);
		if (stats.cold_claims || stats.final_claims || stats.openings)
			rsx_log.notice("UWP: graphics helpers 7 and 8 claimed %u and %u jobs, %u priority starts after idle",
				stats.cold_claims, stats.final_claims, stats.openings);
		if (stats.early_helpers)
			rsx_log.notice("UWP: short graphics bursts used spare workers for %u jobs below the usual queue thresholds", stats.early_helpers);
		if (stats.scene_claims)
			rsx_log.notice("UWP: %u live scene jobs selected over older demand during graphics bursts", stats.scene_claims);
		if (stats.lbp2_recurring || stats.lbp2_helpers)
			rsx_log.notice("UWP: LBP2 persistent pipeline claims %u, normal priority %u, total non-primary promotions %u",
				stats.lbp2_recurring, stats.lbp2_promoted, stats.lbp2_helpers);
		if (stats.lbp2_redirects)
			rsx_log.notice("UWP: LBP2 overdue effects served ahead of off-screen work on %u shallow FIFO turns", stats.lbp2_redirects);
		if (stats.fight_isolated)
			rsx_log.notice("UWP: MK9 isolated priority starts during SPU optimization: %u", stats.fight_isolated);
		if (stats.early_repeats || stats.story_isolated)
			rsx_log.notice("UWP: %u early repeated graphics priority starts, %u isolated LBP2 starts during SPU optimization",
				stats.early_repeats, stats.story_isolated);
		if (stats.persistent)
			rsx_log.notice("UWP: MK9 persistent pipeline claims %u, normal priority %u, longest queue wait %.1f ms",
				stats.persistent, stats.persistent_promoted, stats.persistent_wait_us / 1000.);
		if (stats.fight_peak)
		{
			rsx_log.notice("UWP: MK9 peak concurrent gameplay graphics jobs %u, second priority slot used %u times",
				stats.fight_peak, stats.fight_extra);
			rsx_log.notice("UWP: MK9 priority starts for %u fresh follow-up passes and %u overdue passes during frame gaps",
				stats.fight_followups, stats.fight_drains);
			rsx_log.notice("UWP: MK9 overdue effects served ahead of off-screen work on %u shallow FIFO turns", stats.fight_redirects);
		}
	}

	// scoped_priority restores normal on destruction, so nesting it would
	// leave a background worker at normal priority for all later compiles.
	struct draw_priority_guard
	{
		const bool promoted;
		explicit draw_priority_guard(bool normal) : promoted(normal)
		{
			if (promoted) thread_ctrl::set_native_priority(0);
		}

		~draw_priority_guard()
		{
			if (promoted) thread_ctrl::set_native_priority(-1);
		}
	};

	static bool guest_draw_pressure()
	{
		return uwp_work::memory_waiters.load(std::memory_order_relaxed) || uwp_pacing::graphics_audio_pressure(get_system_time()) ||
			uwp_pacing::signal_pending() ||
			uwp_diagnostics::paused.load(std::memory_order_relaxed) || uwp_diagnostics::suspended.load(std::memory_order_relaxed) ||
			uwp_diagnostics::event_retries.load(std::memory_order_relaxed);
	}

	static bool optimizer_pressure()
	{
		return uwp_spu::live_active.load(std::memory_order_relaxed) > 1 ||
			uwp_spu::live_pending.load(std::memory_order_relaxed) >= uwp_work::burst_threshold;
	}

	static bool draw_pressure()
	{
		return guest_draw_pressure() || optimizer_pressure();
	}

	bool can_predict_draw()
	{
		if (!g_pipe_compilers || !uwp_work::shared_pool(!g_cfg.video.shader_compiler_threads_count,
			g_num_pipe_compilers, g_pipe_compilers->size())) return false;
		const auto& draws = uwp_work::shared_draws<pipe_compiler::pipe_compiler_job>;
		return !draws.pending() && !draws.running() && !draws.has_prediction() &&
			!uwp_work::busy.load(std::memory_order_relaxed) && !draw_pressure();
	}

	static unsigned draw_assist_delay(unsigned lane, uwp_work::draw_relief& relief, u64 initial_frame)
	{
		// Recheck on the helper, not the submitting RSX thread. The last
		// dispatch can precede the final claim by many seconds.
		const auto probe = rpcs3::utils::g_uwp_app_memory;
		u64 limit = 0;
		const u64 usage = probe ? probe(&limit) : 0;
		if (!usage || limit <= usage) return 500'000;
		const auto available = static_cast<unsigned>((limit - usage) >> 20);
		if (lane >= 4 && available < rpcs3::utils::uwp_compile_gate::headroom_mb) return 500'000;
		const auto delay = uwp_work::assist_delay(lane, available, uwp_work::memory_waiters.load(std::memory_order_relaxed) != 0,
			lane >= 4 && uwp_pacing::graphics_audio_pressure(get_system_time()), true, uwp_work::graphics.queued_calls() >= 16);
		if (delay || lane < 3) return delay;
		const bool mk9 = uwp_impact::tracked(uwp_diagnostics::game_code.load(std::memory_order_relaxed)) &&
			uwp_pacing::active.load(std::memory_order_relaxed);
		if (lane < uwp_work::cold_lane && !mk9 && !uwp_pacing::assist_lbp2.load(std::memory_order_relaxed)) return 0;
		const bool playing = !uwp_diagnostics::paused.load(std::memory_order_relaxed) &&
			!uwp_diagnostics::suspended.load(std::memory_order_relaxed);
		const auto pending = uwp_spu::live_pending.load(std::memory_order_relaxed);
		const auto active = uwp_spu::live_active.load(std::memory_order_relaxed);
		const auto frame = uwp_diagnostics::frame_beat.read();
		const auto now = uwp_diagnostics::millis();
		if (lane >= uwp_work::cold_lane)
		{
			const bool stalled = !playing || uwp_diagnostics::event_retries.load(std::memory_order_relaxed) ||
				(frame > initial_frame && now >= frame && now - frame >= 100);
			if (!uwp_work::borrow_worker(lane, pending, active, uwp_pacing::signal_pending(), stalled))
			{
				uwp_work::graphics.defer();
				return 16'000;
			}
			return 0;
		}
		return relief.delay_us(lane, playing, pending, active, initial_frame, frame, now, uwp_work::graphics, mk9);
	}

	static void wake_draw_workers(unsigned lane, unsigned depth, unsigned running)
	{
		// Only the submitting renderer accesses the group, never a worker
		// during teardown. thread_ctrl::notify latches until the next wait.
		if (g_pipe_compilers->size() < uwp_work::draw_lanes) return;
		const auto workers = g_pipe_compilers->begin();
		if (!depth)
		{
			thread_ctrl::notify(workers[1]); // Only this worker services predictions.
			return;
		}
		thread_ctrl::notify(workers[0]);
		thread_ctrl::notify(workers[1]);
		const bool mk9 = uwp_impact::tracked(uwp_diagnostics::game_code.load(std::memory_order_relaxed));
		for (unsigned i = 2; i < uwp_work::gameplay_workers(mk9); ++i)
			if (uwp_work::wake_helper(i, lane, depth, running, true)) thread_ctrl::notify(workers[i]);
	}
#endif

	pipe_compiler::pipe_compiler()
	{
		// TODO: Initialize workqueue
	}

	pipe_compiler::~pipe_compiler()
	{
		// TODO: Destroy and do cleanup
		m_pipeline_cache = VK_NULL_HANDLE;
	}

	void pipe_compiler::initialize(const vk::render_device* pdev, VkPipelineCache pipeline_cache)
	{
		m_device = pdev;
		m_pipeline_cache = pipeline_cache;
	}

	void pipe_compiler::operator()()
	{
		thread_ctrl::scoped_priority low_prio(-1);

#ifdef RPCS3_UWP
		uwp_work::draw_priority priority;
		uwp_work::draw_relief relief;
		uwp_quit_progress::worker activity;
		const auto initial_frame = uwp_diagnostics::frame_beat.read();
#endif
		const auto run = [&](pipe_compiler_job& job
#ifdef RPCS3_UWP
			, bool promoted = false, uwp_work::draw_flight* flight = nullptr
#endif
		)
		{
#ifdef RPCS3_UWP
			activity.set(uwp_quit_progress::compiling);
#endif
			if (!job.is_graphics_job)
			{
				auto compiled = int_compile_compute_pipe(job.compute_data, job.inputs, job.flags);
				job.callback_func(compiled);
				return;
			}

			if (job.create_info_func)
			{
				auto compiled = int_compile_graphics_pipe(job.create_info_func, job.inputs, {}, job.flags);
				job.callback_func(compiled);
				return;
			}

			auto compiled = [&]
			{
#ifdef RPCS3_UWP
				draw_priority_guard priority_scope(promoted);
				if (job.deferred_shaders[0] && !uwp_work::compile_draw_stages(
					*job.deferred_shaders[0], *job.deferred_shaders[1], job.graphics_modules))
				{
					// Still invoke the job callback so prediction and queue
					// accounting finish. Nothing is published to the draw cache.
					return std::unique_ptr<glsl::program>{};
				}
#endif
				return int_compile_graphics_pipe(job.graphics_data, job.graphics_modules, job.inputs, {}, job.flags
#ifdef RPCS3_UWP
					, job.deferred_shaders[0], job.deferred_shaders[1]
#endif
				);
			}();
			// Cache publication and file I/O always run at background priority.
#ifdef RPCS3_UWP
			// The native guard has unwound, including on failed compilation.
			// A slow shader cache write must not occupy a priority slot.
			if (flight) flight->release_priority();
			activity.set(uwp_quit_progress::callback);
#endif
			job.callback_func(compiled);
		};

		while (thread_ctrl::state() != thread_state::aborting)
		{
#ifdef RPCS3_UWP
			activity.index = m_worker_index.load(std::memory_order_acquire);
			activity.set(uwp_quit_progress::selecting);
#endif
			for (auto&& entry : m_work_queue.pop_all())
			{
				if (thread_ctrl::state() == thread_state::aborting)
				{
					return;
				}

#ifdef RPCS3_UWP
				uwp_work::pipeline_load::running account(m_load);
				auto visible = entry.queued_draw ? s_draws.take() : nullptr;
				ensure(!entry.queued_draw || visible);
				run(visible ? *visible : entry);
#else
				run(entry);
#endif
			}

#ifdef RPCS3_UWP
			auto& draws = uwp_work::shared_draws<pipe_compiler_job>;
			const unsigned lane = m_load.lane.load(std::memory_order_acquire);
			const auto pending = draws.pending();
			const auto game = pending ? uwp_diagnostics::game_code.load(std::memory_order_relaxed) : 0u;
			const bool mk9 = uwp_impact::tracked(game);
			const bool lbp3 = game == 3;
			if (lane < uwp_work::gameplay_workers(mk9) && draws.eligible(lane, pending, true))
			{
				if (thread_ctrl::state() == thread_state::aborting) return;
				if (const auto delay = lane >= 2 ? draw_assist_delay(lane, relief, initial_frame) : 0u)
				{
					// Allow headroom to recover even if no new draws arrive.
					// Mailbox work or an abort interrupts this bounded wait.
					thread_ctrl::wait_on_custom<1>([&](auto& list) { list.template set<0>(m_work_queue); }, delay);
					continue;
				}
				// A low-priority claim under pressure counts for alternation.
				// A lost claim must leave both alternation and cooldown intact.
				const bool lbp2 = game == 2 && uwp_pacing::assist_lbp2.load(std::memory_order_relaxed);
				const bool active = uwp_pacing::active.load(std::memory_order_relaxed);
				const bool candidate = !lane || ((active || mk9 || lbp2 || lbp3) && lane < uwp_work::cold_lane);
				if (candidate)
				{
					priority.pressure = guest_draw_pressure();
					priority.optimizing = optimizer_pressure();
					priority.lbp2 = lbp2;
					priority.shared_live = active;
					const auto frame = uwp_diagnostics::frame_beat.read();
					const auto now = uwp_diagnostics::millis();
					priority.advancing = uwp_work::fight_advancing(active, initial_frame, frame, now);
					priority.loading = mk9 && uwp_work::fight_loading(active, initial_frame, frame, now);
				}
				uwp_work::draw_flight flight;
				if (auto job = draws.take(lane, [] { return get_system_time(); }, candidate ? &priority : nullptr, &flight, true, mk9, lbp3))
				{
					uwp_work::shader_pairs::lease claim(uwp_work::draw_pairs, lane);
					// A single claim, never a private batch. Return to private
					// work and check shutdown and memory before each next draw.
					m_load.reserve();
					uwp_work::pipeline_load::running account(m_load);
					const auto start = mk9 || lbp2 ? get_system_time() : 0;
					run(*job, candidate && priority.normal, &flight);
					if (start)
						uwp_work::dispatch32.finish(get_system_time() - start, candidate && priority.normal,
							candidate && priority.pressure, candidate && priority.optimizing);
					claim.complete();
					if (candidate && priority.normal) priority.finished(get_system_time());
					continue;
				}
			}
			if (lane == 1 && draws.has_prediction())
			{
				if (thread_ctrl::state() == thread_state::aborting) return;
				if (draws.pending()) continue;
				// Recheck admission on the background worker, using the same
				// headroom as the fifth compiler even though this lane is idle.
				if (draws.running() || draw_pressure() || draw_assist_delay(4, relief, initial_frame))
				{
					thread_ctrl::wait_on_custom<1>([&](auto& list) { list.template set<0>(m_work_queue); }, 16'000);
					continue;
				}
				if (auto job = draws.take_prediction())
				{
					uwp_work::prediction_scope background;
					m_load.reserve();
					uwp_work::pipeline_load::running account(m_load);
					run(*job);
				}
				continue;
			}
			// Keep the ordinary immediate notification, but also recheck
			// abort on a bounded timeout if an idle worker missed a wake.
			activity.set(uwp_quit_progress::parked);
			if (thread_ctrl::state() == thread_state::aborting) return;
			thread_ctrl::wait_on_custom<1>([&](auto& list) { list.template set<0>(m_work_queue); }, 100'000);
#else
			thread_ctrl::wait_on(m_work_queue);
#endif
		}
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_compute_pipe(
		const VkComputePipelineCreateInfo& create_info,
		const std::vector<glsl::program_input>& cs_inputs,
		op_flags flags)
	{
		auto program = std::make_unique<glsl::program>(*m_device, create_info, cs_inputs);
		program->link(m_pipeline_cache, flags & SEPARATE_SHADER_OBJECTS);
		return program;
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_graphics_pipe(
		const VkGraphicsPipelineCreateInfo& create_info,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs,
		op_flags flags)
	{
		auto program = std::make_unique<glsl::program>(*m_device, create_info, vs_inputs, fs_inputs);
		program->link(m_pipeline_cache, flags & SEPARATE_SHADER_OBJECTS);
		return program;
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_graphics_pipe(
		const vk::pipeline_props &create_info,
		VkShaderModule modules[2],
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs,
		op_flags flags
#ifdef RPCS3_UWP
		, const glsl::shader* vertex, const glsl::shader* fragment
#endif
	)
	{
#ifdef RPCS3_UWP
		// Includes precompiled module pairs and jobs queued before recovery.
		if (!modules[0] || !modules[1] || m_device->is_lost()) return {};
#endif
		VkPipelineShaderStageCreateInfo shader_stages[2] = {};
		shader_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		shader_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
		shader_stages[0].module = modules[0];
		shader_stages[0].pName = "main";

		shader_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		shader_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		shader_stages[1].module = modules[1];
		shader_stages[1].pName = "main";

		std::vector<VkDynamicState> dynamic_state_descriptors;
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_VIEWPORT);
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_SCISSOR);
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_LINE_WIDTH);
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_BLEND_CONSTANTS);
#ifdef RPCS3_UWP
		if (!g_uwp_static_pipeline_state)
#endif
		{
			dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK);
			dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_STENCIL_WRITE_MASK);
		}
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_STENCIL_REFERENCE);
#ifdef RPCS3_UWP
		if (!g_uwp_static_pipeline_state)
#endif
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_DEPTH_BIAS);

		auto pdss = &create_info.state.ds;
		VkPipelineDepthStencilStateCreateInfo ds2;
		if (g_render_device->get_depth_bounds_support()) [[likely]]
		{
			dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_DEPTH_BOUNDS);
		}
		else if (pdss->depthBoundsTestEnable)
		{
			rsx_log.warning("Depth bounds test is enabled in the pipeline object but not supported by the current driver.");

			ds2 = *pdss;
			pdss = &ds2;
			ds2.depthBoundsTestEnable = VK_FALSE;
		}

		VkPipelineDynamicStateCreateInfo dynamic_state_info = {};
		dynamic_state_info.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamic_state_info.pDynamicStates = dynamic_state_descriptors.data();
		dynamic_state_info.dynamicStateCount = ::size32(dynamic_state_descriptors);

		VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };

		VkPipelineViewportStateCreateInfo vp = {};
		vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		vp.viewportCount = 1;
		vp.scissorCount = 1;

		auto pmss = &create_info.state.ms;
		VkPipelineMultisampleStateCreateInfo ms2;
		ensure(pmss->rasterizationSamples == VkSampleCountFlagBits((create_info.renderpass_key >> 16) & 0xF)); // "Multisample state mismatch!"

		if (pmss->rasterizationSamples != VK_SAMPLE_COUNT_1_BIT || pmss->sampleShadingEnable) [[unlikely]]
		{
			ms2 = *pmss;
			pmss = &ms2;

			if (ms2.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT)
			{
				// Update the sample mask pointer
				ms2.pSampleMask = &create_info.state.temp_storage.msaa_sample_mask;
			}

			if (g_cfg.video.antialiasing_level == msaa_level::none && ms2.sampleShadingEnable)
			{
				// Do not compile with MSAA enabled if multisampling is disabled
				rsx_log.warning("MSAA is disabled globally but a shader with multi-sampling enabled was submitted for compilation.");
				ms2.sampleShadingEnable = VK_FALSE;
			}
		}

		// Rebase pointers from pipeline structure in case it is moved/copied
		VkPipelineColorBlendStateCreateInfo cs = create_info.state.cs;
		cs.pAttachments = create_info.state.att_state;

		VkPipelineRasterizationStateCreateInfo rs = create_info.state.rs;
		VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking_vertex_state{};
		if (flags & USE_LAST_PROVOKING_VERTEX)
		{
			ensure(m_device->get_provoking_vertex_last_support());
			provoking_vertex_state.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT;
			provoking_vertex_state.pNext = rs.pNext;
			provoking_vertex_state.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
			rs.pNext = &provoking_vertex_state;
		}

		VkGraphicsPipelineCreateInfo info = {};
		info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		info.pVertexInputState = &vi;
		info.pInputAssemblyState = &create_info.state.ia;
		info.pRasterizationState = &rs;
		info.pColorBlendState = &cs;
		info.pMultisampleState = pmss;
		info.pViewportState = &vp;
		info.pDepthStencilState = pdss;
		info.stageCount = 2;
		info.pStages = shader_stages;
		info.pDynamicState = &dynamic_state_info;
		info.layout = VK_NULL_HANDLE;
		info.basePipelineIndex = -1;
		info.basePipelineHandle = VK_NULL_HANDLE;
		info.renderPass = vk::get_renderpass(*m_device, create_info.renderpass_key);

#ifdef RPCS3_UWP
		auto cache = m_pipeline_cache;
		VkSpecializationInfo partners[2]{};
		const bool guest_strip = (flags & SEPARATE_SHADER_OBJECTS) &&
			create_info.state.ia.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
		if (guest_strip && !uwp_shader::pair_strip_stages(shader_stages, partners,
			vertex ? vertex->stage_identity() : nullptr, fragment ? fragment->stage_identity() : nullptr))
			cache = VK_NULL_HANDLE;
		auto linked = std::make_unique<glsl::program>(*m_device, info, vs_inputs, fs_inputs);
		linked->link(cache, flags & SEPARATE_SHADER_OBJECTS, guest_strip);
		// CHECK_RESULT can schedule a renderer replacement and return.
		// A non-null C++ wrapper does not imply a valid driver pipeline.
		if (!linked->value() || m_device->is_lost()) return {};
#else
		auto linked = int_compile_graphics_pipe(info, vs_inputs, fs_inputs, flags);
#endif
		return linked;
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_graphics_pipe(
		graphics_pipe_create_callback_t pipe_info_create_fn,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs,
		op_flags flags)
	{
		VkGraphicsPipelineCreateInfo create_info = pipe_info_create_fn();
		return int_compile_graphics_pipe(create_info, vs_inputs, fs_inputs, flags);
	}

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const VkComputePipelineCreateInfo& create_info,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& cs_inputs)
	{
		if (flags & COMPILE_INLINE)
		{
			return int_compile_compute_pipe(create_info, cs_inputs, flags);
		}

#ifdef RPCS3_UWP
		m_load.reserve();
#endif
		m_work_queue.push(create_info, cs_inputs, flags, std::move(callback));
		return {};
	}

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const VkGraphicsPipelineCreateInfo& create_info,
		op_flags flags, callback_t /*callback*/,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs)
	{
		// It is very inefficient to defer this as all pointers need to be saved
		ensure(flags & COMPILE_INLINE, "Asynchronous compilation is not allowed for raw graphics pipeline input");
		return int_compile_graphics_pipe(create_info, vs_inputs, fs_inputs, flags);
	}

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const vk::pipeline_props &create_info,
		VkShaderModule vs,
		VkShaderModule fs,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs
#ifdef RPCS3_UWP
		, uwp_work::demand misses
#endif
	)
	{
		VkShaderModule modules[] = { vs, fs };
		if (flags & COMPILE_INLINE)
		{
			return int_compile_graphics_pipe(create_info, modules, vs_inputs, fs_inputs, flags);
		}

#ifdef RPCS3_UWP
		const unsigned lane = m_load.lane.load(std::memory_order_acquire);
		if (misses && lane < uwp_work::private_lane)
		{
			const auto depth = uwp_work::shared_draws<pipe_compiler_job>.submit(lane, [] { return get_system_time(); },
				std::move(misses), create_info, modules, vs_inputs, fs_inputs, flags, std::move(callback));
			wake_draw_workers(lane, depth, uwp_work::shared_draws<pipe_compiler_job>.running());
			return {};
		}
		m_load.reserve();
		if (misses)
		{
			s_draws.push(std::move(misses), create_info, modules, vs_inputs, fs_inputs, flags, std::move(callback));
			m_work_queue.push(pipe_compiler_job::draw_token{});
			return {};
		}
#endif
		m_work_queue.push(create_info, modules, vs_inputs, fs_inputs, flags, std::move(callback));
		return {};
	}

#ifdef RPCS3_UWP
	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const vk::pipeline_props& create_info,
		glsl::shader* vs,
		glsl::shader* fs,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs,
		uwp_work::demand misses)
	{
		if (flags & COMPILE_INLINE)
		{
			VkShaderModule modules[2]{};
			if (!uwp_work::compile_draw_stages(*vs, *fs, modules)) return {};
			return int_compile_graphics_pipe(create_info, modules, vs_inputs, fs_inputs, flags, vs, fs);
		}

		glsl::shader* shaders[] = { vs, fs };
#ifdef RPCS3_UWP
		const unsigned lane = m_load.lane.load(std::memory_order_acquire);
		if (misses && lane < uwp_work::private_lane)
		{
			const auto depth = uwp_work::shared_draws<pipe_compiler_job>.submit(lane, [] { return get_system_time(); },
				std::move(misses), create_info, shaders, vs_inputs, fs_inputs, flags, std::move(callback));
			wake_draw_workers(lane, depth, uwp_work::shared_draws<pipe_compiler_job>.running());
			return {};
		}
		m_load.reserve();
		if (misses)
		{
			s_draws.push(std::move(misses), create_info, shaders, vs_inputs, fs_inputs, flags, std::move(callback));
			m_work_queue.push(pipe_compiler_job::draw_token{});
			return {};
		}
#endif
		m_work_queue.push(create_info, shaders, vs_inputs, fs_inputs, flags, std::move(callback));
		return {};
	}
#endif

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		graphics_pipe_create_callback_t get_create_info,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs)
	{
		if (flags & COMPILE_INLINE)
		{
			return int_compile_graphics_pipe(get_create_info, vs_inputs, fs_inputs, flags);
		}

#ifdef RPCS3_UWP
		m_load.reserve();
#endif
		m_work_queue.push(std::move(get_create_info), vs_inputs, fs_inputs, flags, std::move(callback));
		return {};
	}

	int decay_num_worker_threads(int num_worker_threads)
	{
		if (num_worker_threads <= 0)
		{
			// Select a conservative but modern default for async pipeline compilation.
			// Older heuristics topped out too early on high-core CPUs and left large
			// shader bursts queued longer than necessary.
			const auto hw_threads = utils::get_thread_count();

			if (hw_threads >= 24)
			{
				num_worker_threads = 12;
			}
			else if (hw_threads >= 16)
			{
				num_worker_threads = 8;
			}
			else if (hw_threads > 12)
			{
				num_worker_threads = 6;
			}
			else if (hw_threads > 8)
			{
				num_worker_threads = 4;
			}
			else if (hw_threads == 8)
			{
				num_worker_threads = 2;
			}
			else
			{
				num_worker_threads = 1;
			}

			rsx_log.notice("Async pipeline compiler auto-selected %d worker(s) for %u host thread(s).",
				num_worker_threads, hw_threads);
		}

		return num_worker_threads;
	}

	void initialize_pipe_compiler(int num_worker_threads, VkPipelineCache pipe_cache)
	{
		num_worker_threads = decay_num_worker_threads(num_worker_threads);

		ensure(num_worker_threads >= 1);
		ensure(g_render_device); // "Cannot initialize pipe compiler before creating a logical device"

		// Create the shared pipeline cache
		if (!pipe_cache)
		{
			VkPipelineCacheCreateInfo drv_cache_info{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
#ifdef RPCS3_UWP
			g_compiler_index = 0;
			g_uwp_pipelines_created = 0;
			uwp_work::graphics.reset();
			uwp_work::draw_pairs.reset();
			std::erase_if(g_pending_writes, [](const pending_write& entry)
			{
				return static_cast<thread_state>(*entry.worker) == thread_state::finished;
			});
			VkPhysicalDeviceProperties device{};
			vkGetPhysicalDeviceProperties(g_render_device->gpu(), &device);
			const auto paths = uwp_shader::driver_paths(fs::get_config_dir(), fs::get_cache_dir(), g_uwp_pipeline_cache_path, device,
				[](std::string_view path, auto& key)
				{
					return mbedtls_sha256_ret(reinterpret_cast<const u8*>(path.data()), path.size(), key.data(), 0) == 0;
				});
			const std::string local = paths.empty() ? std::string{} : paths.front();
			bool pending = false;
			for (const auto& entry : g_pending_writes)
				pending |= entry.path == g_uwp_pipeline_cache_path || (!local.empty() && entry.local == local);
			if (pending)
				rsx_log.warning("UWP: a previous cache write is pending for this game, skipping saves this run");
			auto state = pending || g_uwp_pipeline_cache_path.empty() ? std::shared_ptr<cache_save_state>{}
				: std::make_shared<cache_save_state>(g_uwp_pipeline_cache_path, local);
			if (!uwp_shader::restore_driver_cache(paths, g_uwp_pipeline_cache_path,
				[](const std::string& path, std::int64_t& mtime)
				{
					fs::stat_t stamp{};
					if (!fs::get_stat(path, stamp) || stamp.is_directory || stamp.is_symlink) return false;
					mtime = stamp.mtime;
					return true;
				}, [&](const auto& path, auto limit)
				{ return uwp_load_pipeline_cache(path, limit, state.get(), device); }))
			{
				rsx_log.notice("UWP: starting with an empty pipeline cache");
				if (vkCreatePipelineCache(*g_render_device, &drv_cache_info, nullptr, &g_pipeline_cache) != VK_SUCCESS)
					g_pipeline_cache = VK_NULL_HANDLE;
			}

			if (!pending && g_pipeline_cache && !g_uwp_pipeline_cache_path.empty())
			{
				g_cache_state = std::move(state);
				g_cache_state->generation = (g_saver_generation.fetch_add(16) + 16) & ~15u;
				uwp_diagnostics::saver_phase.store(g_cache_state->generation, std::memory_order_relaxed);
				g_cache_state->set_phase(uwp_saver_waiting);

				// Save after a quiet interval. Delay snapshots during heavy scene changes.
				g_uwp_cache_saver = std::make_unique<cache_worker>("VK Pipeline Cache Saver", [owner = g_cache_state]()
				{
					auto& session = *owner;
					u64 saved = session.saved.load(), seen = saved, last_save = get_system_time();
					const u64 started = last_save;
					u64 last_check = get_system_time();
					auto last_frame = uwp_diagnostics::frames.load(std::memory_order_relaxed);
					unsigned deferrals = 0;
					uwp_pacing::cache_read_window reads;

					while (thread_ctrl::state() != thread_state::aborting)
					{
						// Checked every 250 ms instead of one 10 s wait: a 50 Cent stop on .77 waited over 12.9 s
						// for an idle saver (no new pipeline since its last save), past its own 10 s timeout.
						thread_ctrl::wait_for(250'000);

						if (thread_ctrl::state() == thread_state::aborting)
							break;

						const auto tick = get_system_time();
						reads.poll(tick);
						if (tick - last_check < 10'000'000)
							continue;

						last_check = tick;

						const u64 now_count = g_uwp_pipelines_created;
						const bool quiet = now_count == seen;
						seen = now_count;

						// A saver can spend minutes on one write. Do not force a
						// second snapshot during a live compilation burst or a
						// video stall just because a timer expired.
						const auto frames = uwp_diagnostics::frames.load(std::memory_order_relaxed);
						const auto delivered = frames - last_frame;
						last_frame = frames;
						if (delivered && uwp_diagnostics::shutdown_step.load(std::memory_order_relaxed) == uwp_diagnostics::exit_step::running &&
							uwp_work::save_due(now_count != saved, quiet, false, get_system_time() - last_save))
						{
							if (!reads.ready(last_check, last_save) || uwp_pacing::graphics_audio_pressure(last_check) ||
								!uwp_capture_allowed(last_check - started) ||
								!uwp_diagnostics::allow_snapshot(delivered, deferrals, uwp_diagnostics::millis(),
								uwp_diagnostics::frame_beat.read(), uwp_diagnostics::burst_beat.read()))
							{
								uwp_diagnostics::save_delays.fetch_add(1, std::memory_order_relaxed);
								continue;
							}
							uwp_save_pipeline_cache(session, true);
							session.set_phase(uwp_saver_waiting);
							// A busy driver can decline the snapshot. Keep dirty data eligible.
							saved = session.saved.load();
							last_save = get_system_time();
						}
					}
				});
			}
#else
			vkCreatePipelineCache(*g_render_device, &drv_cache_info, nullptr, &g_pipeline_cache);
#endif
		}
		else
		{
			g_pipeline_cache = pipe_cache;
		}

		// Create the thread pool
		g_pipe_compilers = std::make_unique<named_thread_group<pipe_compiler>>("RSX.W", num_worker_threads);
		g_num_pipe_compilers = num_worker_threads;

		// Initialize the workers. At least one inline compiler shall exist (doesn't actually run)
#ifdef RPCS3_UWP
		unsigned worker_index = 0;
#endif
		for (pipe_compiler& compiler : *g_pipe_compilers.get())
		{
#ifdef RPCS3_UWP
			compiler.set_worker_index(worker_index++);
#endif
			compiler.initialize(g_render_device, g_pipeline_cache);
		}
	}

	void resize_pipe_compiler(int num_worker_threads)
	{
		num_worker_threads = decay_num_worker_threads(num_worker_threads);
		if (static_cast<u32>(num_worker_threads) <= g_pipe_compilers->size())
		{
			// Just lie about how many compilers we have
			g_num_pipe_compilers = num_worker_threads;
			return;
		}

		// We need a bigger thread pool. Very unlikely but provided for correctness.
		g_pipe_compilers.reset();
#ifdef RPCS3_UWP
		// All workers have joined. Discard unclaimed jobs before the next pool.
		pipe_compiler::clear_draw_queue();
#endif
		g_num_pipe_compilers = 0;

		initialize_pipe_compiler(num_worker_threads, g_pipeline_cache);
	}

	void destroy_pipe_compiler()
	{
		if (g_pipe_compilers)
		{
			// Abort all workers first, otherwise each worker is only aborted when it is joined, while the others keep compiling.
			for (auto& thread : *g_pipe_compilers)
			{
				thread = thread_state::aborting;
			}
		}

#ifdef RPCS3_UWP
		// Stop the saver before joining, so it cannot begin new work
		// while the render thread is waiting for a compiler. No live
		// device users are detached. All workers still join before reset.
		if (g_uwp_cache_saver) *g_uwp_cache_saver = thread_state::aborting;
		if (g_pipe_compilers)
		{
			for (unsigned i = g_pipe_compilers->size(); i; --i)
			{
				uwp_quit_progress::mark(uwp_quit_progress::workers, i);
				uwp_diagnostics::at(uwp_diagnostics::lane::cache, uwp_diagnostics::unit::pipeline, 56, __LINE__ + 1);
				g_pipe_compilers->begin()[i - 1] = thread_state::finished;
			}
		}
		uwp_quit_progress::mark(uwp_quit_progress::queues);
#endif
		g_pipe_compilers.reset();
#ifdef RPCS3_UWP
		// All workers have joined. Discard unclaimed jobs before the next pool.
		pipe_compiler::clear_draw_queue();
#endif

#ifdef RPCS3_UWP
		if (g_uwp_cache_saver)
		{
			auto& session = *g_cache_state;
			uwp_quit_progress::mark(uwp_quit_progress::saver);
			const u64 stop_start = get_system_time();
			{
				uwp_diagnostics::at(uwp_diagnostics::lane::cache, uwp_diagnostics::unit::pipeline, 57, __LINE__ + 1);
				std::lock_guard lock(session.capture);
				session.stopping = true;
			}
			const u32 phase = session.phase;
			rsx_log.notice("UWP: stopping the pipeline cache saver (%s for %.0f ms)", uwp_saver_phase_name(phase), (stop_start - session.since) / 1000.);

			// A file write on the USB drive can hang for minutes (969 s in GTA V, 173 s+ in a Portal 2 stop
			// that the player then ended from Xbox Home). Give it 2 s, then let it finish in the background:
			// it only uses its own copies by then, and the tmp file + rename keeps the old cache intact if
			// the app ends first.
			const auto in_file_io = [&session] { const u32 p = session.phase; return p >= uwp_saver_checking; };
			while (in_file_io() && get_system_time() - stop_start < 2'000'000)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));

			bool left_running = false;
			if (in_file_io())
			{
				rsx_log.warning("UWP: the pipeline cache saver is stuck %s (%.0f ms), leaving it to finish in the background",
					uwp_saver_phase_name(session.phase), (get_system_time() - session.since) / 1000.);
				g_pending_writes.push_back({session.path, session.local, std::move(g_uwp_cache_saver)});
				left_running = true;
			}
			else
			{
				g_uwp_cache_saver.reset();
			}

			if (const u64 took = get_system_time() - stop_start; took >= 1'000'000)
				rsx_log.warning("UWP: the pipeline cache saver took %.0f ms to stop", took / 1000.);

			uwp_quit_progress::mark(uwp_quit_progress::final_snapshot);
			if (g_pipeline_cache && g_uwp_pipelines_created != session.saved)
			{
				if (!left_running)
				{
					uwp_diagnostics::at(uwp_diagnostics::lane::cache, uwp_diagnostics::unit::pipeline, 58, __LINE__ + 1);
					uwp_save_pipeline_cache(session);
				}
				else if (!session.local.empty() && g_pending_writes.size() < 4)
				{
					// A stale background snapshot can miss an entire cutscene. Freeze
					// the newest blob while the device still exists, then try a local
					// commit off-thread. The original writer must relinquish the local
					// write lock first. Never wait on that lock or touch its scratch file.
					session.superseded.store(true);
					auto bytes = std::make_shared<std::vector<u8>>();
					uwp_snapshot(*bytes, driver_cache::max_file);
					if (!bytes->empty())
					{
						auto rescue = std::make_shared<cache_save_state>(session.path, session.local);
						g_pending_writes.push_back({session.path, session.local, std::make_unique<cache_worker>("VK Last Snapshot", [rescue, bytes]()
						{
							u64 wrote = 0;
							const bool ok = uwp_commit_pipeline_cache(*rescue, *bytes, true, wrote);
							rsx_log.notice("UWP: last local pipeline snapshot %s (%u KB)", ok ? "saved" : "deferred", bytes->size() >> 10);
						})});
					}
				}
			}
			uwp_diagnostics::saver_phase.store(0, std::memory_order_relaxed);
			g_cache_state.reset();
		}
		uwp_quit_progress::mark(uwp_quit_progress::destroy_cache);
		g_num_pipe_compilers = 0;
		g_compiler_index = 0;
		g_uwp_pipelines_created = 0;
#endif

		if (g_pipeline_cache)
		{
			vkDestroyPipelineCache(*g_render_device, g_pipeline_cache, nullptr);
			g_pipeline_cache = VK_NULL_HANDLE;
		}
	}

#ifdef RPCS3_UWP
	pipe_compiler* get_pipe_compiler(uwp_rsx::pipeline_burst* burst)
#else
	pipe_compiler* get_pipe_compiler()
#endif
	{
		ensure(g_pipe_compilers);
#ifdef RPCS3_UWP
		auto* const workers = g_pipe_compilers->begin();
		const auto start = static_cast<u32>(g_compiler_index++);
		const auto active = static_cast<u32>(g_num_pipe_compilers);
		// Automatic mode drops from eight preload workers to two at game
		// startup. Enroll the primary, ordinary and burst workers here, and
		// only once their device and cache have both been initialized.
		const bool shared = burst && uwp_work::shared_pool(!g_cfg.video.shader_compiler_threads_count,
			active, g_pipe_compilers->size());
		if (shared && workers[0].m_load.lane.load(std::memory_order_relaxed) == uwp_work::private_lane)
		{
			for (unsigned i = 0; i < uwp_work::draw_lanes; ++i)
				workers[i].m_load.lane.store(i, std::memory_order_release);
		}
		const auto load = [workers, shared](u32 i)
		{
			const auto waiting = shared ? uwp_work::shared_draws<pipe_compiler::pipe_compiler_job>.assigned(i) : 0u;
			return waiting + workers[i].m_load.count.load(std::memory_order_relaxed);
		};
		const auto index = burst
			? burst->select(start, active, static_cast<u32>(g_pipe_compilers->size()),
				!g_cfg.video.shader_compiler_threads_count, load)
			: uwp_work::least_loaded(start, active, load);
		return workers + index;
#else
		int thread_index = g_compiler_index++;

		return g_pipe_compilers.get()->begin() + (thread_index % g_num_pipe_compilers);
#endif
	}
}
