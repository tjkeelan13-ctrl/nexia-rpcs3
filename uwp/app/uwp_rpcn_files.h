#pragma once

#include "uwp_storage.h"
#include <algorithm>
#include <string>
#include <string_view>

namespace uwp_rpcn_files
{
	enum class read_result { absent, failed, ok };

	inline read_result read(const std::string& path, DWORD limit, std::string& bytes)
	{
		if (path.empty() || fs::is_symlink(path)) return read_result::failed;
		fs::file file(path, fs::read);
		if (!file) return fs::g_tls_error == fs::error::noent ? read_result::absent : read_result::failed;
		LARGE_INTEGER size{};
		if (!GetFileSizeEx(file.get_handle(), &size) || size.QuadPart <= 0 || size.QuadPart > limit)
			return read_result::failed;
		const auto count = static_cast<DWORD>(size.QuadPart);
		bytes.resize(count);
		DWORD got = 0;
		if (!ReadFile(file.get_handle(), bytes.data(), count, &got, nullptr) || got != count)
			return read_result::failed;
		return read_result::ok;
	}

	inline void wipe(std::string& bytes)
	{
		if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size());
	}

	struct wipe_at_exit
	{
		std::string& bytes;
		~wipe_at_exit() { wipe(bytes); }
	};

	// LocalState must allow a single replace. Never use the USB delete-then-rename
	// fallback for migration. Losing the destination could strand the only login.
	inline std::wstring wide_path(const std::string& path)
	{
		const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
		if (count <= 1) return {};
		std::wstring wide(count, L'\0');
		if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, wide.data(), count)) return {};
		wide.pop_back();
		std::replace(wide.begin(), wide.end(), L'/', L'\\');
		return wide;
	}

	inline bool write_local(const std::string& path, std::string_view ciphertext)
	{
		if (path.empty() || ciphertext.empty() || fs::is_symlink(path)) return false;
		const auto temp = fs::generate_neighboring_path(path, 0);
		const auto source = wide_path(temp), dest = wide_path(path);
		if (source.empty() || dest.empty()) return false;
		fs::file out(temp, fs::create + fs::write + fs::excl);
		if (!out) return false;
		const bool ok = uwp_storage::write_all(out, ciphertext.data(), ciphertext.size()) && FlushFileBuffers(out.get_handle());
		out.close();
		if (ok && MoveFileExW(source.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
		fs::remove_file(temp);
		return false;
	}

	// An interrupted USB replacement leaves .previous available for restore.
	// Never replace that fallback if the drive has gone away or a move failed.
	inline bool write_backup(const std::string& path, std::string_view ciphertext, bool replace)
	{
		if (path.empty() || ciphertext.empty() || fs::is_symlink(path) || fs::exists(path + ".previous")) return false;
		const auto temp = fs::generate_neighboring_path(path, 0);
		fs::file out(temp, fs::create + fs::write + fs::excl);
		if (!out) return false;
		const bool written = uwp_storage::write_all(out, ciphertext.data(), ciphertext.size()) && FlushFileBuffers(out.get_handle());
		out.close();
		if (written)
		{
			const auto previous = path + ".previous";
			const bool moved = replace && fs::rename(path, previous, false);
			if (!replace || moved)
			{
				if (fs::rename(temp, path, false))
				{
					if (moved) fs::remove_file(previous);
					return true;
				}
				if (moved) fs::rename(previous, path, false);
			}
		}
		fs::remove_file(temp);
		return false;
	}
}
