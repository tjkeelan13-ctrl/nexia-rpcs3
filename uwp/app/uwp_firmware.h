#pragma once

#include "util/atomic.hpp"

#include <string>

namespace uwp_firmware
{
	inline constexpr char official_version[] = "4.93";
	inline constexpr char official_url[] = "http://dus01.ps3.update.playstation.net/update/ps3/image/us/2026_0318_a2b60b6ac1d2e49e230144345616927c/PS3UPDAT.PUP";
	inline constexpr u32 download_size = 206197916;

	enum class download_state : u32 { idle, receiving, verifying, cancelled };

	struct progress
	{
		atomic_t<download_state> download{download_state::idle};
		atomic_t<u32> received{0};
		atomic_t<u32> done{0};
		atomic_t<u32> total{0};
		std::string version; // set once the PUP has been validated
	};

	// Install a PS3UPDAT.PUP into dev_flash. Blocks; run it on a worker thread while no
	// game is running, then call Emu.Init() on the main thread to unmount.
	// Returns an empty string on success, else a short message for the user.
	std::string install(const std::string& path, progress& prog);
	// Called once before the menu starts scanning. Never place the backup under cache/.
	void set_storage(const std::string& local, const std::string& storage_root);
	std::string saved_copy();
	std::string restore(const std::string& path, progress& prog);
	std::string download_and_install(progress& prog, bool save_only);
}
