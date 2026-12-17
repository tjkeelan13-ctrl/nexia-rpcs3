#pragma once

#include "uwp_game_uninstall.h"
#include <windows.h>
#include <memory>

// Same brokered USB access as Utilities/File.cpp.
extern "C"
{
	HANDLE WINAPI CreateFileFromAppW(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
	HANDLE WINAPI FindFirstFileExFromAppW(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
}

namespace uwp_game_uninstall
{
	struct windows_disk
	{
		struct item
		{
			identity stamp;
			HANDLE file = INVALID_HANDLE_VALUE;
			~item() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }

			// No second path lookup after the identity check, even on USB.
			bool unlink() const
			{
				FILE_DISPOSITION_INFO dispose{TRUE};
				return SetFileInformationByHandle(file, FileDispositionInfo, &dispose, sizeof(dispose));
			}
		};

		static std::wstring native(const std::string& path)
		{
			if (path.empty() || path.size() > 4096 || path.find('\0') != path.npos) return {};
			std::wstring out(path.size(), L'\0');
			const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
				static_cast<int>(path.size()), out.data(), static_cast<int>(out.size()));
			if (!n) return {};
			out.resize(n);
			std::replace(out.begin(), out.end(), L'/', L'\\');
			return L"\\\\?\\" + out;
		}

		static std::unique_ptr<item> open(const std::string& path, bool directory, bool deleting)
		{
			const auto name = native(path);
			if (name.empty()) return {};
			const DWORD access = FILE_READ_ATTRIBUTES | (deleting ? DELETE : 0);
			const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
			const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
			auto out = std::make_unique<item>();
			out->file = CreateFileW(name.c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
			if (out->file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED)
				out->file = CreateFileFromAppW(name.c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
			BY_HANDLE_FILE_INFORMATION info{};
			if (out->file == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(out->file, &info) ||
				(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_SYSTEM)) ||
				!!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
				(deleting && !directory && (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY))) return {};
			auto join = [](DWORD hi, DWORD lo) { return (std::uint64_t{hi} << 32) | lo; };
			out->stamp = {info.dwVolumeSerialNumber, join(info.nFileIndexHigh, info.nFileIndexLow),
				join(info.ftCreationTime.dwHighDateTime, info.ftCreationTime.dwLowDateTime),
				join(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime),
				join(info.nFileSizeHigh, info.nFileSizeLow)};
			return out;
		}

		static std::optional<identity> identify(const std::string& path)
		{
			if (auto f = open(path, false, false)) return f->stamp;
			return {};
		}

		static bool list(const std::string& path, std::vector<entry>& entries)
		{
			const auto native_path = native(path);
			if (native_path.empty()) return false;
			const auto pattern = native_path + L"\\*";
			WIN32_FIND_DATAW data{};
			HANDLE search = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
			if (search == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED)
				search = FindFirstFileExFromAppW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
			if (search == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
			struct guard
			{
				HANDLE handle;
				~guard() { FindClose(handle); }
			} close_search{search};
			do
			{
				const std::wstring_view source(data.cFileName);
				if (source == L"." || source == L"..") continue;
				if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || entries.size() >= 250000) return false;
				char name[1024];
				const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, source.data(),
					static_cast<int>(source.size()), name, sizeof(name), nullptr, nullptr);
				if (!n) return false;
				entries.push_back({std::string(name, static_cast<std::size_t>(n)), !!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)});
			} while (FindNextFileW(search, &data));
			return GetLastError() == ERROR_NO_MORE_FILES;
		}
	};
}
