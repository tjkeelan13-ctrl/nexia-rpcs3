#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

// These hooks never take a lock or write to disk on a compiler, renderer or fatal-log thread.
namespace uwp_diagnostics
{
	using counter = std::atomic<std::uint32_t>;
	inline counter frames{}, main_loop{}, ui{}, presents{}, linked{}, compiled{}, waiting{}, compiling{}, rsx_pending{};
	inline counter flags{}, gpu_error{};
	inline counter spu_cached{}, spu_built{}, spu_queued{}, spu_optimized{};
	inline counter video_packets{}, video_decoded{}, video_output{}, video_errors{};
	inline std::atomic<bool> paused{}, suspended{};

	enum fault : std::uint32_t
	{
		fatal = 1, device_lost = 2, memory_error = 4, ppu = 8, graphics = 16,
		stop_timeout = 32, frame_gap = 64, resumed = 128, heap_error = 256, spu = 512, link_error = 1024,
		rsx_queue_busy = 2048
	};

	struct progress
	{
		std::uint32_t pdone{}, ptotal{}, fdone{}, ftotal{}, used_mib{}, limit_mib{};
	};

	struct rotated_logs { bool core{}, mesa{}, heap{}; };
	void initialize(std::string local, std::string config, rotated_logs rotated, progress (*probe)());
	void begin();
	void running();
	void stop();
	void signal_fatal(std::string_view channel, std::string_view message);
	bool paired();
	std::string pair(std::string code);
	void disconnect();
	void retry();
	std::string status();
}
