#pragma once

#include <array>
#include <string>
#include <string_view>

#ifdef RPCS3_UWP
#include "Utilities/File.h"
#include <windows.h>
#endif

namespace uwp_update_guard
{
	enum class executable { clean, backup, modified, unreadable };

	// A preflight only. Refresher's fake SELF uses revision 0x8000, and
	// some tools leave plain ELF files. A non-retail header merits review
	// even without an .ORIG. It does not identify or authenticate a patch.
	using prefix = std::array<unsigned char, 12>;
	inline executable classify(const prefix& bytes)
	{
		constexpr prefix retail{'S', 'C', 'E', 0, 0, 0, 0, 2, 0, 0, 0, 1};
		for (unsigned i = 0; i < bytes.size(); ++i)
		{
			if (i == 8 || i == 9) continue;
			if (bytes[i] != retail[i]) return executable::modified;
		}
		return bytes[8] < 0x80 ? executable::clean : executable::modified;
	}

	// Rows must come from the UI thread's list for this exact game and
	// installed version. Even "All" patches can depend on a binary hash.
	template <typename Rows>
	bool has_patch(const Rows& rows)
	{
		for (const auto& row : rows)
			if (row.enabled) return true;
		return false;
	}

	struct review
	{
		executable file = executable::clean;
		bool patched = false;

		bool held() const { return patched || file != executable::clean; }

		// Recheck on confirmation, then recheck the disk on the worker
		// immediately before every extraction. Later packages in the chain
		// may find a clean retail executable installed by a previous step.
		bool permits(executable current) const
		{
			return file != executable::unreadable && current != executable::unreadable &&
				(current == executable::clean || current == file);
		}

		std::string warning() const
		{
			if (file == executable::unreadable)
				return "Could not check the installed game files. Reconnect the drive and try again.";
			std::string out;
			if (file == executable::backup)
				out = "EBOOT.BIN.ORIG found. Updating can replace the game patch. Check the backup version before repatching.";
			else if (file == executable::modified)
				out = "Updating can overwrite a modified EBOOT.BIN. You may need to patch the new version again.";
			if (patched) out += std::string(out.empty() ? "" : "\n") + "Enabled community patches may no longer apply.";
			return out;
		}
	};

	enum class entry { absent, file, directory, unsafe };

	template <typename Disk>
	executable inspect(const std::string& hdd, const std::string& id, Disk& disk)
	{
		if (hdd.empty() || id.size() != 9 || id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != 4 ||
			id.find_first_not_of("0123456789", 4) != id.npos || disk.stat(hdd) != entry::directory)
			return executable::unreadable;
		const auto games = hdd + (hdd.ends_with('/') || hdd.ends_with('\\') ? "" : "/") + "game";
		const auto title = games + "/" + id;
		const auto dir = title + "/USRDIR";
		for (const auto* path : {&games, &title, &dir})
		{
			const auto type = disk.stat(*path);
			if (type == entry::absent) return executable::clean; // An unupdated disc may have no HDD copy.
			if (type != entry::directory) return executable::unreadable;
		}
		const auto path = dir + "/EBOOT.BIN";
		const auto original = disk.stat(path + ".ORIG");
		if (original != entry::absent && original != entry::file) return executable::unreadable;
		const auto active = disk.stat(path);
		if (active != entry::absent && active != entry::file) return executable::unreadable;
		if (original == entry::file) return executable::backup;
		if (active == entry::absent) return executable::clean;
		prefix bytes{};
		return disk.read(path, bytes) ? classify(bytes) : executable::unreadable;
	}

#ifdef RPCS3_UWP
	inline executable check(const std::string& hdd, const std::string& id)
	{
		struct host
		{
			entry stat(const std::string& path) const
			{
				fs::stat_t info{};
				if (!fs::get_stat(path, info)) return fs::g_tls_error == fs::error::noent ? entry::absent : entry::unsafe;
				if (info.is_symlink) return entry::unsafe;
				return info.is_directory ? entry::directory : entry::file;
			}

			bool read(const std::string& path, prefix& bytes) const
			{
				fs::file input{path};
				DWORD got = 0;
				return input && ReadFile(input.get_handle(), bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr)
					&& got == bytes.size();
			}
		} disk;
		return inspect(hdd, id, disk);
	}
#endif
}
