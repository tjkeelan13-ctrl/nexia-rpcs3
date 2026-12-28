// RPCS3 UWP shell for Xbox Series X|S Dev Mode.
//
// On launch it sets up RPCS3's folders in the app's LocalState and shows the controller
// menu (uwp_frontend.cpp): game list, firmware installer, settings. An empty
// LocalState/autoboot file skips the menu and boots the first program in LocalState/boot/
// (or the bundled test ELF) like the earlier test builds, or the XMB if it contains "xmb".
// RPCS3.log goes to LocalState/rpcs3.
// While a game boots or runs the screen shows its frames, or a status color when there are
// none: blue = booting/running, green = exited cleanly, red = boot failed or fatal error.

#include "stdafx.h"
#include <algorithm>
#include <shared_mutex>
#include <winsock2.h>
#include "winrt_min.h"
#include "uwp_frontend.h"
#include "uwp_disc_install.h"
#include "uwp_firmware.h"
#include "uwp_diagnostics.h"
#include "uwp_rsx_transfer.h"
#include "uwp_rsx_protection.h"
#include "uwp_rsx_inputs.h"
#include "uwp_scanout.h"
#include "uwp_heap_guard.h"
#include "uwp_xmb.h"
#include "uwp_spu_cache.h"
#include "uwp_spirv_cache.h"
#include "uwp_cache_compat.h"
#include "uwp_cache_inputs.inc"
#include "rpcs3_version.h"
#include "uwp_ready_draw.h"
#include "uwp_ppu_startup.h"
#include "uwp_compile_work.h"
#include "uwp_scene_prediction.h"
#include "uwp_couch.h"
#include "uwp_lbp_rejoin.h"
#include "uwp_frame_timing.h"
#include "uwp_present.h"
#include "uwp_shell_recovery.h"
#include "uwp_guest_progress.h"
#include "uwp_loading_probe.h"
#include "uwp_stall_calls.h"
#include "uwp_transition_semaphore.h"
#include "uwp_queue_trace.h"
#include "uwp_error_classes.h"
#include "uwp_polling_audio.h"
#include "uwp_cube_cache.h"
#include "uwp_guest_trace.h"
#include "Emu/RSX/uwp_rsx_sampler.h"
#include "uwp_output.h"
#include "uwp_clarity.h"
#include "uwp_spu_images.h"
#include "uwp_audio.h"
#include "uwp_recovery.h"
#include "uwp_source_timing.h"
#include "uwp_pacing.h"
#include "uwp_yield.h"
#include "uwp_localized.h"
#include "uwp_storage.h"
#include "uwp_game_location.h"
#include "uwp_xaml.h"

#include "Emu/System.h"
#include "Crypto/unpkg.h"
#include "Loader/ISO.h"
#include "Emu/system_config.h"
#include "Emu/system_utils.hpp"
#include "Emu/vfs_config.h"
#include "Emu/system_progress.hpp"
#include "Emu/VFS.h"
#include "Emu/Cell/PPUAnalyser.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/lv2/sys_sync.h"
#include "Emu/emu_callbacks.h"
#include "Emu/IdManager.h"
#include "Emu/RSX/Core/RSXRendererFactory.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/VK/VKGSRender.h"
#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/Cell/Modules/cellOskDialog.h"
#include "Emu/Cell/Modules/cellSaveData.h"
#include "Emu/Cell/Modules/cellSysutil.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlay_save_dialog.h"
#include "uwp_manual_save.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Emu/Io/Null/null_camera_handler.h"
#include "Emu/Io/Null/null_music_handler.h"
#include "Emu/Io/Null/NullKeyboardHandler.h"
#include "Emu/Io/Null/NullMouseHandler.h"
#include "Emu/Io/KeyboardHandler.h"
#include "Emu/Io/MouseHandler.h"
#include "Emu/Audio/AudioBackend.h"
#include "Emu/Audio/Null/NullAudioBackend.h"
#include "Emu/Audio/Null/null_enumerator.h"
#include "Emu/Audio/XAudio2/XAudio2Backend.h"
#include "uwp_input.h"
#include "Input/pad_thread.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"
#include "util/logs.hpp"
#include "util/sysinfo.hpp"
#include "util/video_source.h"
#include "Utilities/date_time.h"
#include "Emu/RSX/Overlays/overlay_message.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include <stb_image_write.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include <unordered_map>
#include <d3d11_1.h>
#include <dxgi1_3.h>

LOG_CHANNEL(vk_drv_log, "DZN");
extern "C" void uwp_heap_guard_open_log(const wchar_t* path);
extern "C" void uwp_lazy_report(char* out, size_t size);
extern "C" void (*uwp_vkshim_log)(const char* where, const char* text);
LOG_CHANNEL(sys_log, "SYS");

extern std::string g_android_executable_dir;
extern std::string g_android_config_dir;
extern std::string g_android_cache_dir;
extern void ppu_precompile(std::vector<std::string>& dir_queue, std::vector<ppu_module<lv2_obj>*>* loaded_modules, bool is_fast_compilation);
extern thread_local bool g_ppu_precompile_prx_only;

extern u32 g_uwp_desc_pool_max; // VKProgramPipeline.cpp
extern bool g_uwp_deferred_shader_compile; // VKProgramPipeline.cpp
extern u32 g_uwp_pipeline_limit; // VKPresent.cpp
extern bool g_uwp_static_pipeline_state; // VKPipelineCompiler.cpp
extern bool g_uwp_pso_library; // VKPipelineCompiler.cpp
extern "C" void* uwp_lazy_lookup(const wchar_t* dll, const char* name); // uwp_lazyresolve.c
namespace rsx { extern u32 g_uwp_rsx_idle_sleep_us; extern bool g_uwp_fifo_partial_line, g_uwp_fifo_retry_cap; } // RSXFIFO.cpp
namespace rsx { extern atomic_t<u64> g_uwp_mem_poll_at_us, g_uwp_mem_poll_max_us; } // RSXThread.cpp
namespace vk { extern bool g_uwp_async_present_copy; } // VKCommandStream.cpp
extern u64 g_uwp_usleep_spin_us; // lv2.cpp
extern bool g_uwp_um_wait; // lv2.cpp
extern u32 g_uwp_spu_llvm_workers; // SPUCommonRecompiler.cpp
extern std::string g_uwp_config_override_path; // System.cpp
namespace pad { extern void (*g_uwp_open_pause_menu)(); } // pad_thread.cpp

namespace
{
	enum class shell_state : u32
	{
		booting,
		running,
		finished,
		failed,
	};

	atomic_t<shell_state> g_state{shell_state::booting};

	// Latest frame from the Vulkan renderer, picked up by the UI thread.
	std::mutex g_frame_mutex;
	uwp_pacing::transition_probe g_transition_probe; // protected by g_frame_mutex
	uwp_timing::meter g_frame_timing; // protected by g_frame_mutex
	uwp_guest_trace::recorder g_guest_trace; // same mutex; no file I/O while held
	u64 g_trace_generation = 0;
	decltype(uwp_pacing::yield_snapshot()) g_yield_start{}, g_yield_delta{};
	uwp_pacing::assist_sample g_assist_start{}, g_assist_delta{}; // same mutex
	struct optimizer_sample
	{
		u32 queued{}, optimized{}, stalls{}, waiting{};
	};
	optimizer_sample g_optimizer_start{}, g_optimizer_delta{};
	optimizer_sample read_optimizer()
	{
		return {uwp_diagnostics::spu_queued.load(), uwp_diagnostics::spu_optimized.load(),
			uwp_work::memory_stalls.load(), uwp_work::memory_waiters.load()};
	}
	std::condition_variable g_frame_ready;
	// First fatal log line since the last boot, shown on the error screen (guarded by g_frame_mutex).
	std::string g_fatal_text;
	void start_background_precompile(u32 ticks);
	void report_stall();
	void flush_completed_trace();
	bool start_autotest();
	void run_autotest();
	// Triple buffer: the emulator fills g_frame_spare without the lock and swaps it into
	// g_frame_pixels; the render loop swaps that out into its own buffer, so neither side
	// holds the lock during an 8 MB copy.
	std::vector<u8> g_frame_pixels, g_frame_spare;
	std::mutex g_frame_spare_mutex; // only the emulator side; guards g_frame_spare
	u32 g_frame_width = 0, g_frame_height = 0;
	bool g_frame_clarity = false; // Same serial and lock as g_frame_pixels.
	std::atomic<u32> g_filtered_frames{}; // Monotonic across launches, sampled as a delta.
	u64 g_frame_serial = 0;
	// Updated under g_frame_mutex. The parked display and the UI may
	// also check for a stop without touching the frame or taking a lock.
	std::atomic<u64> g_display_generation{};

	void save_screenshot(std::vector<u8> data, u32 width, u32 height, bool is_bgra);

	// Stand-in for the desktop game window: fixed size, no native handle. The Vulkan
	// renderer presents through swapchain_UWP, which calls uwp_present_frame().
	class uwp_gs_frame final : public GSFrameBase
	{
	public:
		void close() override {}
		void reset() override {}
		bool shown() override { return true; }
		void hide() override {}
		void show() override {}
		void toggle_fullscreen() override {}
		// No native window, so it fits any backend: report the current one so it is always reused.
		video_renderer renderer() const override { return rsx::resolve_render_backend_type(g_cfg.video.renderer); }

		void delete_context(draw_context_t) override {}
		draw_context_t make_context() override { return nullptr; }
		void set_current(draw_context_t) override {}
		void flip(draw_context_t, bool) override {}
		int client_width() override { return uwp_output::active.width; }
		int client_height() override { return uwp_output::active.height; }
		f64 client_display_rate() override { return 60.0; }
		bool has_alpha() override { return false; }

		display_handle_t handle() const override { return nullptr; }

		bool can_consume_frame() const override { return false; }
		void present_frame(std::vector<u8>&&, u32, u32, u32, bool) const override {}
		void take_screenshot(std::vector<u8>&& data, u32 width, u32 height, bool is_bgra) override
		{
			std::thread([data = std::move(data), width, height, is_bgra]() mutable { save_screenshot(std::move(data), width, height, is_bgra); }).detach();
		}

		void update_title(double) override {}
	};

	// The emulator thread plays the role of desktop RPCS3's Qt main thread: requests from
	// other threads are queued and run by its loop, never on the requesting thread (the
	// emulation join thread would otherwise wait on itself during shutdown).
	DWORD g_main_thread_id = 0;
	std::mutex g_main_queue_mutex;
	std::deque<std::pair<std::function<void()>, atomic_t<u32>*>> g_main_queue;

	void run_main_thread_queue()
	{
		while (true)
		{
			std::pair<std::function<void()>, atomic_t<u32>*> item;
			{
				std::lock_guard lock(g_main_queue_mutex);
				if (g_main_queue.empty())
					return;
				item = std::move(g_main_queue.front());
				g_main_queue.pop_front();
			}

			item.first();
			if (item.second)
			{
				*item.second = true;
				item.second->notify_one();
			}
		}
	}
	std::string g_local_dir; // LocalState, with trailing slash
	std::string g_storage_root; // folder on the big drive chosen by choose_cache_dir ("E:/RPCS3/"), empty = LocalState

	// The pause menu's Screenshot: a PNG next to the caches on the big drive (E:/RPCS3/screenshots/<title id>/),
	// where a PC can read it, or in LocalState without one. Called on a thread of its own.
	void save_screenshot(std::vector<u8> data, u32 width, u32 height, bool is_bgra)
	{
		if (data.size() < usz{width} * height * 4)
			return;
		u32* px = reinterpret_cast<u32*>(data.data());
		for (usz i = 0, n = usz{width} * height; i < n; i++)
			px[i] = (is_bgra ? ((px[i] & 0xFF) << 16) | (px[i] & 0xFF00) | ((px[i] >> 16) & 0xFF) : px[i]) | 0xFF000000;

		const std::string id = Emu.GetTitleID();
		const std::string dir = (g_storage_root.empty() ? g_local_dir : g_storage_root) + "screenshots/" + (id.empty() ? std::string() : id + "/");
		const std::string path = dir + (id.empty() ? "" : id + "_") + date_time::current_time_narrow<'_'>() + ".png";
		std::vector<u8> png;
		const bool encoded = fs::create_path(dir) && stbi_write_png_to_func([](void* ctx, void* bytes, int size)
		{
			auto& out = *static_cast<std::vector<u8>*>(ctx);
			out.insert(out.end(), static_cast<u8*>(bytes), static_cast<u8*>(bytes) + size);
		}, &png, static_cast<int>(width), static_cast<int>(height), 4, data.data(), static_cast<int>(width * 4));
		if (!encoded || !fs::write_file(path, fs::rewrite, png))
		{
			sys_log.error("UWP: could not save the screenshot to %s (%s)", path, fs::g_tls_error);
			rsx::overlays::queue_message(std::string("Couldn't save the screenshot"));
			return;
		}
		sys_log.success("UWP: screenshot saved to %s (%ux%u, %u KB)", path, width, height, png.size() >> 10);
		rsx::overlays::queue_message(std::string("Screenshot saved to " + path));
	}

	bool save_storage_path(const std::string& path, const std::string& value)
	{
		fs::pending_file out(path);
		return out.file && uwp_storage::write_all(out.file, value.data(), value.size()) && out.commit();
	}

	// The emulator also creates an empty directory structure on first boot.
	// Look for an installed title or a save before following a moved library.
	bool has_ps3_library(const std::string& hdd)
	{
		if (fs::is_symlink(fs::get_parent_dir(hdd)) || fs::is_symlink(hdd.substr(0, hdd.size() - 1)) ||
			!fs::is_dir(hdd + "home") || !fs::is_dir(hdd + "game") ||
			fs::is_symlink(hdd + "home") || fs::is_symlink(hdd + "game")) return false;

		for (const auto& user : fs::dir(hdd + "home/"))
		{
			if (!user.is_directory || user.is_symlink || user.name.size() != 8 ||
				user.name.find_first_not_of("0123456789") != std::string::npos) continue;
			const auto profile = hdd + "home/" + user.name + "/";
			if (!fs::is_file(profile + "localusername") && !fs::is_dir(profile + "savedata")) continue;
			for (const auto& save : fs::dir(profile + "savedata/"))
			{
				if (save.is_directory && !save.is_symlink && save.name != "." && save.name != "..") return true;
			}
			for (const auto& title : fs::dir(hdd + "game/"))
			{
				if (title.is_directory && !title.is_symlink && title.name.size() == 9 &&
					fs::is_file(hdd + "game/" + title.name + "/PARAM.SFO")) return true;
			}
		}
		return false;
	}

	// Select the PS3 disk before choosing a cache. A stale cache on developer
	// storage must never redirect a moved USB library back to D:.
	std::string choose_cache_dir(const std::string& selected_hdd)
	{
		g_android_cache_dir = g_local_dir + "rpcs3/cache/";
		std::string note;
		fs::device_stat st{};
		if (fs::statfs(g_local_dir, st))
			note = fmt::format("LocalState %llu MB free of %llu MB", st.avail_free >> 20, st.total_size >> 20);

		std::string override_dir;
		if (fs::file f{g_local_dir + "storage"})
		{
			override_dir = fmt::trim(f.to_string(), " \t\r\n");
			if (override_dir == "local")
				return note + "; cache in LocalState (LocalState/storage says local)";
			if (!override_dir.empty() && override_dir.back() != '/' && override_dir.back() != '\\')
				override_dir += '/';
		}

		const std::string marker = g_local_dir + "cache_home";
		std::string preferred;
		if (fs::file f{marker})
			preferred = fmt::trim(f.to_string(), " \t\r\n");
		std::string candidate = override_dir;
		if (candidate.empty())
		{
			// Explicit cache overrides still win. For an automatic selection,
			// only reuse a known mount, never probe unrelated system drives.
			constexpr std::string_view suffix = "dev_hdd0/";
			if (selected_hdd.ends_with(suffix) && selected_hdd.substr(1) == ":/RPCS3/dev_hdd0/")
				candidate = selected_hdd.substr(0, selected_hdd.size() - suffix.size());
			else if (selected_hdd.empty() && !preferred.empty() && preferred.front() > 'E' &&
				preferred.front() <= 'Z' && preferred.substr(1) == ":/RPCS3/" && fs::is_dir(preferred + "dev_hdd0/home"))
				candidate = preferred;
			else
				candidate = uwp_game_location::usb_data;

			const std::string root = candidate.substr(0, 3);
			if (root.front() == g_local_dir.front() || !fs::is_dir(root) ||
				!fs::statfs(root, st) || st.avail_free <= (2ull << 30) ||
				(!selected_hdd.empty() && !fs::is_dir(selected_hdd + "home")))
				return note + "; PS3 drive unavailable or low on space, cache in LocalState";
		}

		{
			const std::string dir = candidate + "cache/";
			if (!fs::create_path(dir))
				return note + "; cache folder unavailable, cache in LocalState";
			// A private temporary file avoids overwriting an existing file on the user's drive.
			fs::pending_file probe(dir + "write_test");
			if (!uwp_storage::write_all(probe.file, "ok", 2))
			{
				return note + "; cache write failed on " + dir + ", cache in LocalState";
			}
			g_android_cache_dir = dir;
			g_storage_root = candidate;
			rpcs3::utils::g_uwp_savestates_dir = candidate + "savestates/";
			if (override_dir.empty() && preferred != candidate && !save_storage_path(marker, candidate))
				note += "; could not remember cache drive";
			return note + "; cache on " + dir;
		}
	}

	// Shown as a loading screen while place_hdd moves dev_hdd0 (the menu is not up yet).
	atomic_t<bool> g_hdd_moving{false};
	atomic_t<u64> g_hdd_moved_bytes{0};

	// Copies every file under src to the same place under dst, keeping a file already in dst
	// unless the one in src is newer. Each file is copied to a .part name and renamed when
	// complete, so a move cut off midway never leaves a half file that looks finished.
	// Returns false at the first file that cannot be copied.
	bool copy_tree(const std::string& src, const std::string& dst, u64& files, u64& bytes)
	{
		if (!fs::create_path(dst))
		{
			sys_log.error("UWP: cannot create %s (%s)", dst, fs::g_tls_error);
			return false;
		}

		for (const auto& entry : fs::dir(src))
		{
			if (entry.name == "." || entry.name == "..")
				continue;

			if (entry.is_directory)
			{
				if (!copy_tree(src + entry.name + "/", dst + entry.name + "/", files, bytes))
					return false;
				continue;
			}

			fs::stat_t have{};
			if (fs::get_stat(dst + entry.name, have) && !have.is_directory && have.mtime >= entry.mtime)
				continue;

			const std::string part = dst + entry.name + ".rpcs3part";
			if (!fs::copy_file(src + entry.name, part, true) || !fs::rename(part, dst + entry.name, true))
			{
				sys_log.error("UWP: cannot copy %s%s to %s (%s)", src, entry.name, dst, fs::g_tls_error);
				fs::remove_file(part);
				return false;
			}

			files++;
			if ((bytes >> 30) != ((bytes + entry.size) >> 30))
				sys_log.always()("UWP: moving dev_hdd0: %llu MB so far", (bytes + entry.size) >> 20);
			bytes += entry.size;
			g_hdd_moved_bytes += entry.size;
		}

		return true;
	}

	// The PS3 hard drive (dev_hdd0: installed games, game data, saves, licenses) used to live in
	// LocalState like the rest of the config. LocalState shares a nearly full volume on the Xbox
	// (2 MB free in the user's log), so games died with "Not enough space on the device" as soon
	// as they wrote game data. dev_hdd0 now lives on the big drive next to the cache (moved there
	// once from LocalState, newer files win) and LocalState/hdd_home remembers where. Without that
	// drive games and package installs are refused (g_no_storage) rather than run from LocalState;
	// LocalState/storage "local" allows LocalState on purpose. dev_hdd1 (a scratch cache) follows
	// the cache drive. The mounts are written to vfs.yml, which Emu.Init reads on every boot.
	std::string g_no_storage;
	std::string place_hdd(const std::string& remembered, std::string home)
	{
		const std::string local_hdd0 = g_android_config_dir + "dev_hdd0/";
		const std::string local_hdd1 = g_android_config_dir + "dev_hdd1/";
		const std::string home_file = g_local_dir + "hdd_home";
		bool local_wanted = false; // LocalState/storage says "local"
		if (fs::file f{g_local_dir + "storage"})
			local_wanted = fmt::trim(f.to_string(), " \t\r\n") == "local";

		if (home.empty() && !g_storage_root.empty())
			home = g_storage_root + "dev_hdd0/";

		std::string note;
		bool use_home = !home.empty();
		const bool initialized = use_home && fs::is_dir(home + "home");
		if (use_home && uwp_game_location::missing_home(home, fs::is_dir(home.substr(0, 3)),
			initialized || remembered.empty()))
		{
			note = fmt::format("dev_hdd0 is on %s, which is not connected", home);
			use_home = false;
		}
		else if (!use_home)
		{
			note = "no drive with 2 GB free for dev_hdd0";
		}

		// A disconnected boot can leave a blank profile in LocalState. Never
		// merge it into an existing library or overwrite the user's profiles.
		const std::string copy_marker = g_local_dir + "hdd_copy_target";
		bool resume_copy = false;
		if (fs::file f{copy_marker})
			resume_copy = f.to_string() == home;
		if (use_home && (!initialized || resume_copy) && fs::is_dir(local_hdd0))
		{
			u64 files = 0, bytes = 0;
			sys_log.always()("UWP: moving dev_hdd0 from LocalState to %s", home);
			g_hdd_moving = true;
			const bool copied = (resume_copy || save_storage_path(copy_marker, home)) &&
				copy_tree(local_hdd0, home, files, bytes);
			g_hdd_moving = false;
			if (copied)
			{
				fs::remove_file(copy_marker);
				fs::remove_all(local_hdd0, true, true);
				note = fmt::format("moved dev_hdd0 from LocalState to %s (%llu files, %llu MB)", home, files, bytes >> 20);
			}
			else
			{
				note = fmt::format("could not move dev_hdd0 to %s (see above)", home);
				use_home = false;
			}
		}

		if (use_home && !initialized && !fs::create_path(home + "home/"))
		{
			note = "Unable to prepare the PS3 home folder on " + home;
			use_home = false;
		}
		if (use_home && home != remembered && !save_storage_path(home_file, home))
		{
			note = "Unable to remember the PS3 game drive";
			use_home = false;
		}

		if (!use_home && !local_wanted)
		{
			g_no_storage = "Connect your USB game drive and restart Nexia. USB defaults to E:.";
			if (!home.empty())
				g_no_storage += "\n\nCheck the PS3 folder and free space at " + home;
		}

		// Emu.Init refuses (fatal) a VFS path that isn't the default and doesn't exist yet.
		if (!g_storage_root.empty())
			fs::create_path(g_storage_root + "dev_hdd1/");

		g_cfg_vfs.load();
		if (use_home)
			g_cfg_vfs.dev_hdd0.from_string(home);
		else
			g_cfg_vfs.dev_hdd0.from_default();
		if (!g_storage_root.empty())
			g_cfg_vfs.dev_hdd1.from_string(g_storage_root + "dev_hdd1/");
		else
			g_cfg_vfs.dev_hdd1.from_default();
		g_cfg_vfs.save();

		if (!g_storage_root.empty() && fs::is_dir(local_hdd1))
			fs::remove_all(local_hdd1, true, true);

		if (!note.empty())
			note += "; ";
		note += fmt::format("dev_hdd0 on %s, dev_hdd1 on %s", g_cfg_vfs.get(g_cfg_vfs.dev_hdd0), g_cfg_vfs.get(g_cfg_vfs.dev_hdd1));
		if (!g_no_storage.empty())
			note += "; games are blocked until a drive is connected";
		return note;
	}

	std::string wide_to_utf8(const wchar_t* s)
	{
		const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
		std::string out(std::max(n, 1) - 1, '\0');
		WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
		return out;
	}

	std::string get_local_state_dir()
	{
		using namespace winrt_min;
		IApplicationDataStatics* statics = nullptr;
		IApplicationData* data = nullptr;
		IInspectable* folder = nullptr;
		IStorageItem* item = nullptr;
		HSTRING path = nullptr;
		std::string result;

		if (SUCCEEDED(get_factory(L"Windows.Storage.ApplicationData", IID_IApplicationDataStatics, &statics)) &&
			SUCCEEDED(statics->get_Current(&data)) && SUCCEEDED(data->get_LocalFolder(&folder)) &&
			SUCCEEDED(folder->QueryInterface(IID_IStorageItem, reinterpret_cast<void**>(&item))) && SUCCEEDED(item->get_Path(&path)))
		{
			result = wide_to_utf8(WindowsGetStringRawBuffer(path, nullptr));
			std::replace(result.begin(), result.end(), '\\', '/');
			result += '/';
		}

		if (path) WindowsDeleteString(path);
		if (item) item->Release();
		if (folder) folder->Release();
		if (data) data->Release();
		if (statics) statics->Release();
		return result;
	}

	std::string get_package_dir()
	{
		std::wstring buf(MAX_PATH * 4, L'\0');
		const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
		buf.resize(n);
		std::string dir = wide_to_utf8(buf.c_str());
		std::replace(dir.begin(), dir.end(), '\\', '/');
		dir.resize(dir.rfind('/') + 1);
		return dir;
	}

	extern "C" void uwp_heap_guard_summary(char* buf, std::size_t size, unsigned top);
	extern "C" void uwp_d3d12_watch_summary(char* buf, std::size_t size);

	// What the committed memory of this process is, by kind, from a walk of the address space.
	// Guest memory is counted in the sudo view only (the base view maps the same sections).
	void log_memory_breakdown()
	{
		const u64 base = reinterpret_cast<u64>(vm::g_base_addr), sudo = reinterpret_cast<u64>(vm::g_sudo_addr);
		const u64 exec = reinterpret_cast<u64>(vm::g_exec_addr), stat = reinterpret_cast<u64>(vm::g_stat_addr);
		auto in = [](u64 a, u64 start, u64 size) { return a >= start && a < start + size; };

		u64 guest = 0, guest_base = 0, exec_table = 0, stat_area = 0, jit = 0, mapped = 0, priv = 0, image = 0, total = 0;
		u64 biggest_priv = 0, biggest_priv_addr = 0;
		std::unordered_map<u64, u64> priv_by_base; // committed private bytes per allocation

		for (u64 addr = 0x10000; addr < 0x7fff'ffff'0000;)
		{
			MEMORY_BASIC_INFORMATION mem{};
			if (!VirtualQuery(reinterpret_cast<void*>(addr), &mem, sizeof(mem)))
				break;

			const u64 start = reinterpret_cast<u64>(mem.BaseAddress), size = mem.RegionSize;
			addr = start + size;

			if (mem.State != MEM_COMMIT)
				continue;

			if (in(start, base, 0x1'0000'0000))
			{
				guest_base += size;
				continue;
			}

			total += size;

			if (in(start, sudo, 0x1'0000'0000))
				guest += size;
			else if (in(start, exec, 0x2'0000'0000))
				exec_table += size;
			else if (in(start, stat, 0x1'0000'0000))
				stat_area += size;
			else if (mem.Type == MEM_IMAGE)
				image += size;
			else if (mem.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
				jit += size;
			else if (mem.Type == MEM_MAPPED)
				mapped += size;
			else
			{
				priv += size;
				priv_by_base[reinterpret_cast<u64>(mem.AllocationBase)] += size;
				if (size > biggest_priv)
					biggest_priv = size, biggest_priv_addr = start;
			}
		}

		constexpr double mb = 1048576.0;
		sys_log.notice("UWP memory: committed %.0f MB = guest %.0f (base view %.0f) + PPU exec table %.0f + stat %.0f + JIT code %.0f + other mapped %.0f + private %.0f (largest %.0f at 0x%x) + images %.0f",
			total / mb, guest / mb, guest_base / mb, exec_table / mb, stat_area / mb, jit / mb, mapped / mb, priv / mb, biggest_priv / mb, biggest_priv_addr, image / mb);

		// Private memory by allocation size (heap segments, D3D12 heaps, big buffers), and the largest ones.
		static constexpr u64 bucket_limits[] = {0x10'0000, 0x100'0000, 0x400'0000, ~0ull};
		static constexpr const char* bucket_names[] = {"<1 MB", "1-16 MB", "16-64 MB", ">=64 MB"};
		u64 bucket_bytes[4]{}, bucket_count[4]{};
		std::vector<std::pair<u64, u64>> largest;
		for (const auto& [alloc_base, bytes] : priv_by_base)
		{
			u32 b = 0;
			while (bytes >= bucket_limits[b])
				b++;
			bucket_bytes[b] += bytes;
			bucket_count[b]++;
			largest.emplace_back(bytes, alloc_base);
		}
		std::sort(largest.begin(), largest.end(), std::greater<>());
		std::string text;
		for (u32 b = 0; b < 4; b++)
			fmt::append(text, "%s%s: %u allocs %.0f MB", b ? ", " : "", bucket_names[b], bucket_count[b], bucket_bytes[b] / mb);
		text += " | largest:";
		for (usz i = 0; i < std::min<usz>(largest.size(), 8); i++)
			fmt::append(text, " %.1f MB@0x%x", largest[i].first / mb, largest[i].second);
		sys_log.notice("UWP private memory: %s", text);

		char heap[1024];
		uwp_heap_guard_summary(heap, sizeof(heap), 12);
		sys_log.notice("UWP heap: %s", heap);

		char d3d12[1536];
		uwp_d3d12_watch_summary(d3d12, sizeof(d3d12));
		sys_log.notice("UWP D3D12: %s", d3d12);
	}

	UINT64 get_app_memory_usage(UINT64* limit = nullptr)
	{
		// The compile gate asks for every compile job; keep the factory instead of looking it up each time.
		static winrt_min::IMemoryManagerStatics* const mm = []
		{
			winrt_min::IMemoryManagerStatics* p = nullptr;
			return SUCCEEDED(winrt_min::get_factory(L"Windows.System.MemoryManager", winrt_min::IID_IMemoryManagerStatics, &p)) ? p : nullptr;
		}();
		UINT64 usage = 0;
		if (mm)
		{
			mm->get_AppMemoryUsage(&usage);
			if (limit)
				mm->get_AppMemoryUsageLimit(limit);
		}
		return usage;
	}

	void log_app_memory(std::string_view when)
	{
		UINT64 limit = 0;
		const UINT64 usage = get_app_memory_usage(&limit);
		sys_log.notice("UWP: app memory %.3f GB of %.3f GB (%s)", usage / 1073741824.0, limit / 1073741824.0, when);
		// A process-wide VirtualQuery walk, per-allocation hash table and
		// sort can stall main-thread requests while the game is running.
		if (uwp_heap::detailed.load(std::memory_order_relaxed))
			log_memory_breakdown();
		// Also in a small file of its own: the console ends an app silently when it runs out of
		// memory, and RPCS3.log may have stopped at its size cap long before that.
		if (fs::file f{g_local_dir + "memory.log", fs::write + fs::create + fs::append})
			f.write(fmt::format("%.1f s: app memory %.3f GB of %.3f GB (%s)\n", get_system_time() / 1'000'000., usage / 1073741824.0, limit / 1073741824.0, when));
	}

	// While a game runs: logs app memory every second when it moved by 64 MB or more, else every 10 s.
	// The console ends an app silently when it goes over its limit, so the log keeps the trend.
	bool g_mem_watch = true; // an empty LocalState/no_mem_watch turns the poll off

	void watch_app_memory(u32 ticks)
	{
		static UINT64 s_last = 0;
		if (ticks % 100 || !g_mem_watch)
			return;
		const u64 start = get_system_time();
		const UINT64 usage = get_app_memory_usage();
		const auto done = [&]() { const u64 t = get_system_time(); rsx::g_uwp_mem_poll_at_us = t; rsx::g_uwp_mem_poll_max_us.fetch_op([&](u64& v) { v = std::max(v, t - start); }); };
		const UINT64 diff = usage > s_last ? usage - s_last : s_last - usage;
		if (diff >= (64ull << 20) || ticks % 1000 == 0)
		{
			s_last = usage;
			log_app_memory("running");
		}
		done();
	}

	// Pick what to boot: first file in LocalState/boot/, else the bundled test ELF (a GCM triangle).
	std::string find_boot_target()
	{
		const std::string boot_dir = g_local_dir + "boot/";
		fs::create_dir(boot_dir);

		for (const auto& entry : fs::dir(boot_dir))
		{
			if (!entry.is_directory && entry.name != "." && entry.name != "..")
			{
				return boot_dir + entry.name;
			}
		}

		return get_package_dir() + "test/gs_gcm_basic_triangle.elf";
	}

	// BootGame runs on the emulator thread, separate from the XAML
	// dispatcher. Keep the mounted disc alive until each reader has joined.
	atomic_t<u32> g_disc_package{0}, g_disc_package_total{0}, g_disc_package_progress{0};

	bool install_disc_packages(const std::vector<std::string>& paths, bool optical)
	{
		using uwp_disc_install::decision;
		using uwp_disc_install::fail;
		using uwp_disc_install::failure;
		uwp_disc_install::last_failure.store(failure::none);
		const std::string disc = Emu.GetTitleID();
		const std::string hdd = rpcs3::utils::get_hdd0_dir();
		if (hdd.empty()) return fail(failure::storage);
		if (paths.empty()) return fail(failure::read);

		struct dismiss_progress
		{
			~dismiss_progress() { g_disc_package = 0; }
		} guard;
		g_disc_package_total = ::size32(paths);
		for (u32 i = 0; i < ::size32(paths); ++i)
		{
			g_disc_package_progress = 0;
			g_disc_package = i + 1;
			const std::string& path = paths[i];
			fs::stat_t st{};
			if (!fs::get_stat(path, st) || st.is_directory || st.is_symlink)
				return fail(failure::read);
			fs::file source(path);
			if (!source || source.size() != st.size) return fail(failure::read);
			std::deque<package_reader> readers;
			auto& reader = readers.emplace_back(path, std::move(source));
			const auto& header = reader.get_header();
			if (!reader.is_valid() || header.pkg_size != st.size || !header.file_count ||
				header.pkg_platform != PKG_PLATFORM_TYPE_PS3)
				return fail(failure::invalid);
			const auto id = uwp_addon::content_id({reinterpret_cast<const char*>(&header), sizeof(header)});
			if (!uwp_addon::compatible(disc, id)) return fail(failure::mismatch);
			const auto& meta = reader.get_metadata();
			const auto& sfo = reader.get_psf();
			const uwp_disc_install::package info{
				id, meta.install_dir, psf::get_string(sfo, "TITLE_ID"), psf::get_string(sfo, "CATEGORY"),
				psf::get_string(sfo, "APP_VER"), psf::get_string(sfo, "TARGET_APP_VER"),
				meta.content_type == PKG_CONTENT_TYPE_GAME_DATA, (meta.package_type & PKG_FLAG_PATCH) != 0};

			// Re-read this after each step in the chain. A newer PS3 update
			// already installed on the HDD must not be rolled back by a disc.
			const auto current = psf::load_object(hdd + "game/" + disc + "/PARAM.SFO");
			const std::string_view version = psf::get_string(current, "TITLE_ID") == disc &&
				psf::get_string(current, "CATEGORY") == "GD" ? psf::get_string(current, "APP_VER") : std::string_view{};
			switch (uwp_disc_install::inspect(disc, info, version))
			{
			case decision::mismatch: return fail(failure::mismatch);
			case decision::bad_version: return fail(failure::version);
			case decision::current: continue;
			case decision::install: break;
			}

			fs::device_stat space{};
			if (!fs::statfs(hdd, space)) return fail(failure::storage);
			if (!uwp_disc_install::enough_space(st.size, space.avail_free)) return fail(failure::full);
			const bool serialize = optical || path.starts_with(iso_device::virtual_device_name);
			sys_log.notice("UWP: installing disc data %u of %u for %s", i + 1, paths.size(), disc);
			package_install_result result{};
			named_thread worker("PKG Installer", [&]
			{
				std::deque<std::string> bootables;
				result = package_reader::extract_data(readers, bootables, serialize);
			});
			while (worker <= thread_state::aborting)
			{
				g_disc_package_progress = static_cast<u32>(reader.get_progress(1000));
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
			worker();
			if (result.error == package_install_result::error_type::app_version) return fail(failure::version);
			if (result.error != package_install_result::error_type::no_error || reader.get_result() != package_reader::success)
				return fail(failure::extract);
		}
		return true;
	}

	class xbox_save_dialog final : public SaveDialogBase
	{
	public:
		s32 ShowSaveDataList(const std::string& base_dir, std::vector<SaveDataEntry>& entries, s32 focused,
			u32 op, vm::ptr<CellSaveDataListSet> listSet, bool enable_overlay) override
		{
			auto manager = g_fxo->try_get<rsx::overlays::display_manager>();
			const bool has_new = listSet && listSet->newData;
			const u32 last = static_cast<u32>(entries.size()) - (!has_new && !entries.empty() ? 1u : 0u);
			const u32 index = focused > 0 ? (std::min)(static_cast<u32>(focused), last) : 0u;
			const auto selected = uwp_manual_save::choose(entries.size(), has_new, !!manager,
				[] { return sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_BEGIN, 0) >= 0; },
				[&]
				{
					return manager->create<rsx::overlays::save_dialog>()->show(base_dir, entries,
						index, op, listSet, enable_overlay);
				},
				[] { sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_END, 0); });
			sys_log.notice("UWP: PS3 save dialog op=%u slots=%u new=%d manager=%d choice=%d",
				op, entries.size(), has_new, !!manager, selected);
			return selected;
		}
	};

	void create_callbacks()
	{
		g_emu_callbacks.update_emu_settings = []() {};
		g_emu_callbacks.save_emu_settings = []()
		{
			Emulator::SaveSettings(g_cfg.to_string(), Emu.GetTitleID());
		};

		g_emu_callbacks.try_to_quit = [](bool force_quit, std::function<void()> on_exit) -> bool
		{
			if (force_quit)
			{
				if (on_exit)
					on_exit();
				g_state = shell_state::finished;
				return true;
			}
			return false;
		};

		g_emu_callbacks.call_from_main_thread = [](std::function<void()> func, atomic_t<u32>* wake_up)
		{
			if (GetCurrentThreadId() == g_main_thread_id)
			{
				func();
				if (wake_up)
				{
					*wake_up = true;
					wake_up->notify_one();
				}
				return;
			}

			std::lock_guard lock(g_main_queue_mutex);
			g_main_queue.emplace_back(std::move(func), wake_up);
		};

		g_emu_callbacks.init_kb_handler = []()
		{
			ensure(g_fxo->init<KeyboardHandlerBase, NullKeyboardHandler>(Emu.DeserialManager()));
		};
		g_emu_callbacks.init_mouse_handler = []()
		{
			ensure(g_fxo->init<MouseHandlerBase, NullMouseHandler>(Emu.DeserialManager()));
		};
		g_emu_callbacks.init_pad_handler = [](std::string_view title_id)
		{
			ensure(g_fxo->init<named_thread<pad_thread>>(nullptr, nullptr, title_id));
		};

		g_emu_callbacks.get_audio = []() -> std::shared_ptr<AudioBackend>
		{
			if (g_cfg.audio.renderer == audio_renderer::xaudio)
			{
				std::shared_ptr<AudioBackend> xaudio = std::make_shared<XAudio2Backend>();
				if (xaudio->Initialized())
					return xaudio;
				sys_log.error("UWP: XAudio2 failed to start, no sound");
			}
			return std::make_shared<NullAudioBackend>();
		};
		g_emu_callbacks.get_audio_enumerator = [](u64) -> std::shared_ptr<audio_device_enumerator> { return std::make_shared<null_enumerator>(); };

		// The RSX thread picks the backend (Vulkan or Null) from g_cfg.video.renderer itself.
		g_emu_callbacks.init_gs_render = [](utils::serial* ar)
		{
			uwp_rsx::lbp1_glass = uwp_output::paired_glass(Emu.GetTitleID());
			uwp_rsx::texture_watches.begin(Emu.GetTitleID());
			uwp_rsx::scanout.begin(Emu.GetTitleID());
			uwp_rsx::inputs.begin(Emu.GetTitleID(),
				(uwp_rsx::lbp1_glass ? 16u : 0u) | (g_cfg.video.write_color_buffers ? 8u : 0u) |
				(g_cfg.video.handle_tiled_memory ? 4u : 0u) |
				(uwp_rsx::scanout.enabled.load() ? 2u : 0u) | (Emu.GetTitleID() == "BCUS98148" ? 1u : 0u));
			rsx::create_render_thread(ar);
		};
		g_emu_callbacks.close_gs_frame = []() {};
		g_emu_callbacks.get_gs_frame = []() -> std::unique_ptr<GSFrameBase> { return std::make_unique<uwp_gs_frame>(); };
		g_emu_callbacks.replace_gs_frame = []() -> std::unique_ptr<GSFrameBase> { return std::make_unique<uwp_gs_frame>(); };
		g_emu_callbacks.get_camera_handler = []() -> std::shared_ptr<camera_handler_base> { return std::make_shared<null_camera_handler>(); };
		g_emu_callbacks.get_music_handler = []() -> std::shared_ptr<music_handler_base> { return std::make_shared<null_music_handler>(); };

		g_emu_callbacks.get_msg_dialog = []() -> std::shared_ptr<MsgDialogBase> { return {}; };
		g_emu_callbacks.get_osk_dialog = []() -> std::shared_ptr<OskDialogBase> { return {}; };
		g_emu_callbacks.get_save_dialog = [] { return std::make_unique<xbox_save_dialog>(); };
		g_emu_callbacks.get_sendmessage_dialog = []() -> std::shared_ptr<SendMessageDialogBase> { return {}; };
		g_emu_callbacks.get_recvmessage_dialog = []() -> std::shared_ptr<RecvMessageDialogBase> { return {}; };
		g_emu_callbacks.get_trophy_notification_dialog = []() -> std::unique_ptr<TrophyNotificationBase> { return {}; };

		g_emu_callbacks.on_run = [](bool)
		{
			uwp_guest_progress::reset();
			uwp_loading_probe::begin(uwp_diagnostics::millis());
			uwp_pacing::begin(Emu.GetTitleID(), Emu.GetTitle());
			uwp_transition_semaphore::trace.begin(uwp_pacing::transition33.enabled.load() && uwp_diagnostics::paired());
			{
				std::lock_guard lock(g_frame_mutex);
				g_transition_probe = {};
				g_fatal_text.clear();
				g_frame_timing = {};
				uwp_guest_trace::stop();
				g_guest_trace.capturing = false;
				g_guest_trace.rows.clear();
				++g_trace_generation;
			}
			g_state = shell_state::running;
			const auto block = g_cfg.core.spu_block_size.get();
			const auto decoder = g_cfg.core.spu_decoder.get();
			uwp_diagnostics::running(uwp_diagnostics::identify_game(Emu.GetTitleID(), Emu.GetTitle()),
				block == spu_block_size_type::safe ? 1u : block == spu_block_size_type::mega ? 2u : 3u,
				decoder == spu_decoder_type::llvm ? 1u : decoder == spu_decoder_type::asmjit ? 2u : 3u);
			uwp_frontend::on_emulation_started();
		};
		g_emu_callbacks.on_pause = []()
		{
			std::lock_guard lock(g_frame_mutex);
			uwp_diagnostics::paused = true;
			uwp_guest_progress::reset();
			uwp_guest_trace::stop();
			uwp_gameplay::reports.boundary(false);
		};
		g_emu_callbacks.on_resume = []()
		{
			std::lock_guard lock(g_frame_mutex);
			g_frame_timing.gap();
			if (g_guest_trace.capturing) { g_guest_trace.cpu = {}; uwp_guest_trace::start(); }
			uwp_diagnostics::paused = false;
		};
		g_emu_callbacks.on_stop = []()
		{
			// The core has joined the guest threads and destroyed the renderer.
			if (auto& trace = uwp_rsx::inputs; trace.enabled.exchange(false))
			{
				unsigned matched = 0, shown = 0, other = 0;
				for (const auto& t : trace.targets)
				{
					if (!t.binds) continue;
					const unsigned gets = t.reads.load();
					matched += gets != 0;
					if (!gets && !t.protected_binds.load() && !t.queued.load() && !t.transfer_reads.load())
					{
						if (t.width % 256 || t.height % 128)
						{
							if (t.base >= 0xc0000000u || t.binds < 8 || other++ >= 8) continue;
						}
						else if (shown++ >= 8) continue;
					}
					sys_log.notice("UWP RSX input: %s %ux%u pitch=%u format=0x%x local=%u binds=%u SPU GETs=%u sampled zero=%u uniform nonzero=%u protected=%u downloads queued=%u tiled=%u read faults SPU/PPU/other=%u/%u/%u flushed=%u M2MF reads=%u",
						t.blit ? "blit" : "color", t.width, t.height, t.pitch, t.format,
						static_cast<unsigned>(t.base >= 0xc0000000u), t.binds, gets,
						t.zero_samples.load(), t.uniform_samples.load(), t.protected_binds.load(), t.queued.load(), t.tiled.load(),
						t.spu_faults.load(), t.ppu_faults.load(), t.other_faults.load(), t.flushed.load(), t.transfer_reads.load());
				}
				const auto& producer = trace.producer;
				sys_log.notice("UWP RSX input: ranges with SPU GETs=%u untracked binds at capacity=%u protected=%u unprotected X8 candidates=%u rearms=%u",
					matched, trace.dropped, producer.binds, producer.aliases, producer.rearms);
				sys_log.notice("UWP RSX input pipelines: lookups=%u inline ready=%u max inline lookup=%llu us initially unavailable=%u skipped=%u",
					producer.lookups, producer.inline_ready, producer.max_inline_us, producer.unavailable, producer.skipped);
				sys_log.notice("UWP M2MF: %u small local-to-main transfers, %u from known ranges",
					trace.copies_to_main.load(), trace.matched_copies.load());
			}
			if (auto& watches = uwp_rsx::texture_watches; watches.end())
			{
				sys_log.notice("UWP RSX: immediate read-only protections=%u overlapping flushes=%u masks=%u other rewrites=%u",
					watches.immediate.load(), watches.conflicts.load(), watches.masks.load(), watches.rewrites.load());
			}
			uwp_diagnostics::at(uwp_diagnostics::lane::quit, uwp_diagnostics::unit::main, 52, __LINE__ + 1);
			uwp_diagnostics::shutdown_step = uwp_diagnostics::exit_step::reports;
			// Finish telemetry before retiring the last frame and its trace.
			uwp_transition_semaphore::trace.enabled = false;
			uwp_pacing::end_session();
			flush_completed_trace();
			uwp_diagnostics::stop();
			uwp_spu_images::current = uwp_spu_images::result::absent;
			uwp_spu_images::variant = 0;
			uwp_guest_progress::reset();
			{
				std::lock_guard spare_lock(g_frame_spare_mutex);
				std::lock_guard lock(g_frame_mutex);
				uwp_guest_trace::stop();
				g_guest_trace = {};
				++g_trace_generation;
				g_frame_timing = {};
				std::vector<u8>().swap(g_frame_pixels);
				std::vector<u8>().swap(g_frame_spare);
				g_frame_width = g_frame_height = 0;
				g_frame_serial = 0;
				++g_display_generation;
				uwp_shell_recovery::backend.reset();
			}
			g_frame_ready.notify_all();
			uwp_graphics::slow_readback = false;
			uwp_spu::building = false;
			sys_log.notice("UWP SPU translation sites: %u register blends, %u short GETs, %u with 16-byte tail",
				uwp_spu::blends.exchange(0), uwp_spu::short_gets.exchange(0), uwp_spu::tail_gets.exchange(0));
			sys_log.notice("UWP SPU selectors: %u byte comparisons, %u constant offsets folded",
				uwp_spu::byte_selectors.exchange(0), uwp_spu::rotated_selectors.exchange(0));
			uwp_ppu::report(sys_log);
			sys_log.notice("UWP: session retired (SPU workers %u, pipeline jobs %u)", uwp_spu::active.load(), uwp_work::busy.load());
			if (g_state != shell_state::failed)
				g_state = shell_state::finished;
			// The game's session so far as RPCS3.game.log (also copied at the next launch, for runs
			// that end without a stop: the app closed or killed).
			if (const std::string& id = Emu.GetTitleID(); id.size() == 9 && id[0] >= 'A' && id[0] <= 'Z')
			{
				logs::listener::sync_all();
				uwp_diagnostics::queue_exit_log();
				fs::copy_file(g_android_config_dir + "RPCS3.log", g_android_config_dir + "RPCS3.game.log", true);
			}
			log_app_memory("end");
			uwp_frontend::on_emulation_stopped();
		};
		g_emu_callbacks.on_ready = []() {};
		// Called on the Stop Watchdog thread after 10 s (25 s while held). Desktop RPCS3 asks whether to keep
		// waiting. Here F1, GTA V and Portal 2 got the error screen at a normal game exit (.73-.75), with RSX
		// or the pipeline cache saver still busy; saves to the USB drive took up to 34 s in F1. Wait up to a minute;
		// the watchdog is aborted once the stop is through.
		g_emu_callbacks.on_emulation_stop_no_response = [](std::shared_ptr<atomic_t<bool>> closed, int seconds)
		{
			if (closed && *closed)
				return;
			sys_log.error("UWP: stopping the emulator takes more than %d s, waiting up to 60 s", seconds);
			for (int ms = seconds * 1000; ms < 60'000; ms += 100)
			{
				if (thread_ctrl::state() == thread_state::aborting)
				{
					sys_log.warning("UWP: the emulator stopped after about %d s", ms / 1000);
					return;
				}
				thread_ctrl::wait_for(100'000);
			}
			sys_log.fatal("Stopping emulator took too long; some thread has probably deadlocked.");
			g_state = shell_state::failed;
		};
		g_emu_callbacks.on_save_state_progress = [](std::shared_ptr<atomic_t<bool>>, stx::shared_ptr<utils::serial>, stx::atomic_ptr<std::string>*, std::shared_ptr<void>) {};
		g_emu_callbacks.enable_disc_eject = [](bool) {};
		g_emu_callbacks.enable_disc_insert = [](bool) {};
		g_emu_callbacks.on_missing_fw = []() { sys_log.error("UWP: PS3 firmware is not installed."); };
		g_emu_callbacks.handle_taskbar_progress = [](s32, s32) {};

		g_emu_callbacks.get_localized_string = uwp_localized_string;
		g_emu_callbacks.get_localized_u32string = uwp_localized_u32string;
		g_emu_callbacks.get_localized_setting = uwp_localized_setting;
		g_emu_callbacks.get_photo_path = [](std::string_view) -> std::string { return {}; };
		g_emu_callbacks.play_sound = [](const std::string&, std::optional<f32>) {};
		g_emu_callbacks.get_image_info = [](const std::string&, std::string&, s32&, s32&, s32&) { return false; };
		g_emu_callbacks.get_scaled_image = [](const std::string&, s32, s32, s32&, s32&, u8*, bool) { return false; };
		g_emu_callbacks.get_font_dirs = []() { return std::vector<std::string>{get_package_dir() + "fonts/"}; };
		g_emu_callbacks.on_install_pkgs = install_disc_packages;
		g_emu_callbacks.add_breakpoint = [](u32) {};
		g_emu_callbacks.display_sleep_control_supported = []() { return false; };
		g_emu_callbacks.enable_display_sleep = [](bool) {};
		g_emu_callbacks.check_microphone_permissions = []() {};
		g_emu_callbacks.make_video_source = []() -> std::unique_ptr<video_source> { return nullptr; };
		g_emu_callbacks.enable_gamemode = [](bool) {};
		// No built-in settings for single games: they are listed in uwp/GAME_SETTINGS.md and set per game
		// from the Games tab. Emulator::Load calls this unconditionally, so it has to stay set.
		g_emu_callbacks.get_database_config = [](const std::string&) -> std::string { return {}; };

		// Desktop resolves paths with Qt's canonicalFilePath (forward slashes, no trailing slash,
		// empty if missing). Boot code relies on that, e.g. "/dev_flash" + path.substr(resolved
		// dev_flash size) for firmware executables, which lost its '/' with the default callback.
		g_emu_callbacks.resolve_path_may_not_exist = [](std::string_view sv) -> std::string
		{
			std::string path(sv);
			std::replace(path.begin(), path.end(), '\\', '/');
			while (path.size() > 1 && path.back() == '/' && !(path.size() == 3 && path[1] == ':'))
				path.pop_back();
			return path;
		};
		g_emu_callbacks.resolve_path = [](std::string_view sv) -> std::string
		{
			if (!fs::exists(std::string(sv)))
				return {};
			return g_emu_callbacks.resolve_path_may_not_exist(sv);
		};
	}

	DWORD WINAPI emulator_thread(void*)
	{
		{
			g_local_dir = get_local_state_dir();
#ifdef RPCS3_XBOX_VERSION
			const std::string isolated = std::string(RPCS3_XBOX_VERSION) + "/" + rpcs3::get_verbose_version();
			uwp_spu::object_abi = uwp_cache::identity(NEXIA_SPU_INPUTS, uwp_cache::spu_90, isolated);
			uwp_shader::spirv_abi = uwp_cache::identity(NEXIA_GLSL_INPUTS, uwp_cache::glsl_90, isolated);
			if (!g_local_dir.empty() && !fs::is_file(g_local_dir + "no_spirv_cache"))
				uwp_shader::spirv_root = g_local_dir;
			if (!g_local_dir.empty() && !fs::is_file(g_local_dir + "no_spu_objects"))
				uwp_spu::private_root = g_local_dir;
#endif
			uwp_heap::detailed = fs::is_file(g_local_dir + "detailed_memory");

			// Desktop RPCS3 starts Winsock in main(); without it every guest socket call fails
			// with WSANOTINITIALISED (10093), which sys_net treats as fatal (seen in the XMB).
			{
				WSADATA wsa_data{};
				const int wsa_res = ::WSAStartup(MAKEWORD(2, 2), &wsa_data);
				if (wsa_res != 0)
					OutputDebugStringA("UWP: WSAStartup failed\n");
			}
			uwp_diagnostics::rotated_logs rotated{};
			{
				const std::string guard_log = g_local_dir + "heap_guard.log";
				// Kept for telemetry: the guard fails fast, so its log is the only record of such an end.
				rotated.heap = fs::rename(guard_log, g_local_dir + "heap_guard.prev.log", true);
				std::wstring wpath(guard_log.size() + 1, L'\0');
				wpath.resize(::MultiByteToWideChar(CP_UTF8, 0, guard_log.c_str(), -1, wpath.data(), static_cast<int>(wpath.size())));
				uwp_heap_guard_open_log(wpath.c_str());
			}
			g_android_executable_dir = get_package_dir();
			g_android_config_dir = g_local_dir + "rpcs3/";
			std::string remembered;
			if (fs::file f{g_local_dir + "hdd_home"})
				remembered = fmt::trim(f.to_string(), " \t\r\n");
			const bool check_usb = (remembered.empty() || remembered == uwp_game_location::internal_hdd) &&
				!fs::is_file(g_local_dir + "storage") && !g_local_dir.starts_with("E:");
			const bool usb_library = check_usb && has_ps3_library(uwp_game_location::usb_hdd);
			const bool internal_library = check_usb && (usb_library || remembered.empty()) &&
				has_ps3_library(uwp_game_location::internal_hdd);
			const auto selected_hdd = uwp_game_location::select_home(remembered, usb_library, internal_library);
			const std::string storage_note = choose_cache_dir(selected_hdd);
			uwp_firmware::set_storage(g_local_dir, g_storage_root);
			fs::create_path(g_android_config_dir);
			fs::create_path(g_android_cache_dir);

			// Overlay UI icons ship in the package; RPCS3 looks for them in its config dir.
			const std::string icons_src = get_package_dir() + "Icons/ui/";
			const std::string icons_dst = g_android_config_dir + "Icons/ui/";
			fs::create_path(icons_dst);
			for (const auto& entry : fs::dir(icons_src))
			{
				if (!entry.is_directory && !fs::is_file(icons_dst + entry.name))
					fs::copy_file(icons_src + entry.name, icons_dst + entry.name, false);
			}

			// Keep the previous run's logs: after a crash the app is usually started again, which used
			// to overwrite the only record of it.
			rotated.core = fs::rename(g_android_config_dir + "RPCS3.log", g_android_config_dir + "RPCS3.prev.log", true);
			rotated.mesa = fs::rename(g_local_dir + "mesa.log", g_local_dir + "mesa.prev.log", true);
			fs::rename(g_local_dir + "memory.log", g_local_dir + "memory.prev.log", true);
			// The last run that booted a game is also kept as RPCS3.game.log, so app restarts and
			// menu-only runs after a play session don't rotate its log away.
			if (fs::file prev{g_android_config_dir + "RPCS3.prev.log"})
			{
				static constexpr std::string_view marker = "} SYS: Serial: ";
				std::string buf(4 << 20, '\0');
				usz keep = 0;
				bool game = false;
				while (!game)
				{
					const usz n = prev.read(buf.data() + keep, buf.size() - keep);
					if (!n)
						break;
					const std::string_view view(buf.data(), keep + n);
					for (usz pos = view.find(marker); pos != umax && !game; pos = view.find(marker, pos + 1))
						game = pos + marker.size() < view.size() && view[pos + marker.size()] >= 'A' && view[pos + marker.size()] <= 'Z';
					keep = std::min<usz>(view.size(), marker.size());
					std::memmove(buf.data(), view.data() + view.size() - keep, keep);
				}
				prev.close();
				if (game)
					fs::copy_file(g_android_config_dir + "RPCS3.prev.log", g_android_config_dir + "RPCS3.game.log", true);
			}
			static std::unique_ptr<logs::listener> log_file = logs::make_file_listener(g_android_config_dir + "RPCS3.log", 256 * 1024 * 1024);
			// Hands the lines logged so far to the file and stops the logger keeping a copy of every
			// line in memory, which it does until set_init (desktop RPCS3 calls it in main). Without
			// it the app's memory grew by every log line ever written: 1.3 -> 4.2 GB in 2 minutes of
			// a TTY-heavy test program until the app was killed, and slowly in every game.
			logs::set_init({});
			sys_log.always()("UWP: %s", storage_note);
			sys_log.always()("UWP: %s", place_hdd(remembered, selected_hdd));

			// Any fatal log line (e.g. a dying RSX thread, which doesn't stop the emulator) turns the screen red.
			// Except the patch engine's (PAT): it logs a broken user patch.yml as fatal, skips that file and the
			// game runs on. Seen on .75-.77: an undefined YAML anchor covered the running XMB and every game with
			// the error screen and was reported as a crash at each start.
			struct fatal_listener final : logs::listener
			{
				void log(u64, const logs::message& msg, std::string_view prefix, std::string_view text) override
				{
					if (logs::level{msg} == logs::level::error && uwp_diagnostics::paired())
					{
						const auto channel = msg->name ? msg->name : "";
						uwp_error_classes::errors.record(channel, text);
						if (uwp_impact::events.active()) uwp_impact::events.error(uwp_error_classes::counts::impact_family(channel, text));
					}
					if (logs::level{msg} == logs::level::fatal && !(msg->name && std::string_view{msg->name} == "PAT"))
					{
						uwp_diagnostics::signal_fatal(msg->name ? msg->name : "", text, prefix);
						{
							std::lock_guard lock(g_frame_mutex);
							if (g_fatal_text.empty())
								g_fatal_text = fmt::format("%s%s", prefix, text.substr(0, 600));
						}
						g_state = shell_state::failed;
					}
				}
			};
			static fatal_listener s_fatal_listener;
			logs::listener::add(&s_fatal_listener);
			uwp_diagnostics::initialize(g_local_dir, g_android_config_dir, rotated, []() -> uwp_diagnostics::progress
			{
				UINT64 limit = 0;
				const UINT64 usage = get_app_memory_usage(&limit);
				return {static_cast<u32>(g_progr_pdone), static_cast<u32>(g_progr_ptotal),
					static_cast<u32>(g_progr_fdone), static_cast<u32>(g_progr_ftotal),
					static_cast<u32>(usage >> 20), static_cast<u32>(limit >> 20)};
			});

			// Mesa's own messages (shader compiler, D3D12 failures) go to stderr; keep them in LocalState.
			if (FILE* f = std::freopen((g_local_dir + "mesa.log").c_str(), "w", stderr))
				uwp_diagnostics::redirected_mesa = std::setvbuf(f, nullptr, _IONBF, 0) == 0;
			_putenv_s("MESA_LOG_LEVEL", "info");
			// D3D12 debug layer for Dozen only on request (LocalState/d3d12_debug). On the Xbox it is
			// only partly present and runs since it was enabled by default (builds 12-18) hit heap corruption.
			if (fs::is_file(g_local_dir + "d3d12_debug"))
				_putenv_s("DZN_DEBUG", "d3d12");
			// VK_EXT_external_memory_host (D3D12 heaps opened on PS3 memory) only on request
			// (LocalState/ext_host_mem) while it is a suspect for the startup heap corruption.
			if (fs::is_file(g_local_dir + "ext_host_mem"))
				_putenv_s("DZN_EXT_HOST_MEM", "1");
			// Dozen reuses command buffers' internal D3D12 buffers; LocalState/no_dzn_bufpool turns that off (A/B).
			if (fs::is_file(g_local_dir + "no_dzn_bufpool"))
				_putenv_s("DZN_NO_BUFPOOL", "1");
			// Replays each self-contained D3D12 call on a scratch list to name the one that breaks a command list
			// (Close E_INVALIDARG, shown as VK_ERROR_OUT_OF_HOST_MEMORY). Slow; LocalState/dzn_probe for one repro.
			if (fs::is_file(g_local_dir + "dzn_probe"))
				_putenv_s("DZN_PROBE", "0");

			// Errors and warnings from the Vulkan driver (Mesa Dozen), with Mesa's source file:line.
			uwp_vkshim_log = [](const char* where, const char* text)
			{
				vk_drv_log.error("%s: %s", where, text);
			};

			sys_log.always()("RPCS3 UWP shell starting");
			sys_log.always()("%s", utils::get_system_info());
			log_app_memory("startup");
			{
				// Desktop functions LLVM imports are bound at runtime (uwp_lazyimports.c); list the missing ones.
				char missing[2048];
				uwp_lazy_report(missing, sizeof(missing));
				sys_log.always()("UWP: system functions missing on this device (calls fail): %s", missing[0] ? missing : "none");
			}

			thread_ctrl::set_native_priority(0);
			g_main_thread_id = GetCurrentThreadId();
			create_callbacks();

			Emu.SetSupportedRenderers({video_renderer::null, video_renderer::vulkan});
			Emu.SetHasGui(false);
			Emu.SetHeadless(false); // headless mode would force the null renderer
			Emu.SetUsr("00000001");
			Emu.Init();

			// Always Vulkan through Mesa's Dozen (D3D12). Emu.Init's default renderer is Null, so a fresh
			// config.yml says Null; it must not be taken as a choice. An empty LocalState/null_renderer
			// file forces the null renderer for CPU-only tests.
			const bool use_null = fs::is_file(g_local_dir + "null_renderer");
			g_cfg.video.renderer.set(use_null ? video_renderer::null : video_renderer::vulkan);
			sys_log.always()("UWP: renderer: %s", g_cfg.video.renderer.get());
			// XAudio2 sound; an empty LocalState/null_audio file turns it off.
			const bool null_audio = fs::is_file(g_local_dir + "null_audio");
			g_cfg.audio.renderer.set(null_audio ? audio_renderer::null : audio_renderer::xaudio);
			sys_log.always()("UWP: audio: %s", null_audio ? "null" : "XAudio2");
			// Map the Xbox controllers to the corresponding PS3 ports before boot.
			uwp_input_default_config();
			uwp_input_load_script(g_local_dir + "autopress");
			g_cfg.audio.music.set(music_handler::null);
			g_cfg.io.camera.set(camera_handler::null);

			// PPU and SPU on the LLVM recompilers when LLVM is linked, else the interpreters. SPU LLVM
			// nearly doubled GTA V's frame rate over ASMJIT (5.7 -> 10-11 fps) once its cache was warm.
			// Empty files in LocalState switch decoders for tests: ppu_interpreter, spu_interpreter,
			// spu_asmjit, or interpreter (both interpreters).
			const bool all_interp = fs::is_file(g_local_dir + "interpreter");
			const bool spu_interp = all_interp || fs::is_file(g_local_dir + "spu_interpreter");
#ifdef LLVM_AVAILABLE
			const bool ppu_llvm = !all_interp && !fs::is_file(g_local_dir + "ppu_interpreter");
			const bool spu_llvm = !spu_interp && !fs::is_file(g_local_dir + "spu_asmjit");
#else
			const bool ppu_llvm = false, spu_llvm = false;
#endif
			g_cfg.core.ppu_decoder.set(ppu_llvm ? ppu_decoder_type::llvm : ppu_decoder_type::_static);
			g_cfg.core.spu_decoder.set(spu_interp ? spu_decoder_type::_static : spu_llvm ? spu_decoder_type::llvm : spu_decoder_type::asmjit);
			// 8 LLVM threads peaked at 4.4 of the 5 GB while the XMB compiled; use 6 unless set.
			if (g_cfg.core.llvm_threads == 0)
				g_cfg.core.llvm_threads.set(6);
			sys_log.always()("UWP: PPU decoder: %s, SPU decoder: %s, LLVM threads: %u",
				g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_cfg.core.llvm_threads.get());
			// PPU/SPU compile jobs wait while less than this is left of the app's memory (MB, default 1280).
			rpcs3::utils::g_uwp_app_memory = [](u64* limit) -> u64 { return get_app_memory_usage(reinterpret_cast<UINT64*>(limit)); };
			if (fs::file f{g_local_dir + "compile_headroom"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v <= 4096)
					rpcs3::utils::uwp_compile_gate::headroom_mb = v;
			}
			if (fs::file f{g_local_dir + "compile_job_mb"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v <= 4096)
					rpcs3::utils::uwp_compile_gate::job_mb = v;
			}
			sys_log.always()("UWP: compile memory headroom: %u MB + %u MB per running job", rpcs3::utils::uwp_compile_gate::headroom_mb, rpcs3::utils::uwp_compile_gate::job_mb);
			// SPU LLVM background compile workers (RPCS3 picks 2 for 8 threads). LocalState/spu_workers
			// holds another count (1-8); 0 gives RPCS3's.
			if (fs::file f{g_local_dir + "spu_workers"})
			{
				g_uwp_spu_llvm_workers = std::min<u32>(static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10)), 8);
			}
			sys_log.always()("UWP: SPU LLVM background compile workers: %s", g_uwp_spu_llvm_workers ? std::to_string(g_uwp_spu_llvm_workers) : std::string("RPCS3 default"));
			// Desktop RPCS3 raises the system timer resolution (rpcs3.cpp); without it every short
			// sleep and timeout of the emulated threads lasts a whole timer tick. Measured below
			// before and after. An empty LocalState/default_timer file leaves it alone.
			{
				const auto measure_us = []()
				{
					const u64 start = get_system_time();
					for (int i = 0; i < 20; i++)
						::Sleep(1);
					return (get_system_time() - start) / 20.;
				};
				using query_fn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
				using set_fn = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
				const auto query = reinterpret_cast<query_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtQueryTimerResolution"));
				const auto set = reinterpret_cast<set_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtSetTimerResolution"));
				ULONG min_res = 0, max_res = 0, cur_res = 0, new_res = 0;
				const bool queried = query && query(&min_res, &max_res, &cur_res) == 0;
				const f64 before = measure_us();
				const bool raised = queried && set && !fs::is_file(g_local_dir + "default_timer") && set(max_res, TRUE, &new_res) == 0;
				sys_log.always()("UWP: timer resolution %.2f ms (range %.2f-%.2f ms)%s; Sleep(1) took %.0f us before, %.0f us after",
					cur_res / 10000., max_res / 10000., min_res / 10000., raised ? fmt::format(", raised to %.2f ms", new_res / 10000.) : std::string(queried ? ", left as is" : ", query unavailable"),
					before, raised ? measure_us() : before);
			}
			rsx::g_uwp_rsx_trace = fs::is_file(g_local_dir + "rsx_trace");
			// RSX thread sleeps instead of spinning while the game gives it nothing to do (us per check,
			// default 200 in RSXFIFO.cpp; "0" spins as RPCS3 does).
			if (fs::file f{g_local_dir + "rsx_idle_sleep"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				rsx::g_uwp_rsx_idle_sleep_us = std::min<u32>(v, 2000);
			}
			sys_log.always()("UWP: RSX idle sleep: %u us", rsx::g_uwp_rsx_idle_sleep_us);
			// The FIFO cache line holding PUT is copied without the atomic re-read (RSXFIFO.cpp).
			rsx::g_uwp_fifo_partial_line = !fs::is_file(g_local_dir + "fifo_partial_line_atomic");
			sys_log.always()("UWP: FIFO line at PUT: %s", rsx::g_uwp_fifo_partial_line ? "plain copy" : "atomic re-read");
			rsx::g_uwp_fifo_retry_cap = !fs::is_file(g_local_dir + "fifo_no_retry_cap");
			sys_log.always()("UWP: FIFO busy lines: %s", rsx::g_uwp_fifo_retry_cap ? "plain copy after 50 us" : "re-read until stable");
			if (fs::file f{g_local_dir + "usleep_spin"})
			{
				const u64 v = std::strtoull(f.to_string().c_str(), nullptr, 10);
				g_uwp_usleep_spin_us = std::clamp<u64>(v, 1, 5000);
			}
			sys_log.always()("UWP: usleep spin: last %u us", g_uwp_usleep_spin_us);
			// Off by default: on .51 CreatePipelineLibrary removed the D3D12 device on the Xbox.
			g_uwp_pso_library = fs::is_file(g_local_dir + "pso_library") && !fs::is_file(g_local_dir + "no_pso_library");
			sys_log.always()("UWP: D3D12 PSO library: %s", g_uwp_pso_library ? "on" : "off");
			g_mem_watch = !fs::is_file(g_local_dir + "no_mem_watch");
			sys_log.always()("UWP: app memory poll every second: %s", g_mem_watch ? "on" : "off");
			g_uwp_um_wait = fs::is_file(g_local_dir + "um_wait");
			sys_log.always()("UWP: CPU waitx %d, waitpkg %d; short sleeps %s", +utils::has_waitx(), +utils::has_waitpkg(),
				g_uwp_um_wait && utils::has_um_wait() ? "pause the core (um_wait)" : utils::has_appropriate_um_wait() ? "pause the core" : "yield");
			g_uwp_config_override_path = g_local_dir + "config_override.yml";
			// Stencil masks and depth bias are baked into the Vulkan pipelines so Dozen builds their
			// D3D12 PSOs in the background, not at the draw (hiccups in Portal 2). An empty
			// LocalState/dynamic_stencil_bias file brings back RPCS3's dynamic state.
			g_uwp_static_pipeline_state = !fs::is_file(g_local_dir + "dynamic_stencil_bias");
			sys_log.always()("UWP: stencil masks and depth bias as %s state", g_uwp_static_pipeline_state ? "pipeline" : "dynamic");
			// New shaders' SPIR-V compile on the pipeline compiler threads, not the RSX thread
			// (VKProgramPipeline.cpp). An empty LocalState/sync_shader_compile file keeps it on RSX.
			g_uwp_deferred_shader_compile = !fs::is_file(g_local_dir + "sync_shader_compile");
			sys_log.always()("UWP: shader SPIR-V compile on %s", g_uwp_deferred_shader_compile ? "the pipeline compiler threads" : "the RSX thread");
			// Each frame's 8 MB copy to the shell runs on a thread of its own, not the RSX thread
			// (swapchain_uwp.hpp). An empty LocalState/sync_present_copy file keeps it on RSX.
			vk::g_uwp_async_present_copy = !fs::is_file(g_local_dir + "sync_present_copy");
			sys_log.always()("UWP: frame copy to the shell on %s", vk::g_uwp_async_present_copy ? "its own thread" : "the RSX thread");
			// LLVM precompilation compiles every module in dev_flash (~580) before the XMB starts:
			// 36+ minutes on the first boot on the Xbox. Without it only the modules that load get
			// compiled (the rest when first used). An empty LocalState/precompile file turns it on.
			g_cfg.core.llvm_precompilation.set(fs::is_file(g_local_dir + "precompile"));
			uwp_couch::classic_sticks = fs::is_file(g_local_dir + "classic_sticks");
			uwp_pacing::standard = fs::is_file(g_local_dir + "lbp_standard_pacing");
			{
				fs::file setting{g_local_dir + "audio_recovery"};
				uwp_recovery::selected = uwp_recovery::parse(setting && setting.size() <= 16 ? setting.to_string() : "");
			}
			{
				fs::file setting{g_local_dir + "spu_mode"};
				uwp_spu::use_llvm_limit = fs::is_file(g_local_dir + "spu_use_llvm_limit");
				uwp_spu::selected = uwp_spu::saved_mode(setting && setting.size() <= 16 ? setting.to_string() : "",
					fs::is_file(g_local_dir + "spu_standard"));
			}
			uwp_xmb::standard = fs::is_file(g_local_dir + "xmb_standard");
			uwp_xmb::background = fs::is_file(g_local_dir + "background_compile");
			uwp_xmb::disabled = fs::is_file(g_local_dir + "no_background_compile");
			// Measured on the Xbox XMB: Mega SPU blocks are safe and marginally faster.
			g_cfg.core.spu_block_size.set(spu_block_size_type::mega);
			// The shader interpreter costs ~1.5 GB of the 5 GB and ~20 s of XMB load on the Xbox,
			// with no fps gain; Relaxed ZCULL Sync breaks RSX pipelines on Dozen.
			g_cfg.video.shadermode.set(shader_mode::async_recompiler);
			g_cfg.video.relaxed_zcull_sync.set(false);
			// Dozen reports 4 GB of video memory, but on the Xbox it comes out of the app's 5 GB, so
			// the texture and surface caches only start evicting long after the app is out of memory
			// (Watch Dogs). Cap it; LocalState/vram_limit holds another size in MB (256-65536).
			{
				u32 vram_mb = 1536;
				if (fs::file f{g_local_dir + "vram_limit"})
				{
					const std::string text = f.to_string();
					const u32 v = static_cast<u32>(std::strtoul(text.c_str(), nullptr, 10));
					if (v >= 256 && v <= 65536)
						vram_mb = v;
				}
				g_cfg.video.vk.vram_allocation_limit.set(vram_mb);
				sys_log.always()("UWP: VRAM allocation limit: %u MB", vram_mb);
			}
			// Largest descriptor subpool per shader program (RPCS3 default 4096 sets); test switch.
			if (fs::file f{g_local_dir + "desc_pool_max"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v >= 16 && v <= 4096)
					g_uwp_desc_pool_max = v;
				sys_log.always()("UWP: descriptor pool max sets: %u", g_uwp_desc_pool_max);
			}
			// Live graphics pipelines kept before idle ones are evicted (0 = keep all, as upstream).
			if (fs::file f{g_local_dir + "pipeline_limit"})
			{
				uwp_work::custom_pipeline_limit = true;
				g_uwp_pipeline_limit = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
			}
			sys_log.always()("UWP: pipeline limit: %u", g_uwp_pipeline_limit);
			// PS3 networking: RPCS3 ships with the network "Disconnected"; turn it on once so the XMB
			// and games see an internet connection (the menu's Network setting can switch it off again,
			// which then sticks). PSN stays off until an RPCN login succeeds (Settings > RPCN account).
			if (!fs::is_file(g_local_dir + "net_default_set"))
			{
				g_cfg.net.net_active.set(np_internet_status::enabled);
				fs::write_file(g_local_dir + "net_default_set", fs::rewrite, std::string_view("1"));
			}
			// An empty LocalState/no_network file forces it off for test runs (back on once removed).
			if (fs::is_file(g_local_dir + "no_network"))
			{
				g_cfg.net.net_active.set(np_internet_status::disabled);
				fs::write_file(g_local_dir + "net_forced_off", fs::rewrite, std::string_view("1"));
			}
			else if (fs::is_file(g_local_dir + "net_forced_off"))
			{
				g_cfg.net.net_active.set(np_internet_status::enabled);
				fs::remove_file(g_local_dir + "net_forced_off");
			}
			sys_log.always()("UWP: network: %s, PSN: %s", g_cfg.net.net_active.get(), g_cfg.net.psn_status.get());

			// Stats overlay (menu Settings toggle, off by default): top right, PS3 firmware font sized
			// for a TV. Full detail (FPS, CPU, GPU) is the default once; the menu can change it.
			g_cfg.video.perf_overlay.position.set(screen_quadrant::top_right);
			g_cfg.video.perf_overlay.font_size.set(14);
			g_cfg.video.perf_overlay.margin_x.set(3);
			g_cfg.video.perf_overlay.margin_y.set(4);
			g_cfg.video.perf_overlay.opacity.set(90); // the XMB clock under it showed through at 70
			if (!fs::is_file(g_local_dir + "stats_overlay_defaults"))
			{
				g_cfg.video.perf_overlay.level.set(detail_level::high);
				fs::write_file(g_local_dir + "stats_overlay_defaults", fs::rewrite, std::string_view{"1"});
			}

			// Migrate the old default once. Keep explicit non-default latency,
			// disabled buffering and game-specific overrides. 34 ms remains selectable.
			if (!fs::is_file(g_local_dir + "audio_buffer_v31"))
			{
				if (g_cfg.audio.enable_buffering && g_cfg.audio.desired_buffer_duration == 34)
					g_cfg.audio.desired_buffer_duration.set(uwp_audio::default_ms);
				fs::write_file(g_local_dir + "audio_buffer_v31", fs::rewrite, std::string_view{"1"});
			}

			// An early PPU test wrote dev_hdd0/game/TEST12345 without a PARAM.SFO, which the
			// XMB lists as "Corrupted Data"; Device Portal cannot delete folders, so drop it here.
			const std::string stray_game = g_cfg_vfs.get(g_cfg_vfs.dev_hdd0) + "game/TEST12345";
			if (fs::is_dir(stray_game) && !fs::is_file(stray_game + "/PARAM.SFO"))
				sys_log.always()("UWP: removing stray %s: %s", stray_game, fs::remove_all(stray_game));

			Emulator::SaveSettings(g_cfg.to_string(), {});

			uwp_frontend::init({g_local_dir, get_package_dir(), [](std::function<void()> func)
			{
				g_emu_callbacks.call_from_main_thread(std::move(func), nullptr);
			}, g_no_storage});

			// The app opens its controller menu; the XMB is started from the Games tab. A
			// LocalState/autoboot file (used by the remote test runs) boots straight away instead:
			// the XMB if it contains "xmb", an installed game if it holds a title ID (BLUS12345),
			// a game folder or .iso if it holds a path, otherwise the first program in LocalState/boot/.
			const std::string xmb_path = g_cfg_vfs.get_dev_flash() + "vsh/module/vsh.self";
			if (start_autotest())
			{
				// A batch test run (LocalState/autotest) boots its programs itself.
			}
			else if (fs::is_file(g_local_dir + "autoboot"))
			{
				fs::file f(g_local_dir + "autoboot");
				const std::string what = f ? fmt::trim(f.to_string(), " \t\r\n") : std::string();
				const std::string hdd0_game = g_cfg_vfs.get(g_cfg_vfs.dev_hdd0) + "game/" + what;
				std::string target;
				if (what == "xmb")
					target = xmb_path;
				else if (what.size() == 9 && fs::is_dir(hdd0_game))
					target = hdd0_game;
				else if (!what.empty() && fs::exists(what))
					target = what;
				else
					target = find_boot_target();
				if (!uwp_frontend::boot(target))
					g_state = shell_state::failed;
			}

			// Serve main-thread requests for as long as the app lives (shutdown needs them too).
			for (u32 ticks = 1;; ticks++)
			{
				uwp_diagnostics::main_beat.beat();
				++uwp_diagnostics::main_loop;
				uwp_diagnostics::at(uwp_diagnostics::lane::main, uwp_diagnostics::unit::main, 24, __LINE__ + 1);
				run_main_thread_queue();
				uwp_diagnostics::at(uwp_diagnostics::lane::main, uwp_diagnostics::unit::main, 25, __LINE__ + 1);
				Sleep(10);
				run_autotest();
				uwp_diagnostics::at(uwp_diagnostics::lane::main, uwp_diagnostics::unit::main, 26, __LINE__ + 1);
				start_background_precompile(ticks);
				if (ticks % 20 == 0) flush_completed_trace();

				if (g_state == shell_state::booting || g_state == shell_state::running)
				{
					uwp_diagnostics::at(uwp_diagnostics::lane::main, uwp_diagnostics::unit::main, 27, __LINE__ + 1);
					watch_app_memory(ticks);
					uwp_diagnostics::at(uwp_diagnostics::lane::main, uwp_diagnostics::unit::main, 28, __LINE__ + 1);
					report_stall();
				}
			}
		}

		log_app_memory("end");
		return 0;
	}

	// Batch test runs for stress tests and benchmarks. LocalState/autotest names a folder of PS3
	// programs (.elf/.self; SPU images .spu.elf are skipped), or holds "bench" for the ones the
	// package ships in test/stress/ (uwp/bench and ps3autotests). They boot one
	// after another; each runs until it exits or for at most 300 s (or the seconds on the file's
	// second line). Their TTY output (and an output.txt they write next to themselves) and run time
	// go to LocalState/autotest_results.txt. The file is renamed to autotest.done before the first
	// boot, so a batch that is cut off never starts again when the app is next opened.
	struct autotest_batch
	{
		std::vector<std::string> programs;
		usz next = 0;
		bool running = false;
		bool timed_out = false;
		u32 limit_s = 300;
		u64 tty_start = 0;
		std::chrono::steady_clock::time_point started;
		std::chrono::steady_clock::time_point batch_started;
	};

	autotest_batch* g_autotest = nullptr;

	void autotest_write(const std::string& text)
	{
		fs::file f(g_local_dir + "autotest_results.txt", fs::write + fs::create + fs::append);
		if (f)
			f.write(text);
	}

	bool start_autotest()
	{
		if (!fs::is_file(g_local_dir + "autotest"))
			return false;

		const std::string spec = fs::file(g_local_dir + "autotest").to_string();
		fs::rename(g_local_dir + "autotest", g_local_dir + "autotest.done", true);

		const auto lines = fmt::split(spec, {"\n", "\r"});
		std::string what = lines.empty() ? std::string() : fmt::trim(lines[0], " \t");
		auto batch = std::make_unique<autotest_batch>();
		if (lines.size() > 1)
			batch->limit_s = std::clamp<u32>(static_cast<u32>(std::strtoul(lines[1].c_str(), nullptr, 10)), 5, 3600);

		// Lines after the second are a config override (YAML, as in config.yml) for every program,
		// e.g. "Core:" and "  Preferred SPU Threads: 4": written as <program>.yml, RPCS3's custom
		// config next to an ELF. A/B runs of a setting need no app change.
		std::string config;
		for (usz i = 0, nl = 0; i < spec.size(); i++)
		{
			if (spec[i] == '\n' && ++nl == 2)
			{
				config = spec.substr(i + 1);
				break;
			}
		}
		if (config.find_first_not_of(" \t\r\n") == umax)
			config.clear();

		// "benchonly": only bench.elf (quick A/B runs).
		std::string dir = what == "bench" || what == "benchonly" || what.empty() ? get_package_dir() + "test/stress/" : what;
		if (!dir.ends_with('/') && !dir.ends_with('\\'))
			dir += '/';

		// The package is read-only and some tests write output.txt next to themselves: run copies.
		if (dir.starts_with(get_package_dir()))
		{
			const std::string copy = g_local_dir + "autotest_programs/";
			fs::remove_all(copy, false);
			std::vector<std::string> sub{""};
			for (usz i = 0; i < sub.size(); i++)
			{
				fs::create_path(copy + sub[i]);
				for (const auto& entry : fs::dir(dir + sub[i]))
				{
					if (entry.name == "." || entry.name == "..")
						continue;
					if (entry.is_directory)
						sub.push_back(sub[i] + entry.name + '/');
					else
						fs::copy_file(dir + sub[i] + entry.name, copy + sub[i] + entry.name, true);
				}
			}
			dir = copy;
		}

		// Folders are walked one level deep (ps3autotests keeps one test per folder).
		std::vector<std::string> dirs{dir};
		for (usz i = 0; i < dirs.size(); i++)
		{
			for (const auto& entry : fs::dir(dirs[i]))
			{
				if (entry.name == "." || entry.name == "..")
					continue;
				if (entry.is_directory)
				{
					if (i == 0)
						dirs.push_back(dirs[i] + entry.name + '/');
				}
				else if ((entry.name.ends_with(".elf") || entry.name.ends_with(".self")) && !entry.name.ends_with(".spu.elf"))
				{
					batch->programs.push_back(dirs[i] + entry.name);
				}
			}
		}
		std::sort(batch->programs.begin(), batch->programs.end());
		if (what == "benchonly")
			std::erase_if(batch->programs, [](const std::string& p) { return !p.ends_with("/bench.elf"); });
		for (const auto& prog : batch->programs)
		{
			if (!config.empty())
				fs::write_file(prog + ".yml", fs::rewrite, config);
			else if (prog.starts_with(g_local_dir))
				fs::remove_file(prog + ".yml");
		}

		fs::remove_file(g_local_dir + "autotest_results.txt");
		autotest_write(fmt::format("AUTOTEST %s: %u programs, %u s limit each, PPU %s, SPU %s, usleep spin %u us\n", dir, batch->programs.size(), batch->limit_s,
			g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_uwp_usleep_spin_us));
		if (!config.empty())
			autotest_write(fmt::format("CONFIG\n%s%sEND CONFIG\n", config, config.ends_with('\n') ? "" : "\n"));
		sys_log.always()("UWP autotest: %u programs from %s", batch->programs.size(), dir);
		batch->batch_started = std::chrono::steady_clock::now();
		g_autotest = batch.release();
		return true;
	}

	void run_autotest()
	{
		autotest_batch* b = g_autotest;
		if (!b)
			return;

		const auto now = std::chrono::steady_clock::now();
		const std::string tty_path = fs::get_log_dir() + "TTY.log";

		if (b->running)
		{
			if (!Emu.IsStopped(true))
			{
				if (!b->timed_out && now - b->started > std::chrono::seconds(b->limit_s))
				{
					b->timed_out = true;
					sys_log.always()("UWP autotest: time limit reached, stopping");
					Emu.GracefulShutdown(false, true);
				}
				return;
			}

			const std::string& path = b->programs[b->next];
			const double secs = std::chrono::duration<double>(now - b->started).count();
			logs::listener::sync_all();
			std::string out;
			if (fs::file tty{tty_path}; tty && tty.size() > b->tty_start)
			{
				out.resize(tty.size() - b->tty_start);
				out.resize(tty.read_at(b->tty_start, out.data(), out.size()));
			}
			const std::string output_txt = path.substr(0, path.find_last_of("/\\") + 1) + "output.txt";
			if (fs::file f{output_txt})
			{
				out += "--- output.txt ---\n" + f.to_string();
				f.close();
				fs::remove_file(output_txt);
			}
			if (!out.empty() && !out.ends_with('\n'))
				out += '\n';
			const char* how = b->timed_out ? "timeout" : g_state == shell_state::failed ? "failed" : "ok";
			autotest_write(fmt::format("%sEND %s %s %.3fs\n", out, path, how, secs));
			sys_log.always()("UWP autotest: %s %s after %.3fs", path, how, secs);
			b->running = false;
			b->next++;
			return;
		}

		if (b->next >= b->programs.size())
		{
			const double secs = std::chrono::duration<double>(now - b->batch_started).count();
			autotest_write(fmt::format("AUTOTEST done in %.1fs\n", secs));
			sys_log.always()("UWP autotest: done");
			g_autotest = nullptr;
			delete b;
			return;
		}

		if (!Emu.IsStopped(true))
			return;

		const std::string& path = b->programs[b->next];
		b->tty_start = fs::file(tty_path).size();
		b->timed_out = false;
		b->started = now;
		autotest_write(fmt::format("RUN %s\n", path));
		g_state = shell_state::booting;
		if (!uwp_frontend::boot(path))
		{
			autotest_write(fmt::format("END %s boot-failed 0s\n", path));
			b->next++;
			return;
		}
		b->running = true;
	}

	// Cold boot only needs the code Home actually loads. Users can opt in to a
	// low-priority sweep of other plugins after Home has been running for 30 s.
	void start_background_precompile(u32 ticks)
	{
		static u32 since = 0;
		static u64 serial0 = 0;
		static bool started = false;

		if (g_state != shell_state::running || !uwp_xmb::background.load() || Emu.IsStopped(true))
		{
			since = 0;
			started = false;
			return;
		}

		if (started || !Emu.IsVsh() || g_cfg.core.ppu_decoder != ppu_decoder_type::llvm ||
			!uwp_xmb::background_enabled(uwp_xmb::background.load(), uwp_xmb::disabled.load(), g_cfg.core.llvm_precompilation.get()))
			return;

		u64 serial;
		{
			std::lock_guard lock(g_frame_mutex);
			serial = g_frame_serial;
		}

		if (!since)
		{
			since = ticks;
			serial0 = serial;
			return;
		}

		if (ticks - since < 3000 || serial == serial0)
			return;

		started = true;

		const std::string done_path = g_local_dir + "background_compile_done";
		// Package updates alone do not change the cache format.
		std::string stamp = fmt::format("v9|%s|%s|%s", uwp_xmb::standard.load() ? "std" : "xmb1", utils::get_firmware_version(), fs::get_cache_dir());
		if (fs::file f{done_path}; f && f.to_string() == stamp)
			return;

		sys_log.always()("UWP: compiling the remaining dev_flash PPU modules in the background");
		g_fxo->init<named_thread>("PPU Background Compiler"sv, [done_path, stamp = std::move(stamp)]()
		{
			thread_ctrl::scoped_priority low_prio(-1);
			// Libraries only: precompiling executables swaps out the running XMB's main module.
			g_ppu_precompile_prx_only = true;
			const u64 start = get_system_time();
			for (const char* dir : {"/dev_flash/vsh/module/", "/dev_flash/sys/internal/", "/dev_flash/sys/external/"})
			{
				if (Emu.IsStopped())
					break;
				std::vector<std::string> dirs{vfs::get(dir)};
				const u64 dir_start = get_system_time();
				ppu_precompile(dirs, nullptr, false);
				sys_log.notice("UWP: background PPU compile of %s took %us", dir, (get_system_time() - dir_start) / 1'000'000);
			}
			const bool stopped = Emu.IsStopped();
			if (!stopped)
				fs::write_file(done_path, fs::rewrite, stamp);
			sys_log.always()("UWP: background PPU compile %s after %us", stopped ? "stopped" : "finished", (get_system_time() - start) / 1'000'000);
		});
	}

	// Sample host CPU time independently of guest readiness, only during the manual trial.
	void sample_guest_cpu()
	{
		static std::unordered_map<u32, u64> prior, next;
		static u32 old_epoch = 0;
		static u64 last = 0;
		const auto epoch = uwp_guest_trace::current();
		if (!(epoch & 1u)) return;
		const u64 now = get_system_time();
		if (epoch != old_epoch)
		{
			old_epoch = epoch;
			last = 0;
			prior.clear();
		}
		if (last && now - last < 100'000) return;
		uwp_guest_trace::cpu_sample sample{};
		sample.interval = last ? now - last : 0;
		next.clear();
		const auto observe = [&](u32 id, auto& thread, bool spu)
		{
			const auto flags = +thread.state;
			if (!is_stopped(flags))
			{
				const bool blocked = !!(flags & (cpu_flag::wait + cpu_flag::pause + cpu_flag::suspend));
				if (spu) (blocked ? sample.spu_wait : sample.spu_ready)++;
				else (blocked ? sample.ppu_wait : sample.ppu_ready)++;
			}
			const auto time = thread_ctrl::get_cpu_time_us(thread);
			if (time)
			{
				next[id] = time;
				if (const auto it = prior.find(id); it != prior.end() && time >= it->second)
				{
					if (spu) { sample.spu_time += time - it->second; ++sample.spu_valid; }
					else { sample.ppu_time += time - it->second; ++sample.ppu_valid; }
				}
			}
		};
		idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
		{
			observe(id, static_cast<named_thread<ppu_thread>&>(ppu), false);
		});
		idm::select<named_thread<spu_thread>>([&](u32 id, spu_thread& spu)
		{
			observe(id, static_cast<named_thread<spu_thread>&>(spu), true);
		});
		prior.swap(next);
		last = now;
		std::lock_guard lock(g_frame_mutex);
		if (g_guest_trace.capturing && epoch == uwp_guest_trace::current())
		{
			sample.sampled_at = g_frame_timing.trial.time;
			g_guest_trace.cpu = sample;
		}
	}

	// The renderer only appends records. Export once on the main worker
	// after the test completes, even if nobody opens its result card.
	void flush_completed_trace()
	{
		// The stop callback also flushes. Finish an in-flight export before
		// sealing this game's log interval, even on immediate exit.
		static std::mutex exporter;
		std::lock_guard export_lock(exporter);
		std::vector<uwp_guest_trace::frame> rows;
		bool truncated = false;
		u64 generation = 0;
		decltype(uwp_pacing::yield_snapshot()) poll{};
		uwp_pacing::assist_sample stats{};
		optimizer_sample optim{};
		{
			std::lock_guard lock(g_frame_mutex);
			if (g_frame_timing.trial.time < 30'000'000 || g_guest_trace.saved ||
				g_guest_trace.failed || g_guest_trace.rows.empty()) return;
			rows = g_guest_trace.rows;
			truncated = g_guest_trace.truncated;
			generation = g_trace_generation;
			poll = g_yield_delta;
			stats = g_assist_delta;
			optim = g_optimizer_delta;
			g_guest_trace.failed = true; // one exporter owns this generation
		}
		const auto folder = get_local_state_dir() + "diagnostics/";
		fs::create_path(folder);
		if (uwp_pacing::active.load())
		{
			sys_log.always()("UWP SPU assist (30 s): %u checks, %u changes, %u scans, %u us elapsed, %u stamp wakes",
				stats[uwp_pacing::attempts], stats[uwp_pacing::ready], stats[uwp_pacing::scans],
				stats[uwp_pacing::elapsed_us], stats[uwp_pacing::stamp_wakes]);
			sys_log.always()("UWP SPU routing (30 s): %u cooldown skips, %u redirected checks, %u changes, %u registration retries, %u recovered",
				stats[uwp_pacing::cooldown_skips], stats[uwp_pacing::redirected_checks], stats[uwp_pacing::redirected_hits],
				stats[uwp_pacing::registry_retries], stats[uwp_pacing::registry_recovered]);
			sys_log.always()("UWP SPU progress (30 s): %u generation retries, %u changes, %u direct monitors, %u direct generation changes, %u budget skips",
				stats[uwp_pacing::generation_retries], stats[uwp_pacing::generation_hits], stats[uwp_pacing::direct_monitors],
				stats[uwp_pacing::direct_changes], stats[uwp_pacing::budget_skips]);
			sys_log.always()("UWP SPU relay (30 s): %u reclaimed slices, %u peer checks, %u peer wakes, %u throttled, %u yield scans, %u changed, %u yield wakes",
				stats[uwp_pacing::reclaimed_slices], stats[uwp_pacing::relay_checks], stats[uwp_pacing::relay_wakes],
				stats[uwp_pacing::relay_limited], poll[0], poll[1], poll[2]);
			sys_log.always()("UWP SPU data (30 s): %u checks, %u resumes, %u data only, %u scans, %u us elapsed, %u budget skips",
				stats[uwp_pacing::line_checks], stats[uwp_pacing::line_resumes], stats[uwp_pacing::line_data_only],
				stats[uwp_pacing::line_scans], stats[uwp_pacing::line_elapsed_us], stats[uwp_pacing::line_budget_skips]);
			sys_log.always()("UWP SPU heap (30 s): %u candidates, %u monitors, %u resumes, %u notifier changes, %u generation changes, %u us elapsed",
				stats[uwp_pacing::heap_candidates], stats[uwp_pacing::heap_checks], stats[uwp_pacing::heap_resumes],
				stats[uwp_pacing::heap_signals], stats[uwp_pacing::heap_stamps], stats[uwp_pacing::heap_elapsed_us]);
			sys_log.always()("UWP SPU LR parks >=1 ms (30 s): %u during label wait, %u us total, %u unchanged notifier, %u other starts",
				stats[uwp_pacing::label_parks], stats[uwp_pacing::label_park_time], stats[uwp_pacing::label_unchanged],
				stats[uwp_pacing::other_parks]);
			sys_log.always()("UWP optimizer (30 s): %u queued, %u optimized, %u new memory waits, %u still waiting",
				optim.queued, optim.optimized, optim.stalls, optim.waiting);
			sys_log.always()("UWP short PPU sleeps (30 s): %u at 1-100 us, %u at 30 us, %u adaptive pending, %u repeated (%u late by >=32 us, %u monitored), %u scans, %u changed, %u wakes",
				poll[3], poll[4], poll[5], poll[6], poll[7], poll[8], poll[9], poll[10], poll[11]);
			sys_log.always()("UWP PPU poll timing (30 s): %u us inside LV2 sleep handoff, %u deadlines reached in handoff, %u zero yields sampled (1/16), %u pending",
				poll[12], poll[13], poll[14], poll[15]);
			sys_log.always()("UWP PPU zero yields outside label waits (30 s): %u deferred checks, %u SPU wakes", poll[16], poll[17]);
		}
		uwp_guest_trace::writer_report writers;
		for (const auto& row : rows) writers.add(row);
		sys_log.always()("UWP label attribution (30 s): %u waits with SPU writes in %u frames, %u unknown and %u overflow frames",
			writers.observed, writers.frames, writers.unknown, writers.overflow);
		for (const auto& g : writers.sites)
		{
			if (!g.count) break;
			sys_log.always()("UWP longest pre-write per frame (30 s): SPU index %u, last PC 0x%05x, %u frames (%u over 50 ms), %u us mean, %u us peak",
				g.site.worker(), g.site.pc(), g.count, g.slow, g.total / g.count, g.peak);
		}
		const auto csv = uwp_guest_trace::csv(rows, truncated, uwp_guest_trace::csv_format::local);
		const bool saved = fs::write_file(folder + "guest-trace.csv", fs::rewrite, csv);
		if (uwp_diagnostics::paired())
			uwp_diagnostics::queue_guest_trace(csv);
		std::lock_guard lock(g_frame_mutex);
		if (generation == g_trace_generation)
		{
			g_guest_trace.saved = saved;
			g_guest_trace.failed = !saved;
		}
	}

	// Animated loads can continually reset the stall logger. Sample only
	// on the shell's emulator loop and skip a busy ID table without waiting.
	void sample_loading_waits(u64 now, u32 epoch, uwp_stall_calls::sleep_observer& sleepers)
	{
		static uwp_loading_probe::instant next{}, previous{};
		static uwp_stall_calls::sleep_observer transition;
		static u32 quiet_scans{};
		static uwp_guest_progress::observer guest;
		static u32 last_epoch{}, scans{};
		if (!uwp_diagnostics::paired()) return;
		if (epoch != last_epoch)
		{
			last_epoch = epoch;
			next = previous = scans = 0;
		}
		if (!uwp_loading_probe::due(now, next)) return;
		const auto live = [epoch]
		{
			return epoch == uwp_guest_progress::generation.load() && !uwp_diagnostics::paused.load() &&
				!uwp_diagnostics::suspended.load() && uwp_diagnostics::shutdown_step.load() == uwp_diagnostics::exit_step::running;
		};
		if (!live()) return;
		// Saved program counters are sampled as in the stall observer. Compare
		// only adjacent scans and publish the movement bits, never the values.
		if (now < previous || now - previous > 4'000) scans = 0;
		previous = now;
		if (!scans) quiet_scans = 0;
		guest.begin(++scans);
		const bool watch = uwp_pacing::transition33.enabled.load(std::memory_order_relaxed);
		const bool quiet = watch && uwp_pacing::transition33.tracking.load(std::memory_order_relaxed);
		if (quiet) transition.begin(epoch, now, ++quiet_scans);
		else
		{
			quiet_scans = 0;
			if (watch) transition.baseline(epoch, now);
		}
		{
			std::shared_lock lock(id_manager::g_mutex, std::try_to_lock);
			if (!lock)
			{
				scans = 0;
				if (live()) uwp_loading_probe::busy();
				return;
			}
			sleepers.baseline(epoch, now);
			idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
			{
				const auto flags = +ppu.state;
				if (is_stopped(flags)) return;
				const auto stamp = ppu.uwp_sleep_stamp.load();
				sleepers.running(id, stamp);
				// LV2 sets suspend for a normal blocked syscall. Inspect
				// these sleepers separately from the runnable PC sample.
				if (watch)
				{
					const bool parked = (flags & cpu_flag::wait) && (flags & cpu_flag::suspend) &&
						!(flags & (cpu_flag::pause + cpu_flag::signal));
					bool persistent = false;
					if (quiet)
					{
						const char* call = parked ? atomic_storage<const char*>::load(ppu.current_function) : nullptr;
						const auto kind = parked ? uwp_stall_calls::classify(call ? call : "") : 0u;
						persistent = transition.observe(id, stamp, kind, parked, false) && kind == (1u << 18);
					}
					else transition.running(id, stamp);
					if (parked) uwp_transition_semaphore::trace.sample(id, stamp, persistent, id == ppu_thread::id_base);
				}
				if (flags & (cpu_flag::pause + cpu_flag::suspend)) return;
				const bool waiting = !!(flags & cpu_flag::wait);
				const char* f = waiting ? atomic_storage<const char*>::load(ppu.current_function) : nullptr;
				guest.ppu(id, atomic_storage<u32>::load(ppu.cia), waiting, f && !uwp_loading_probe::np_call(f) ? f : nullptr);
			}, std::false_type{});
			idm::select<named_thread<spu_thread>>([&](u32 id, spu_thread& spu)
			{
				const auto flags = +spu.state;
				if (is_stopped(flags) || (flags & (cpu_flag::pause + cpu_flag::suspend))) return;
				guest.spu(id, atomic_storage<u32>::load(spu.pc), !!(flags & cpu_flag::wait));
			}, std::false_type{});
		}
		if (live())
		{
			if (quiet) uwp_stall_calls::quiet35.record(transition.read());
			uwp_loading_probe::publish(guest.result());
		}
	}

	// Keep the first 20 detailed samples local. Continue the numeric observations
	// through the monitor's 30 s capture. Measure actual elapsed time because
	// one main-loop iteration can take considerably longer than Sleep(10).
	void report_stall()
	{
		static uwp_guest_progress::observer guest;
		static uwp_stall_calls::sleep_observer sleepers;
		static u64 last_serial{}, last_change{}, last_sample{};
		static u32 reports{}, last_epoch{};
		const u32 epoch = uwp_guest_progress::generation.load();

		if (Emu.IsStopped(true) || !Emu.IsRunning() || uwp_diagnostics::paused.load() || uwp_diagnostics::suspended.load() ||
			uwp_diagnostics::shutdown_step.load() != uwp_diagnostics::exit_step::running)
		{
			if (reports) uwp_guest_progress::publish(epoch, {});
			last_change = 0;
			reports = 0;
			return;
		}

		sample_guest_cpu();
		u64 serial;
		{
			std::lock_guard lock(g_frame_mutex);
			serial = g_frame_serial;
		}

		const u64 now = uwp_diagnostics::millis();
		if (serial && serial != last_serial && last_change && epoch == last_epoch)
			sample_loading_waits(now, epoch, sleepers);
		if (serial != last_serial || !last_change || epoch != last_epoch)
		{
			if (reports && epoch == last_epoch)
			{
				uwp_guest_progress::publish(epoch, {});
				sys_log.always()("UWP stall: frames resumed after %.2fs", (now - last_change) / 1000.0);
			}
			last_epoch = epoch;
			last_serial = serial;
			last_sample = last_change = now;
			reports = 0;
			return;
		}

		// Keep long sign-in and streaming stalls fresh after the first 31
		// observations, without extending the local detailed logging burst.
		if (now - last_sample < (reports >= 31 ? 5000u : 1000u))
			return;

		last_sample = now;
		guest.begin(++reports);
		sleepers.begin(epoch, now, reports);
		const bool detail = reports <= 20;
		std::string out;
		if (detail) out = fmt::format("UWP stall: no new frame for %.0fs (frame %u):", (now - last_change) / 1000.0, serial);
		const auto blocked = cpu_flag::wait + cpu_flag::pause + cpu_flag::suspend;
		u32 calls = 0;
		auto receiver = uwp_queue_trace::receiver_peak.snapshot();
		idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
		{
			const auto flags = +ppu.state;
			const auto pc = atomic_storage<u32>::load(ppu.cia);
			const char* func = atomic_storage<const char*>::load(ppu.current_function);
			const u32 call = !is_stopped(flags) && (flags & blocked) ? uwp_stall_calls::classify(func ? func : "") : 0;
			if (receiver.id() && id == receiver.id())
				receiver.match(!!(flags & cpu_flag::wait), !!(flags & cpu_flag::suspend), !!(flags & cpu_flag::pause),
					!!(flags & cpu_flag::signal), !!(flags & cpu_flag::memory), is_stopped(flags), call);
			if (!is_stopped(flags))
			{
				sleepers.observe(id, ppu.uwp_sleep_stamp.load(), call,
					!!(flags & cpu_flag::wait) && !!(flags & cpu_flag::suspend) && !(flags & cpu_flag::signal),
					id == ppu_thread::id_base);
				guest.ppu(id, pc, !!(flags & blocked), func);
				calls |= call;
			}
			if (!detail) return;
			const char* last = atomic_storage<const char*>::load(ppu.last_function);
			fmt::append(out, "\n  %s: cia=0x%x state=%s func=%s last=%s", ppu.get_name(), pc, flags,
				func ? func : "-", last ? last : "-");
		});
		idm::select<named_thread<spu_thread>>([&](u32 id, spu_thread& spu)
		{
			const auto flags = +spu.state;
			const auto pc = atomic_storage<u32>::load(spu.pc);
			if (!is_stopped(flags)) guest.spu(id, pc, !!(flags & blocked));
			if (detail) fmt::append(out, "\n  %s: pc=0x%x state=%s", spu.get_name(), pc, flags);
		});
		if (const auto render = rsx::get_current_renderer(); render && render->ctrl)
		{
			const u32 get = +render->ctrl->get, put = +render->ctrl->put;
			guest.fifo(get, put);
			if (detail) fmt::append(out, "\n  RSX: get=0x%x put=0x%x last semaphore 0x%x (cmd at 0x%x)", get, put,
				render->last_sema_addr, render->last_sema_cmd);
		}
		const auto summary = guest.result();
		if (uwp_diagnostics::paired() && epoch == uwp_guest_progress::generation.load())
		{
			uwp_queue_trace::receiver_peak.observe(receiver, now);
			uwp_stall_calls::gaps.observe(calls, reports == 1, now - last_change, sleepers.read());
		}
		uwp_diagnostics::rsx_pending = summary.rsx;
		uwp_guest_progress::publish(epoch, summary);
		if (!detail) return;
		fmt::append(out, "\n  GPU waits: DMA=%u submit=%u readback=%u shell-copy=%u Present=%u",
			uwp_rsx::dma_waits.load(std::memory_order_relaxed), uwp_rsx::queue_submits.load(std::memory_order_relaxed),
			uwp_rsx::readback_waits.load(std::memory_order_relaxed), uwp_rsx::shell_copies.load(std::memory_order_relaxed),
			uwp_rsx::shell_presents.load(std::memory_order_relaxed));
		sys_log.always()("%s", out);
	}

	// The newest frame from the emulator, uploaded into a texture of the shell's device; shared by the
	// XAML shell's render thread and the software-drawn menu's loop.
	struct game_frame
	{
		bool have_frame = false;
		bool frame_live = false; // a frame counts as live until it has gone a second without changing
		ID3D11Texture2D* texture = nullptr;
		u64 serial = 0; // Last submitted image observed under g_frame_mutex.
		const u8* pixels = nullptr; // Owned by the render thread until its next update.
		u64 generation = 0;
	};

	game_frame update_game_frame(ID3D11Device* dev, ID3D11DeviceContext* ctx, shell_state st)
	{
		// Only the presentation thread may release its last CPU image and texture.
		// Never zero the producer serial here: the next game may have submitted already.
		static u64 shown_serial = 0, generation = 0;
		static ID3D11Texture2D* frame_tex = nullptr;
		static std::vector<u8> shown_pixels;
		const bool presenting = st == shell_state::running || st == shell_state::booting;
		bool have_frame = false, upload = false, trim = false, clarity = false;
		u64 serial = 0;
		{
			uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 30, __LINE__ + 1);
			uwp_diagnostics::enter_shell(uwp_diagnostics::shell_phase::frame_lock);
			std::lock_guard lock(g_frame_mutex);
			uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 31, __LINE__ + 1);
			uwp_diagnostics::enter_shell(uwp_diagnostics::shell_phase::acquire);
			if (generation != g_display_generation)
			{
				generation = g_display_generation;
				// Skip the idle trim if the next game has submitted a frame already.
				trim = !g_frame_serial;
				shown_serial = 0;
				std::vector<u8>().swap(shown_pixels);
				if (frame_tex)
				{
					frame_tex->Release();
					frame_tex = nullptr;
				}
			}
			serial = g_frame_serial;
			if (presenting && serial && g_frame_width == uwp_output::active.width && g_frame_height == uwp_output::active.height)
			{
				if (!uwp_output::active.direct && !frame_tex)
				{
					D3D11_TEXTURE2D_DESC td{};
					td.Width = uwp_output::active.width;
					td.Height = uwp_output::active.height;
					td.MipLevels = 1;
					td.ArraySize = 1;
					td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
					td.SampleDesc.Count = 1;
					td.Usage = D3D11_USAGE_DEFAULT;
					dev->CreateTexture2D(&td, nullptr, &frame_tex);
				}
				if ((uwp_output::active.direct || frame_tex) && shown_serial != g_frame_serial)
				{
					g_frame_pixels.swap(shown_pixels);
					clarity = g_frame_clarity;
					shown_serial = g_frame_serial;
					upload = true;
				}
				have_frame = uwp_output::active.direct ? !shown_pixels.empty() : frame_tex != nullptr;
			}
		}
		// The D3D11 shell outlives the game's Vulkan device. Retire driver staging
		// once per idle transition on the context's thread, outside g_frame_mutex.
		if (trim && dev && ctx)
		{
			ctx->Flush();
			IDXGIDevice3* dxdev = nullptr;
			const HRESULT hr = dev->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxdev));
			if (SUCCEEDED(hr))
			{
				dxdev->Trim();
				dxdev->Release();
				sys_log.notice("UWP: trimmed the shell D3D11 device after game stop");
			}
			else
				sys_log.notice("UWP: shell D3D11 trim unavailable (0x%08x)", static_cast<u32>(hr));
		}
		if (!presenting)
			return {};
		// Filter only the new, privately owned display copy. Repeated
		// presents reuse it without a second pass or a held frame lock.
		static const bool wide_clarity = utils::has_avx2();
		if (clarity && uwp_output::clarity_720(shown_pixels, wide_clarity))
			g_filtered_frames.fetch_add(1, std::memory_order_relaxed);
		if (upload && frame_tex)
			ctx->UpdateSubresource(frame_tex, 0, nullptr, shown_pixels.data(), uwp_output::active.width * 4, 0);

		static auto last_new_frame = std::chrono::steady_clock::now();
		if (upload)
			last_new_frame = std::chrono::steady_clock::now();
		return {have_frame, have_frame && std::chrono::steady_clock::now() - last_new_frame < std::chrono::seconds(1), frame_tex, serial, shown_pixels.data(), generation};
	}

	// While a game boots without a frame (first boots compile PPU code for minutes), or while
	// PPU/SPU code compiles and the last frame has stopped changing, show a loading screen with
	// the compile progress instead of a plain color or a frozen picture.
	bool show_loading_screen(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, shell_state st, bool have_frame, bool frame_live)
	{
		if (st != shell_state::booting && st != shell_state::running)
			return false;

		static bool showing = false;
		static auto since = std::chrono::steady_clock::now();
		static auto last_shown = std::chrono::steady_clock::now();
		static u32 tick = 0;

		// The module/file counters belong to the compile in progress; the progress text can
		// still hold an older message (e.g. the shader cache's "pipeline object N of N").
		const u32 total = g_progr_ptotal, done = g_progr_pdone;
		const u32 ftotal = g_progr_ftotal, fdone = g_progr_fdone;
		const auto home_phase = uwp_xmb::phase.load();
		const bool spu_startup = uwp_spu::building.load();
		const bool compiling = spu_startup || home_phase != uwp_xmb::stage::idle || (total && done < total) || (ftotal && fdone < ftotal);
		const std::string text = !compiling && !have_frame && st == shell_state::booting ? std::string(g_progr_text) : std::string{};

		// Over a picture, only when a compile has run 1.5 s (short on-demand compiles don't flash it).
		static bool was_compiling = false;
		static auto compile_since = std::chrono::steady_clock::now();
		if (compiling && !was_compiling)
			compile_since = std::chrono::steady_clock::now();
		was_compiling = compiling;
		const bool long_compile = compiling && std::chrono::steady_clock::now() - compile_since >= std::chrono::milliseconds(1500);

		if (frame_live || (have_frame && !long_compile) || (!compiling && (text.empty() || st == shell_state::running)))
		{
			showing = false;
			return false;
		}
		// The elapsed time covers the whole compile: a compile runs file by file and stage by
		// stage, with short gaps between them, so only restart it after 10 s without a screen.
		const auto now = std::chrono::steady_clock::now();
		if (!showing)
		{
			showing = true;
			if (now - last_shown > std::chrono::seconds(10))
				since = now;
			tick = 0;
		}
		last_shown = now;

		static ID3D11Texture2D* tex = nullptr;
		if (!tex)
		{
			D3D11_TEXTURE2D_DESC td{};
			td.Width = uwp_frontend::canvas_width;
			td.Height = uwp_frontend::canvas_height;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)))
				return false;
		}

		// Redraw a few times a second; the text and counters change slowly.
		if (tick++ % 15 == 0)
		{
			const u64 secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - since).count();
			std::string title = text, detail;
			if (compiling)
			{
				title = spu_startup ? "Building SPU cache" : uwp_xmb::title(home_phase);
				if (ftotal)
					fmt::append(detail, "File %u of %u", fdone, ftotal);
				if (total)
					fmt::append(detail, "%s%s %u of %u", ftotal ? ", " : "", spu_startup ? "Block" : "Module", done, total);
				if (!detail.empty()) detail += ". ";
				if (home_phase != uwp_xmb::stage::idle)
					fmt::append(detail, "%u reused, %u new. ", uwp_xmb::hits.load(), uwp_xmb::misses.load());
				if (const u32 active = spu_startup ? uwp_spu::active.load() : uwp_diagnostics::compiling.load())
					fmt::append(detail, "%u %s worker%s. ", active, spu_startup ? "SPU" : "PPU", active == 1 ? "" : "s");
			}
			fmt::append(detail, "%u:%02u elapsed.\n\n%s", secs / 60, secs % 60, spu_startup ?
				"Preparing saved game instructions for this launch." : "Compiled code is saved for later starts. Keep the same cache drive connected.");
			const u32* pixels = nullptr;
			if (!uwp_frontend::loading_frame(title, detail, total && done < total ? done : fdone, total && done < total ? total : ftotal, pixels))
				return false;
			ctx->UpdateSubresource(tex, 0, nullptr, pixels, uwp_frontend::canvas_width * 4, 0);
		}

		ID3D11Resource* target = nullptr;
		rtv->GetResource(&target);
		ctx->CopyResource(target, tex);
		target->Release();
		return true;
	}

	// The red error screen with the fatal log line that caused it, so a crash can be reported
	// without the log. False (plain red) when there is no text or the menu isn't ready.
	bool show_error_screen(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv)
	{
		static ID3D11Texture2D* tex = nullptr;
		static std::string shown;
		std::string text;
		{
			std::lock_guard lock(g_frame_mutex);
			text = g_fatal_text;
		}
		if (text.empty())
			return false;
		if (!tex)
		{
			D3D11_TEXTURE2D_DESC td{};
			td.Width = uwp_frontend::canvas_width;
			td.Height = uwp_frontend::canvas_height;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)))
				return false;
		}
		if (shown != text)
		{
			const u32* pixels = nullptr;
			if (!uwp_frontend::loading_frame("Emulation error", text + "\n\nThe full log is LocalState/rpcs3/RPCS3.log (RPCS3.prev.log after the app restarts).", 0, 0, pixels))
				return false;
			ctx->UpdateSubresource(tex, 0, nullptr, pixels, uwp_frontend::canvas_width * 4, 0);
			shown = text;
		}
		ID3D11Resource* target = nullptr;
		rtv->GetResource(&target);
		ctx->CopyResource(target, tex);
		target->Release();
		return true;
	}

	template <typename I>
	struct inspectable_impl : I
	{
		LONG refs = 1;
		const GUID& iid;

		explicit inspectable_impl(const GUID& id) : iid(id) {}
		virtual ~inspectable_impl() = default;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
		{
			if (riid == __uuidof(IUnknown) || riid == __uuidof(IInspectable) || riid == iid)
			{
				*out = static_cast<I*>(this);
				this->AddRef();
				return S_OK;
			}
			*out = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const LONG r = InterlockedDecrement(&refs);
			if (!r)
				delete this;
			return r;
		}
		HRESULT STDMETHODCALLTYPE GetIids(ULONG* count, IID** iids) override
		{
			*count = 0;
			*iids = nullptr;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override
		{
			*name = nullptr;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* level) override
		{
			*level = BaseTrust;
			return S_OK;
		}
	};

	struct view final : inspectable_impl<winrt_min::IFrameworkView>
	{
		winrt_min::ICoreWindow* window = nullptr;

		view() : inspectable_impl(winrt_min::IID_IFrameworkView) {}

		HRESULT STDMETHODCALLTYPE Initialize(IInspectable*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE SetWindow(winrt_min::ICoreWindow* w) override
		{
			window = w;
			window->AddRef();
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE Load(HSTRING) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE Uninitialize() override { return S_OK; }

		HRESULT STDMETHODCALLTYPE Run() override
		{
			window->Activate();
			uwp_input_attach_view();
			winrt_min::ICoreDispatcher* dispatcher = nullptr;
			window->get_Dispatcher(&dispatcher);

			// RPCS3 threads need large stacks; give the emulator its own thread.
			CloseHandle(CreateThread(nullptr, 16 * 1024 * 1024, emulator_thread, nullptr, 0, nullptr));

			ID3D11Device* dev = nullptr;
			ID3D11DeviceContext* ctx = nullptr;
			IDXGISwapChain1* sc = nullptr;
			ID3D11RenderTargetView* rtv = nullptr;
			const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			D3D_FEATURE_LEVEL got_fl{};
			const HRESULT hr_dev = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4, D3D11_SDK_VERSION, &dev, &got_fl, &ctx);
			sys_log.notice("UWP: D3D11CreateDevice: 0x%08x, feature level 0x%x", static_cast<u32>(hr_dev), static_cast<u32>(got_fl));
			if (SUCCEEDED(hr_dev))
			{
				IDXGIDevice* dxdev = nullptr;
				IDXGIAdapter* adapter = nullptr;
				IDXGIFactory2* factory = nullptr;
				dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxdev));
				dxdev->GetAdapter(&adapter);
				adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
				DXGI_SWAP_CHAIN_DESC1 desc{};
				desc.Width = 1920;
				desc.Height = 1080;
				desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
				desc.SampleDesc.Count = 1;
				desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
				desc.BufferCount = 2;
				desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
				desc.Scaling = DXGI_SCALING_STRETCH;
				const HRESULT hr_sc = factory->CreateSwapChainForCoreWindow(dev, reinterpret_cast<IUnknown*>(window), &desc, nullptr, &sc);
				sys_log.notice("UWP: CreateSwapChainForCoreWindow: 0x%08x", static_cast<u32>(hr_sc));
				if (SUCCEEDED(hr_sc))
				{
					ID3D11Texture2D* backbuffer = nullptr;
					sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer));
					dev->CreateRenderTargetView(backbuffer, nullptr, &rtv);
					backbuffer->Release();
				}
				factory->Release();
				adapter->Release();
				dxdev->Release();
			}

			for (;;)
			{
				dispatcher->ProcessEvents(3 /* CoreProcessEventsOption::ProcessAllIfPresent: don't wait for input */);
				if (!sc || !rtv)
				{
					Sleep(100);
					continue;
				}

				// The menu, whenever no game is booting or running.
				const u32* menu_pixels = nullptr;
				bool menu_changed = false;
				if (uwp_frontend::frame(window, menu_pixels, menu_changed))
				{
					update_game_frame(dev, ctx, shell_state::finished);
					static ID3D11Texture2D* menu_tex = nullptr;
					if (!menu_tex)
					{
						D3D11_TEXTURE2D_DESC td{};
						td.Width = uwp_frontend::canvas_width;
						td.Height = uwp_frontend::canvas_height;
						td.MipLevels = 1;
						td.ArraySize = 1;
						td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
						td.SampleDesc.Count = 1;
						td.Usage = D3D11_USAGE_DEFAULT;
						dev->CreateTexture2D(&td, nullptr, &menu_tex);
						menu_changed = true;
					}
					if (menu_tex)
					{
						if (menu_changed)
							ctx->UpdateSubresource(menu_tex, 0, nullptr, menu_pixels, uwp_frontend::canvas_width * 4, 0);
						ID3D11Resource* target = nullptr;
						rtv->GetResource(&target);
						ctx->CopyResource(target, menu_tex);
						target->Release();
					}
					sc->Present(1, 0);
					continue;
				}
				static const float blue[4] = {0.10f, 0.25f, 0.60f, 1}, green[4] = {0.10f, 0.55f, 0.20f, 1}, red[4] = {0.70f, 0.12f, 0.12f, 1};
				const shell_state st = g_state;

				// Show the emulator's latest frame while it runs; otherwise the status color.
				const game_frame game = update_game_frame(dev, ctx, st);
				ID3D11Texture2D* frame_tex = game.texture;
				const bool have_frame = game.have_frame, frame_live = game.frame_live;

				if (show_loading_screen(dev, ctx, rtv, st, have_frame, frame_live))
				{
					// Drawn by show_loading_screen.
				}
				else if (have_frame)
				{
					ID3D11Resource* target = nullptr;
					rtv->GetResource(&target);
					ctx->CopyResource(target, frame_tex);
					target->Release();
				}
				else if (st != shell_state::failed || !show_error_screen(dev, ctx, rtv))
				{
					ctx->ClearRenderTargetView(rtv, st == shell_state::failed ? red : st == shell_state::finished ? green : blue);
				}
				const HRESULT hr_present = sc->Present(1, 0);

				static u32 frames = 0;
				static shell_state last_logged = shell_state::booting;
				if (++frames == 1 || FAILED(hr_present) || st != last_logged)
				{
					sys_log.notice("UWP: frame %u, state %u, Present: 0x%08x", frames, static_cast<u32>(st), static_cast<u32>(hr_present));
					last_logged = st;
				}
			}
			return S_OK;
		}
	};

	struct view_source final : inspectable_impl<winrt_min::IFrameworkViewSource>
	{
		view_source() : inspectable_impl(winrt_min::IID_IFrameworkViewSource) {}

		HRESULT STDMETHODCALLTYPE CreateView(winrt_min::IFrameworkView** out) override
		{
			*out = new view();
			return S_OK;
		}
	};

	// ---- XAML shell ----
	// The menu, the boot / error screens and the pause menu are XAML (uwp_xaml.cpp). This is the part that
	// stays here: the D3D11 device and composition swap chain behind the XAML game panel, the render thread
	// that presents the emulator's frames into it, and the state the XAML shell shows its overlays for.

	struct xaml_gfx
	{
		ID3D11Device* dev = nullptr;
		ID3D11DeviceContext* ctx = nullptr;
		IDXGISwapChain1* sc = nullptr;
		ID3D11RenderTargetView* rtv = nullptr;

		// UI thread only. On replacement the render thread has parked,
		// and the old panel and its scale-transform reference are gone.
		void release()
		{
			if (rtv) rtv->Release();
			if (sc) sc->Release();
			if (ctx) ctx->Release();
			if (dev) dev->Release();
			*this = {};
		}
	} g_xaml_gfx;
	uwp_shell_recovery::handoff g_rebind;

	// Written by the render thread, read by the XAML shell's tick.
	atomic_t<bool> g_xaml_have_frame{false}, g_xaml_frame_live{false};

	// A game that was started from the menu counts as booting until the emulator reports that it runs.
	shell_state effective_state()
	{
		const shell_state st = g_state;
		return st == shell_state::finished && uwp_frontend::in_game() ? shell_state::booting : st;
	}

	// UI thread: the swap chain the XAML game panel shows. The caller releases its reference.
	IDXGISwapChain1* create_xaml_swap_chain()
	{
		xaml_gfx& g = g_xaml_gfx;
		if (g.dev)
		{
			if (g_rebind.state.load() != uwp_shell_recovery::phase::building) return nullptr;
			g.release();
		}
		const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		D3D_FEATURE_LEVEL got_fl{};
		HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4, D3D11_SDK_VERSION, &g.dev, &got_fl, &g.ctx);
		sys_log.notice("UWP: D3D11CreateDevice: 0x%08x, feature level 0x%x", static_cast<u32>(hr), static_cast<u32>(got_fl));

		IDXGIDevice* dxdev = nullptr;
		IDXGIAdapter* adapter = nullptr;
		IDXGIFactory2* factory = nullptr;
		ID3D11Texture2D* backbuffer = nullptr;
		if (SUCCEEDED(hr) && g.dev && g.ctx) hr = g.dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxdev));
		if (SUCCEEDED(hr) && dxdev) hr = dxdev->GetAdapter(&adapter);
		if (SUCCEEDED(hr) && adapter) hr = adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
		DXGI_SWAP_CHAIN_DESC1 desc{};
		desc.Width = uwp_output::active.width;
		desc.Height = uwp_output::active.height;
		desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.BufferCount = 2;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		desc.Scaling = DXGI_SCALING_STRETCH;
		desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
		if (SUCCEEDED(hr) && factory) hr = factory->CreateSwapChainForComposition(g.dev, &desc, nullptr, &g.sc);
		if (SUCCEEDED(hr) && g.sc) hr = g.sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer));
		if (SUCCEEDED(hr) && backbuffer) hr = g.dev->CreateRenderTargetView(backbuffer, nullptr, &g.rtv);
		if (backbuffer) backbuffer->Release();
		if (factory) factory->Release();
		if (adapter) adapter->Release();
		if (dxdev) dxdev->Release();
		sys_log.notice("UWP: XAML output %ux%u, composition target 0x%08x", desc.Width, desc.Height, static_cast<u32>(hr));
		if (FAILED(hr) || !g.rtv)
		{
			g.release();
			return nullptr;
		}
		g.sc->AddRef();
		return g.sc;
	}

	uwp_shell_recovery::sample shell_sample(uwp_shell_recovery::session game)
	{
		namespace d = uwp_diagnostics;
		const auto stage = uwp_shell_recovery::backend.state.load();
		const auto flags = d::flags.load();
		const auto failure = d::vk_failure.load();
		const bool lost = (flags & d::device_lost) != 0;
		const bool healthy = g_state == shell_state::running && uwp_frontend::in_game() &&
			!d::suspended.load() && d::lifecycle.load() == game.lifecycle &&
			d::shutdown_step.load() == d::exit_step::running && !d::native_failure.load() &&
			!(flags & (d::fatal | d::heap_error)) && g_display_generation.load() == game.game &&
			uwp_shell_recovery::probe::memory_ok((flags & d::memory_error) != 0, lost, failure, d::first_vk_site.load());
		return {stage, uwp_guest_progress::generation.load(), d::frames.load(), failure,
			healthy, d::paused.load(), lost};
	}

	// A dead composition device tells us nothing conclusive about
	// Dozen's separate Vulkan device. Require fresh fenced readbacks
	// before asking XAML to rebuild only its D3D11 resources.
	bool replace_shell(uwp_shell_recovery::session game)
	{
		using namespace uwp_shell_recovery;
		probe evidence{game, uwp_diagnostics::frames.load()};
		const auto start = uwp_diagnostics::millis();
		uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 86, __LINE__ + 1);
		auto previous = renderer::original;
		for (;;)
		{
			const auto now = shell_sample(game);
			const auto elapsed = uwp_diagnostics::millis() - start;
			if (previous != now.stage)
			{
				previous = now.stage;
				sys_log.always()("UWP: MK9 renderer stage %u after %llu ms, frames %u, VK class %u",
					static_cast<u32>(now.stage), elapsed, now.frames, now.vk_failure);
			}
			const auto action = evidence.check(now, elapsed,
				uwp_shader::launch19.calls.load(std::memory_order_relaxed));
			if (action == decision::reject) return false;
			if (action == decision::replace) break;
			Sleep(8);
		}

		// No frame lock or GPU object is held across the handoff. A
		// stopped or unresponsive XAML loop cannot block the game.
		uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 87, __LINE__ + 1);
		const auto posted = uwp_diagnostics::millis();
		g_rebind.request(evidence.target);
		for (;;)
		{
			const bool healthy = shell_sample(evidence.target).presentable(evidence.target);
			const auto status = g_rebind.poll(!healthy || uwp_diagnostics::millis() - posted >= 2000);
			if (status == phase::failed) return false;
			if (status == phase::ready) return healthy;
			Sleep(8);
		}
	}

	// Presents the emulator's frames into the XAML game panel while a game boots or runs.
	DWORD WINAPI xaml_render_thread(void*)
	{
		using uwp_diagnostics::enter_shell;
		using uwp_diagnostics::shell_phase;
		const xaml_gfx& g = g_xaml_gfx;
		static const float dark[4] = {0.08f, 0.085f, 0.105f, 1};
		bool was_in_game = false;
		std::optional<u64> presented_serial;
		std::chrono::steady_clock::time_point last_present{};
		u32 frames = 0;
		HRESULT last_hr = S_OK;
		std::optional<u64> attempted;
		u32 pending_reason = 0;

		for (;;)
		{
			// Holding View + Menu opens the pause menu (checked here, between frames).
			uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 29, __LINE__ + 1);
			enter_shell(shell_phase::controller);
			if (uwp_frontend::poll_pause_combo())
				uwp_xaml::request_pause_menu();

			const bool in_game = uwp_frontend::in_game();
			const shell_state st = effective_state();
			if (!g.sc || !g.rtv || (!in_game && st != shell_state::running))
			{
				// Retire the old image even when there is no next game.
				update_game_frame(g.dev, g.ctx, shell_state::finished);
				g_xaml_have_frame = false;
				g_xaml_frame_live = false;
				was_in_game = false;
				presented_serial.reset();
				enter_shell(shell_phase::idle);
				Sleep(33);
				continue;
			}

			const u32 epoch = uwp_guest_progress::generation.load();
			const u32 lifecycle = uwp_diagnostics::lifecycle.load();
			const bool new_game = in_game && !was_in_game;
			const game_frame game = update_game_frame(g.dev, g.ctx, st);
			was_in_game = in_game;
			g_xaml_have_frame = game.have_frame;
			g_xaml_frame_live = game.frame_live;

			// The compositor holds the last image. Only a new frame needs a full GPU copy and flip.
			// Poll controller and state on timeout. A new serial bypasses
			// idle refresh timing even when the next readback has started.
			const u64 display_serial = game.have_frame ? game.serial : 0;
			if (!new_game && (st == shell_state::running || st == shell_state::booting)
				&& presented_serial == display_serial)
			{
				enter_shell(shell_phase::frame_lock);
				std::unique_lock lock(g_frame_mutex);
				// Recheck after update_game_frame released the lock. A new
				// frame may have arrived just as the refresh became due.
				if (g_frame_serial != game.serial) continue;
				const bool playing = st == shell_state::running && game.have_frame &&
					!uwp_diagnostics::paused.load(std::memory_order_relaxed) && !uwp_diagnostics::suspended.load(std::memory_order_relaxed);
				const auto image_age = std::chrono::steady_clock::now() - last_present;
				const bool compiling_effect = playing && image_age >= std::chrono::seconds(1) &&
					uwp_impact::tracked(uwp_diagnostics::game_code.load(std::memory_order_relaxed)) &&
					(uwp_work::busy.load(std::memory_order_relaxed) ||
						uwp_spu::live_pending.load(std::memory_order_relaxed) >= uwp_work::burst_threshold);
				if (uwp_present::hold_picture(image_age, playing,
					uwp_present::pending_readbacks.load(std::memory_order_relaxed) != 0, compiling_effect))
				{
					enter_shell(shell_phase::waiting_frame);
					uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 79, __LINE__ + 1);
					g_frame_ready.wait_for(lock, std::chrono::milliseconds(16), [&] { return g_frame_serial != game.serial; });
					continue;
				}
			}

			enter_shell(shell_phase::copy);
			if (game.have_frame)
			{
				uwp_rsx::activity copying(uwp_rsx::shell_copies);
				ID3D11Resource* target = nullptr;
				uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 80, __LINE__ + 1);
				g.rtv->GetResource(&target);
				// In 720p mode upload directly to the current flip buffer. The
				// retained CPU frame also covers the periodic idle redraw.
				if (uwp_output::active.direct)
				{
					uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main,
						!new_game && presented_serial == display_serial ? 85 : 81, __LINE__ + 1);
					g.ctx->UpdateSubresource(target, 0, nullptr, game.pixels, uwp_output::active.width * 4, 0);
				}
				else
				{
					uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 82, __LINE__ + 1);
					g.ctx->CopyResource(target, game.texture);
				}
				uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 83, __LINE__ + 1);
				target->Release();
			}
			else
			{
				g.ctx->ClearRenderTargetView(g.rtv, dark);
			}
			HRESULT hr_present;
			{
				enter_shell(shell_phase::present);
				uwp_rsx::activity presenting(uwp_rsx::shell_presents);
				uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 32, __LINE__ + 1);
				hr_present = g.sc->Present(1, 0);
			}
			enter_shell(shell_phase::idle);
			uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 33, __LINE__ + 1);
			if (hr_present == S_OK)
			{
				if (pending_reason)
				{
					sys_log.always()("UWP: MK9 shell first replacement Present succeeded, original reason 0x%08x", pending_reason);
					uwp_diagnostics::gpu_error.compare_exchange_strong(pending_reason, 0);
					pending_reason = 0;
				}
				uwp_diagnostics::present_beat.beat();
				++uwp_diagnostics::presents;
				presented_serial = display_serial;
				last_present = std::chrono::steady_clock::now();
			}
			else
			{
				presented_serial.reset();
			}
			if (++frames == 1 || hr_present != last_hr)
				sys_log.notice("UWP: XAML frame %u, state %u, Present: 0x%08x", frames, static_cast<u32>(st), static_cast<u32>(hr_present));
			if (hr_present == DXGI_ERROR_DEVICE_REMOVED || hr_present == DXGI_ERROR_DEVICE_RESET)
			{
				if (hr_present == last_hr)
				{
					Sleep(100);
					continue;
				}
				const HRESULT reason = g.dev->GetDeviceRemovedReason();
				uwp_diagnostics::gpu_error = static_cast<u32>(reason);
				const auto title = uwp_diagnostics::game_code.load();
				const char* name = reason == DXGI_ERROR_DEVICE_HUNG ? "device hung" : reason == DXGI_ERROR_DEVICE_RESET ? "device reset" :
					reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? "driver internal error" : reason == DXGI_ERROR_DEVICE_REMOVED ? "device removed" :
					reason == DXGI_ERROR_INVALID_CALL ? "invalid call" : "other";
				if (!uwp_impact::tracked(title))
				{
					sys_log.fatal("UWP: the GPU device was lost (%s, 0x%08x)", name, static_cast<u32>(reason));
					last_hr = hr_present;
					Sleep(100);
					continue;
				}
				const auto before = uwp_diagnostics::frames.load();
				const uwp_shell_recovery::session session{game.generation, lifecycle, epoch};
				const bool eligible = uwp_shell_recovery::probe::allowed(title, uwp_output::active.direct,
					reason == DXGI_ERROR_DEVICE_REMOVED || reason == DXGI_ERROR_DEVICE_RESET,
					attempted == game.generation, game.have_frame && shell_sample(session).viable());
				sys_log.always()("UWP: Present 0x%08x, device 0x%08x, game %u, guest frames %u, VK class %u, readbacks %u, graphics workers %u, shell probe %u",
					static_cast<u32>(hr_present), static_cast<u32>(reason), title, before, uwp_diagnostics::vk_failure.load(),
					uwp_present::pending_readbacks.load(), uwp_work::busy.load(), static_cast<u32>(eligible));
				if (eligible && replace_shell(session))
				{
					attempted = game.generation;
					pending_reason = static_cast<u32>(reason);
					presented_serial.reset();
					last_present = {};
					last_hr = S_OK;
					continue;
				}
				// A renderer fault, unresponsive UI or second removal is
				// terminal. Do not keep calling Present on a removed device.
				uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 88, __LINE__ + 1);
				sys_log.fatal("UWP: the GPU device was lost (%s, 0x%08x), guest frames since loss %u, VK class %u, shell phase %u",
					name, static_cast<u32>(reason), uwp_diagnostics::frames.load() - before,
					uwp_diagnostics::vk_failure.load(), static_cast<u32>(g_rebind.state.load()));
				return 0;
			}
			if (pending_reason && FAILED(hr_present))
			{
				uwp_diagnostics::at(uwp_diagnostics::lane::display, uwp_diagnostics::unit::main, 88, __LINE__ + 1);
				sys_log.fatal("UWP: the GPU device was lost (0x%08x), replacement Present failed (0x%08x)",
					pending_reason, static_cast<u32>(hr_present));
				return 0;
			}
			last_hr = hr_present;
		}
		return 0;
	}

	// What the XAML shell shows over the menu: the error screen, or the boot / compile progress (the same
	// rules as show_loading_screen() of the software-drawn menu). UI thread, every tick.
	void fill_overlay_state(uwp_xaml::overlay_state& ov)
	{
		if (const u32 item = g_disc_package.load())
		{
			ov.loading = true;
			ov.loading_over_game = false;
			ov.loading_title = "Installing game data from disc";
			ov.loading_detail = fmt::format("Package %u of %u. Keep both drives connected.", item, g_disc_package_total.load());
			ov.loading_done = g_disc_package_progress.load();
			ov.loading_total = 1000;
			return;
		}
		if (g_hdd_moving)
		{
			ov.loading = true;
			ov.loading_over_game = false;
			ov.loading_title = "Moving your PS3 hard drive to the USB drive";
			ov.loading_detail = fmt::format("%llu MB copied so far.\n\nThis happens once: installed games, game data and saves move off the "
				"console's small app storage. Please keep the app open until the menu appears.", g_hdd_moved_bytes.load() >> 20);
			ov.loading_done = 0;
			ov.loading_total = 0;
			return;
		}
		const shell_state st = effective_state();
		if (st == shell_state::failed)
		{
			std::string text;
			{
				std::lock_guard lock(g_frame_mutex);
				text = g_fatal_text;
			}
			ov.error = true;
			ov.error_text = text.empty() ? std::string("The emulator stopped after a fatal error.") : text;
			return;
		}
		static bool showing = false;
		if (!uwp_frontend::in_game() || (st != shell_state::booting && st != shell_state::running))
		{
			showing = false;
			return;
		}

		static auto since = std::chrono::steady_clock::now();
		static auto last_shown = std::chrono::steady_clock::now();
		static bool was_compiling = false;
		static auto compile_since = std::chrono::steady_clock::now();

		const bool have_frame = g_xaml_have_frame, frame_live = g_xaml_frame_live;
		const u32 total = g_progr_ptotal, done = g_progr_pdone;
		const u32 ftotal = g_progr_ftotal, fdone = g_progr_fdone;
		const auto home_phase = uwp_xmb::phase.load();
		const bool spu_startup = uwp_spu::building.load();
		const bool compiling = spu_startup || home_phase != uwp_xmb::stage::idle || (total && done < total) || (ftotal && fdone < ftotal);
		const std::string text = !compiling && !have_frame && st == shell_state::booting ? std::string(g_progr_text) : std::string{};

		const auto now = std::chrono::steady_clock::now();
		if (compiling && !was_compiling)
			compile_since = now;
		was_compiling = compiling;
		// Over a picture, only when a compile has run 1.5 s (short on-demand compiles don't flash it).
		const bool long_compile = compiling && now - compile_since >= std::chrono::milliseconds(1500);

		if (frame_live || (have_frame && !long_compile) || (!compiling && (text.empty() || st == shell_state::running)))
		{
			showing = false;
			return;
		}
		// The elapsed time covers the whole compile (file by file, stage by stage, with short gaps between):
		// only restart it after 10 s without a screen.
		if (!showing)
		{
			showing = true;
			if (now - last_shown > std::chrono::seconds(10))
				since = now;
		}
		last_shown = now;

		const u64 secs = std::chrono::duration_cast<std::chrono::seconds>(now - since).count();
		std::string title = text, detail;
		if (compiling)
		{
			title = spu_startup ? "Building SPU cache" : uwp_xmb::title(home_phase);
			if (ftotal)
				fmt::append(detail, "File %u of %u", fdone, ftotal);
			if (total)
				fmt::append(detail, "%s%s %u of %u", ftotal ? ", " : "", spu_startup ? "Block" : "Module", done, total);
			if (!detail.empty()) detail += ". ";
			if (home_phase != uwp_xmb::stage::idle)
				fmt::append(detail, "%u reused, %u new. ", uwp_xmb::hits.load(), uwp_xmb::misses.load());
			if (const u32 active = spu_startup ? uwp_spu::active.load() : uwp_diagnostics::compiling.load())
				fmt::append(detail, "%u %s worker%s. ", active, spu_startup ? "SPU" : "PPU", active == 1 ? "" : "s");
		}
		fmt::append(detail, "%u:%02u elapsed.\n\n%s", secs / 60, secs % 60, spu_startup ?
				"Preparing saved game instructions for this launch." : "Compiled code is saved for later starts. Keep the same cache drive connected.");

		ov.loading = true;
		ov.loading_over_game = have_frame;
		ov.loading_title = std::move(title);
		ov.loading_detail = std::move(detail);
		ov.loading_done = total && done < total ? done : fdone;
		ov.loading_total = total && done < total ? total : ftotal;
	}

	int run_xaml_app()
	{
		uwp_xaml::host h;
		h.create_swap_chain = []() { return create_xaml_swap_chain(); };
		h.begin_rebind = []()
		{
			if (!g_rebind.claim()) return false;
			if (shell_sample(g_rebind.target).presentable(g_rebind.target)) return true;
			g_rebind.complete(false);
			return false;
		};
		h.finish_rebind = [](bool ready) { g_rebind.complete(ready && shell_sample(g_rebind.target).presentable(g_rebind.target)); };
		h.launched = []()
		{
			// The PS button (View + Menu) opens the XAML pause menu, not RPCS3's home menu overlay.
			pad::g_uwp_open_pause_menu = uwp_xaml::request_pause_menu;
			// RPCS3 threads need large stacks; give the emulator its own thread.
			CloseHandle(CreateThread(nullptr, 16 * 1024 * 1024, emulator_thread, nullptr, 0, nullptr));
			CloseHandle(CreateThread(nullptr, 1024 * 1024, xaml_render_thread, nullptr, 0, nullptr));
		};
		h.poll_overlay = [](uwp_xaml::overlay_state& ov)
		{
			uwp_diagnostics::overlay_beat.beat();
			++uwp_diagnostics::ui;
			fill_overlay_state(ov);
		};
		h.suspending = []()
		{
			uwp_diagnostics::suspended = true;
			uwp_guest_progress::reset();
			uwp_diagnostics::lifecycle_edge(true);
			// Capture the OS request even if the main thread cannot finish pausing.
			sys_log.notice("UWP: suspend requested (frames %u, presents %u, DMA %u, submit %u, readback %u, shell copy %u, Present %u)",
				uwp_diagnostics::frames.load(), uwp_diagnostics::presents.load(), uwp_rsx::dma_waits.load(),
				uwp_rsx::queue_submits.load(), uwp_rsx::readback_waits.load(), uwp_rsx::shell_copies.load(), uwp_rsx::shell_presents.load());
			uwp_frontend::suspend_game();
		};
		h.resuming = []()
		{
			uwp_diagnostics::lifecycle_edge(false);
			uwp_frontend::resume_game();
			std::lock_guard lock(g_frame_mutex);
			g_frame_timing.gap();
			uwp_diagnostics::suspended = false;
		};
		// An empty LocalState/system_styles file keeps the standard (Windows 10) control styles.
		h.winui_styles = !fs::is_file(get_local_state_dir() + "system_styles");
		return uwp_xaml::run(h);
	}
}

// Used by the Vulkan renderer's UWP swapchain (Emu/RSX/VK/vkutils/swapchain_uwp.hpp).
void uwp_get_display_size(u32& width, u32& height)
{
	width = uwp_output::active.width;
	height = uwp_output::active.height;
}

void uwp_timing::start_test()
{
	std::lock_guard lock(g_frame_mutex);
	g_frame_timing.start_test();
	++g_trace_generation;
	g_guest_trace.begin();
	g_yield_start = uwp_pacing::yield_snapshot();
	g_assist_start = uwp_pacing::assist_snapshot();
	g_optimizer_start = read_optimizer();
	uwp_guest_trace::start();
	if (uwp_diagnostics::paired()) uwp_gameplay::reports.start_test();
}

std::string uwp_timing::test_summary()
{
	window w;
	uwp_continuity::port_gaps streams;
	std::array<uwp_guest_trace::measurement, uwp_guest_trace::stages> trace_totals{};
	bool trace_saved = false;
	{
		std::lock_guard lock(g_frame_mutex);
		if (!g_frame_timing.testing) return "Start here, play for 30 seconds, then pause to see results.";
		w = g_frame_timing.trial;
		streams = g_frame_timing.streams;
		trace_totals = g_guest_trace.totals;
		trace_saved = g_guest_trace.saved;
	}
	if (w.time < 30'000'000)
		return fmt::format("%.1f / 30 s    Resume to continue. Select to start over.", w.time / 1'000'000.);
	auto detail = w.media ?
		fmt::format("Empty %u   Partial %u   Recovered %u   Quiet %.0f ms",
			w.empty, w.partial, w.rescued_sound, w.quiet_us / 1000.) :
		fmt::format("Fence %.1f ms    %u late    Direct %u    Early %u", w.max_fence / 1000., w.fence_late, w.direct, w.batches);
	if (w.media && streams.incomplete)
		fmt::append(detail, "\nPort timing incomplete");
	else if (w.media && streams.longest.length)
	{
		// A pause in a layer can be intentional. Do not label it as speech.
		const auto& gap = streams.longest;
		fmt::append(detail, "\nPort %u quiet for %.0f ms while others played (%.0f ms missing)",
			gap.port, gap.length * 256. / 48., gap.missing_blocks * 256. / 48.);
	}
	if (w.media)
		fmt::append(detail, "\nFull guest blocks %.2f%% | Hold %.1f ms | Audio gaps in %u/%u slow frames", w.complete_percent(), w.writer_hold_max / 1000., w.audio_stutters, w.slow);
	if (w.label_observed)
		fmt::append(detail, "\nLabel first write max %.1f ms / after %.1f ms (%u)", w.label_before_max / 1000., w.label_after_max / 1000., w.label_observed);
	else
		fmt::append(detail, "\nNo label write observed");
	fmt::append(detail, "\nPCM empty/error %u/%u | Ring lost/held %u/%u", w.pcm_empty, w.pcm_errors, w.ring_rejected, w.ring_holds);
	fmt::append(detail, "\nDevice glitches %u (%u polls) | Lock/reject %u/%u", w.engine_glitches, w.engine_queries, w.callback_lock_misses, w.device_rejected);
	using namespace uwp_guest_trace;
	fmt::append(detail, "\nWait peaks SPU %.1f / GETLLAR %.1f / PPU event %.1f / timer late %.1f ms",
		trace_totals[spu_reservation].peak / 1000., trace_totals[spu_getllar].peak / 1000.,
		trace_totals[ppu_event].peak / 1000., trace_totals[timer_late].peak / 1000.);
	fmt::append(detail, "\nEvent delivery %.1f / scheduler gate %.1f / timer dispatch %.1f ms",
		trace_totals[event_delivery].peak / 1000., trace_totals[scheduler_barrier].peak / 1000.,
		trace_totals[timer_dispatch].peak / 1000.);
	fmt::append(detail, "\nRegistry misses %u | Trace %s", trace_totals[registration_full].count,
		trace_saved ? "saved: diagnostics/guest-trace.csv" : "export pending or unavailable");
	return fmt::format("%.1f FPS    Max %.3f ms    %s\n%u gaps >50 ms    %u >100 ms    Audio short %.1f ms\n"
		"Sync max %.3f ms    %u >30 ms    Single %.3f ms\n%s",
		w.fps(), w.longest / 1000., w.slow ? "Over target" : "50 ms target met",
		w.slow, w.severe, w.missing_us / 1000., w.sync_max / 1000., w.sync_misses, w.single_max / 1000., detail);
}

std::string uwp_timing::pause_summary()
{
	uwp_timing::meter sample;
	{
		std::lock_guard lock(g_frame_mutex);
		sample = g_frame_timing;
	}
	if (!sample.recent.count)
		return "Measuring game frames. Play for at least five seconds.";
	std::string out;
	if (sample.first.time >= 30'000'000)
		fmt::append(out, "First 30 s   %.1f FPS   %u gaps >50 ms\n", sample.first.fps(), sample.first.slow);
	const auto& w = sample.recent;
	fmt::append(out, "Last %.1f s   %.1f FPS   %u gaps >50 ms   SPU queued %u   Pipelines %u\n"
		"Longest %.1f ms   GPU fence %.1f ms   Copy %.1f ms\n"
		"Submit gap %.1f ms   RSX idle %.1f ms   GPU wait %.1f ms\n"
		"Audio short %.1f ms   %s %u ms   %up",
		w.time / 1'000'000., w.fps(), w.slow, w.spu_jobs, w.pipelines,
		w.longest / 1000., w.fence_us / 1000., w.copy_us / 1000.,
		w.source_us / 1000., w.idle_us / 1000., w.wait_us / 1000.,
		w.missing_us / 1000., uwp_audio::totals.recovery.load() ? "100% tempo   Adaptive" : "Buffer", uwp_audio::totals.target_ms.load(), uwp_output::active.height);
	if (const auto state = uwp_spu_images::current.load(); state != uwp_spu_images::result::absent)
		fmt::append(out, "   MLAA %s", uwp_spu_images::label(state));
	return out;
}

void uwp_present_frame(const void* bgra_pixels, u32 width, u32 height, u64 fence_us, uwp_gameplay::submission source)
{
	const u64 start = get_system_time();
	std::lock_guard spare_lock(g_frame_spare_mutex);
	const usz pixels = usz{width} * height;
	const auto* bytes = static_cast<const u8*>(bgra_pixels);
	if (source.graphics.direct && source.graphics.rgba)
	{
		g_frame_spare.resize(pixels * 4);
		uwp_graphics::copy_rgba_as_bgra(g_frame_spare.data(), bytes, pixels);
	}
	else
	{
		g_frame_spare.assign(bytes, bytes + pixels * 4);
	}
	// Only withhold a recognized return dialog from the television.
	// Always process the real frame and let the game continue running.
	const bool rejoining = uwp_lbp_rejoin::enabled() && g_state == shell_state::running &&
		!uwp_diagnostics::paused.load() && !uwp_diagnostics::suspended.load() &&
		uwp_lbp_rejoin::frame(width, height, g_frame_spare);
	{
		std::lock_guard lock(g_frame_mutex);
		const bool original = uwp_output::original_720p.load(std::memory_order_relaxed);
		const bool keep_display = rejoining && g_frame_serial && width == g_frame_width && height == g_frame_height;
		if (!keep_display)
		{
			g_frame_pixels.swap(g_frame_spare);
			g_frame_width = width;
			g_frame_height = height;
			g_frame_clarity = uwp_output::apply_clarity(uwp_diagnostics::game_code.load(std::memory_order_relaxed),
				uwp_output::active.direct, source.graphics.direct, original);
			g_frame_serial++;
		}
		if (g_state == shell_state::running && !uwp_diagnostics::paused.load() && !uwp_diagnostics::suspended.load())
		{
			const u64 now = get_system_time();
			auto counts = uwp_gameplay::read(source, uwp_work::pipeline_builds.load(), uwp_diagnostics::spu_queued.load());
			counts.whole_losses = uwp_protected_park::overlay33.losses.load(std::memory_order_relaxed);
			g_transition_probe.frame(now, counts, uwp_pacing::transition33);
			if (uwp_diagnostics::paired())
			{
				constexpr auto order = std::memory_order_relaxed;
				counts.filtered_frames = g_filtered_frames.load(order);
				counts.clarity = g_frame_clarity;
				counts.original = original;
				if (uwp_diagnostics::game_code.load(order) == 3)
				{
					// The displayed copy is stable under g_frame_mutex. Never read
					// the driver surface twice or sample an unpaired session.
					static uwp_loading_probe::picture_probe picture;
					static uwp_loading_probe::flash_probe flash;
					const auto epoch = uwp_guest_progress::generation.load(order);
					const auto ms = uwp_diagnostics::millis();
					const auto& submitted = keep_display ? g_frame_spare : g_frame_pixels;
					counts.picture = picture.sample(epoch, ms, width, height, submitted);
					counts.flash = flash.sample(epoch, ms, width, height, submitted, source.graphics.skipped_draws != 0);
				}
				if (uwp_impact::tracked(uwp_diagnostics::game_code.load(order)))
				{
					static uwp_floor::probe floor;
					counts.colors = floor.inspect(uwp_guest_progress::generation.load(order),
						uwp_diagnostics::millis(), width, height, keep_display ? g_frame_spare : g_frame_pixels);
				}
				counts.polling = uwp_polling_audio::read();
				counts.polling_extra = uwp_polling_audio::read_extra();
				counts.cube_cache = uwp_cube_cache::read();
				counts.writer_detail = uwp_writer_timing::take();
				counts.device_detail = uwp_device_timing::take();
				counts.guest_detail = uwp_loading_probe::take_detail();
				counts.source_detail = uwp_source_timing::take();
				counts.mixer_detail = uwp_recovery::take_mixer_detail();
				counts.loading = {uwp_diagnostics::millis(),
					uwp_work::scene_ready_us.exchange(0, order), uwp_work::scene_promotions.load(order),
					uwp_work::pair_conflicts.load(order), uwp_work::pair_duplicates.load(order),
					uwp_shader::spirv_hits.load(order), uwp_shader::spirv_misses.load(order),
					uwp_shader::spirv_added.load(order), uwp_shader::spirv_invalid.load(order),
					uwp_pacing::peer_scans.load(order), uwp_pacing::peer_wakes.load(order),
					uwp_pacing::stamp_parks.load(order), uwp_pacing::stamp_rechecks.load(order), uwp_pacing::stamp_hits.load(order),
					uwp_work::graphics.queued_calls(), uwp_spu::live_pending.load(order), uwp_spu::live_active.load(order),
					uwp_work::graphics.deferrals(), uwp_work::ready_draw::recovered.load(order),
					uwp_shader::spirv_full.load(order), uwp_shader::spirv_rejected.load(order),
					uwp_shader::spirv_duplicate.load(order), uwp_shader::spirv_bytes.load(order)};
			}
			const auto last = g_frame_timing.previous;
			if (uwp_impact::tracked(uwp_diagnostics::game_code.load(std::memory_order_relaxed)))
				uwp_graphics::arena_feedback.delivered(last && now > last ? now - last : 0,
					fence_us, source.time, source.graphics);
			const bool tracing = g_guest_trace.capturing;
			if (tracing && last && now > last)
			{
				const auto& m = g_frame_timing;
				uwp_guest_trace::frame sample{};
				sample.at = m.trial.time + now - last;
				sample.duration = now - last;
				sample.sync = uwp_gameplay::delta(source.detail.semaphore, m.prior.detail.semaphore);
				sample.label_before = source.detail.waits.before_max;
				sample.label_after = source.detail.waits.after_max;
				sample.observed = source.detail.waits.observed;
				if (source.detail.waits.writer_epoch == uwp_guest_trace::current())
					sample.writer = source.detail.waits.writer;
				sample.fence = fence_us;
				sample.copy = now - start;
				sample.empty = uwp_gameplay::delta(counts.empty, m.last_empty);
				sample.partial = uwp_gameplay::delta(counts.partial, m.last_partial);
				sample.mixed = uwp_gameplay::delta(counts.mixed, m.last_mixed);
				sample.pcm_empty = uwp_gameplay::delta(counts.pcm_empty, m.last_pcm_empty);
				sample.pcm_errors = uwp_gameplay::delta(counts.pcm_errors, m.last_pcm_errors);
				sample.ring_lost = uwp_gameplay::delta(counts.ring_rejected, m.last_ring_rejected);
				sample.host_missing = uwp_gameplay::delta(counts.missing, m.last_missing);
				sample.queue_samples = uwp_gameplay::delta(counts.queue_samples, m.last_queue_samples);
				if (sample.queue_samples)
					sample.queue_us = uwp_gameplay::delta(counts.queue_us, m.last_queue_us) / sample.queue_samples;
				sample.compilers = spu_thread::g_spu_work_count.load();
				sample.new_spu = counts.spu >= m.last_spu ? counts.spu - m.last_spu : 0;
				sample.new_pipelines = counts.pipelines >= m.last_pipelines ? counts.pipelines - m.last_pipelines : 0;
				sample.render = uwp_gameplay::render_interval(m.prior, source);
				g_guest_trace.add(sample);
			}
			else if (tracing)
			{
				uwp_guest_trace::drain(); // first frame after a boundary is not an interval
			}
			g_frame_timing.frame(now, counts.spu, counts.pipelines, fence_us, now - start, source, counts.missing, &counts);
			if (tracing && g_frame_timing.trial.time >= 30'000'000)
			{
				uwp_guest_trace::stop();
				g_guest_trace.capturing = false;
				g_optimizer_delta = read_optimizer();
				g_optimizer_delta.queued -= g_optimizer_start.queued;
				g_optimizer_delta.optimized -= g_optimizer_start.optimized;
				g_optimizer_delta.stalls -= g_optimizer_start.stalls;
				g_yield_delta = uwp_pacing::yield_snapshot();
				for (usz i = 0; i < g_yield_delta.size(); ++i) g_yield_delta[i] -= g_yield_start[i];
				g_assist_delta = uwp_pacing::assist_snapshot();
				for (usz i = 0; i < g_assist_delta.size(); ++i) g_assist_delta[i] -= g_assist_start[i];
			}
			if (uwp_diagnostics::paired())
				uwp_gameplay::reports.frame(last && now > last ? now - last : 0, fence_us, now - start, counts, height);
		}
	}
	if (const auto ticket = uwp_impact::events.active())
	{
		constexpr auto order = std::memory_order_relaxed;
		uwp_impact::events.frame(ticket, uwp_spu::live_pending.load(order) != 0,
			uwp_spu::live_active.load(order) != 0, uwp_work::busy.load(order) != 0);
	}
	uwp_diagnostics::frame_beat.beat();
	++uwp_diagnostics::frames;
	g_frame_ready.notify_one();
}

// Called by the emulator for unrecoverable errors.
[[noreturn]] void report_fatal_error(std::string_view text, bool /*is_html*/ = false, bool /*include_help_text*/ = true)
{
	uwp_diagnostics::signal_fatal({}, text);
	sys_log.fatal("%s", text);
	g_state = shell_state::failed;
	logs::listener::sync_all();
	// Keep the red screen up so the user can see it; the emulator thread stops here.
	for (;;)
		Sleep(INFINITE);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	RoInitialize(RO_INIT_MULTITHREADED);

	// The menu is XAML. An empty LocalState/legacy_ui file selects the software-drawn menu of the
	// earlier builds instead (a way back while the XAML shell is new on the console).
	const auto local = get_local_state_dir();
	uwp_output::prefer_1080p = fs::is_file(local + "output_1080p");
	uwp_output::original_720p = fs::is_file(local + "original_720p");
	if (!fs::is_file(local + "legacy_ui"))
	{
		uwp_output::active = uwp_output::choose(true, uwp_output::prefer_1080p.load());
		if (run_xaml_app() == 0)
			return 0;
		uwp_output::active = uwp_output::choose(false, true);
		// Application.Start failed before any window: fall through to the software-drawn menu.
		sys_log.error("UWP: the XAML shell didn't start, using the software-drawn menu");
	}

	winrt_min::ICoreApplication* app = nullptr;
	if (FAILED(winrt_min::get_factory(L"Windows.ApplicationModel.Core.CoreApplication", winrt_min::IID_ICoreApplication, &app)))
		return 1;
	auto* source = new view_source();
	app->Run(source);
	source->Release();
	app->Release();
	return 0;
}
