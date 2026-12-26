#include "stdafx.h"
#include "Emu/VFS.h"
#include "Emu/System.h"
#include "TRP.h"
#ifdef RPCS3_UWP
#include "uwp/app/uwp_trophy_files.h"
#endif
#include "Crypto/sha1.h"
#include "Utilities/StrUtil.h"

LOG_CHANNEL(trp_log, "Trophy");

static std::string get_entry_name(const TRPEntry& entry)
{
	const std::string_view name{entry.name, sizeof(entry.name)};
	return std::string{name.substr(0, name.find_first_of('\0'))};
}

TRPLoader::TRPLoader(const fs::file& f)
	: m_file(f)
{
}

#ifdef RPCS3_UWP
uwp_trophy::verification TRPLoader::CheckInstalled(std::string_view dest) const
{
	using uwp_trophy::result;
	const std::string root = vfs::get(dest);
	fs::stat_t info{};
	if (!fs::get_stat(root, info))
	{
		if (fs::g_tls_error != fs::error::noent) return {result::blocked};
		// An interruption between the two directory moves leaves the
		// previous complete set here. Recover before installing anything.
		const std::string previous = root + ".nexia-previous";
		if (!fs::get_stat(previous, info))
			return {fs::g_tls_error == fs::error::noent ? result::absent : result::blocked};
		if (!info.is_directory || info.is_symlink || !fs::rename(previous, root, false)) return {result::blocked};
	}
	if (!info.is_directory || info.is_symlink) return {result::blocked};
	const fs::dir dir(root);
	if (!dir) return {result::blocked};

	uwp_trophy::installed_set files;
	for (const auto& file : dir)
	{
		if (!files.add(file.name, file.size, !file.is_directory && !file.is_symlink)) return {result::blocked};
	}

	const u64 length = m_file.size();
	for (const auto& entry : m_entries)
	{
		const std::string name = get_entry_name(entry);
		const u64 offset = entry.offset;
		const u64 size = entry.size;
		if (!uwp_trophy::asset(name) || offset > length || size > length - offset || offset > INT64_MAX)
			return {result::unsupported};
		const std::string leaf = vfs::escape(name, true);
		const std::string path = root + '/' + leaf;
		if (!Emu.IsPathInsideDir(path, root, false) || m_file.seek(static_cast<s64>(offset)) != offset)
			return {result::unreadable};
		if (!files.match(leaf, size, [&] { return fs::file(path); },
			[&](void* out, usz count) { return m_file.read(out, count); })) break;
	}
	return files.finish();
}
#endif

bool TRPLoader::Install(std::string_view dest, bool /*show*/)
{
	if (!m_file)
	{
		fs::g_tls_error = fs::error::noent;
		return false;
	}

	fs::g_tls_error = {};

	const std::string local_path = vfs::get(dest);

	const std::string temp = fmt::format(u8"%s.＄temp＄%u", local_path, utils::get_unique_tsc());

	if (!fs::create_dir(temp))
	{
		trp_log.error("Failed to create temp dir: '%s' (error=%s)", temp, fs::g_tls_error);
		return false;
	}

	// Save TROPUSR.DAT
#ifdef RPCS3_UWP
	const u64 length = m_file.size();
	const std::string user = local_path + "/TROPUSR.DAT";
	fs::stat_t info{};
	const bool existing = fs::get_stat(local_path, info);
	const bool accessible = existing ? info.is_directory && !info.is_symlink : fs::g_tls_error == fs::error::noent;
	const bool saved = accessible && (!existing || (fs::get_stat(user, info)
		? !info.is_directory && !info.is_symlink && fs::copy_file(user, temp + "/TROPUSR.DAT", false)
		: fs::g_tls_error == fs::error::noent));
	if (!saved)
	{
		const auto error = fs::g_tls_error;
		fs::remove_all(temp);
		fs::g_tls_error = error;
		return false;
	}
#else
	if (!fs::copy_file(local_path + "/TROPUSR.DAT", temp + "/TROPUSR.DAT", false))
	{
		trp_log.error("Failed to copy TROPUSR.DAT from '%s' to '%s' (error=%s)", local_path, temp, fs::g_tls_error);
	}
#endif

	std::vector<char> buffer(65536);

	bool success = true;
	for (const TRPEntry& entry : m_entries)
	{
#ifdef RPCS3_UWP
		const u64 offset = entry.offset;
		if (!uwp_trophy::asset(get_entry_name(entry)) || offset > length || static_cast<u64>(entry.size) > length - offset ||
			offset > INT64_MAX || m_file.seek(static_cast<s64>(offset)) != offset || !m_file.read(buffer, entry.size))
#else
		m_file.seek(entry.offset);
		if (!m_file.read(buffer, entry.size))
#endif
		{
			trp_log.error("Failed to read TRPEntry at: offset=0x%x, size=0x%x", entry.offset, entry.size);
#ifdef RPCS3_UWP
			success = false;
			break;
#else
			continue; // ???
#endif
		}

		// Create the file in the temporary directory
		const std::string entry_name = get_entry_name(entry);
		const std::string filename = temp + '/' + vfs::escape(entry_name, true);

		if (!Emu.IsPathInsideDir(filename, temp, false))
		{
			trp_log.error("Error extracting %s from TRP: target path '%s' would be extracted outside of '%s'", entry_name, filename, temp);
			success = false;
			break;
		}

#ifdef RPCS3_UWP
		{
			const fs::file output(filename, fs::create + fs::excl + fs::write);
			success = output && output.write(buffer.data(), buffer.size()) == buffer.size();
			if (success && !uwp_trophy::icon(entry_name)) output.sync();
		}
#else
		success = fs::write_file<true>(filename, fs::create + fs::excl, buffer);
#endif
		if (!success)
		{
			trp_log.error("Failed to write file '%s' (error=%s)", filename, fs::g_tls_error);
			break;
		}
	}

	if (success)
	{
#ifdef RPCS3_UWP
		// Never delete the live unlock database to make room for the new
		// set. A stale backup blocks replacement instead of being erased.
		const std::string previous = local_path + ".nexia-previous";
		success = !existing || fs::rename(local_path, previous, false);
		if (success)
		{
			success = fs::rename(temp, local_path, false);
			if (existing && !success)
			{
				const auto error = fs::g_tls_error;
				if (!fs::rename(previous, local_path, false))
					trp_log.error("Could not restore the previous trophy directory. Retaining it for recovery.");
				fs::g_tls_error = error;
			}
			else if (existing && !fs::remove_all(previous))
			{
				trp_log.warning("Previous trophy directory retained after successful install");
			}
		}
#else
		success = fs::remove_all(local_path, true, true);

		if (success)
		{
			// Atomically create trophy data (overwrite existing data)
			success = fs::rename(temp, local_path, false);
			if (!success)
			{
				trp_log.error("Failed to move directory '%s' to '%s' (error=%s)", temp, local_path, fs::g_tls_error);
			}
		}
		else
		{
			trp_log.error("Failed to remove directory '%s' (error=%s)", local_path, fs::g_tls_error);
		}
#endif
	}

	if (!success)
	{
		// Remove temporary directory manually on failure (removed automatically on success)
		auto old_error = fs::g_tls_error;
		fs::remove_all(temp);
		fs::g_tls_error = old_error;
	}

	return success;
}

bool TRPLoader::LoadHeader(bool show)
{
	if (!m_file)
	{
		return false;
	}

	m_file.seek(0);

	if (!m_file.read(m_header))
	{
		return false;
	}

	if (m_header.trp_magic != 0xDCA24D00)
	{
		return false;
	}

	if (show)
	{
		trp_log.notice("TRP version: 0x%x", m_header.trp_version);
	}

	if (m_header.trp_version >= 2)
	{
		if (m_header.trp_file_size < sizeof(TRPHeader))
		{
			trp_log.error("Trophy file size too small (trp_file_size=%d, expected >= %d)", m_header.trp_file_size, sizeof(TRPHeader));
			return false;
		}

		std::vector<u8> file_contents;

		m_file.seek(0);
		if (!m_file.read(file_contents, m_header.trp_file_size))
		{
			trp_log.notice("Failed verifying checksum");
#ifdef RPCS3_UWP
			return false;
#endif
		}
		else
		{
			ensure(file_contents.size() >= sizeof(TRPHeader));
			ensure(file_contents.size() == m_header.trp_file_size);

			std::memset(&(reinterpret_cast<TRPHeader*>(file_contents.data()))->sha1, 0, 20);

			unsigned char hash[20];
			sha1(file_contents.data(), m_header.trp_file_size, hash);

			if (std::memcmp(hash, m_header.sha1, 20) != 0)
			{
				trp_log.error("Invalid checksum of TROPHY.TRP file");
				return false;
			}
		}

		m_file.seek(sizeof(m_header));
	}

	m_entries.clear();

	if (!m_file.read(m_entries, m_header.trp_files_count))
	{
		return false;
	}

	if (show)
	{
		for (const auto& entry : m_entries)
		{
			trp_log.notice("TRP entry #%u: %s", &entry - m_entries.data(), get_entry_name(entry));
		}
	}

	return true;
}

u64 TRPLoader::GetRequiredSpace() const
{
	const u64 file_size = m_header.trp_file_size;
	const u64 file_element_size = u64{1} * m_header.trp_files_count * m_header.trp_element_size;

	return file_size - sizeof(m_header) - file_element_size;
}

bool TRPLoader::ContainsEntry(std::string_view filename)
{
	if (filename.size() >= sizeof(TRPEntry::name))
	{
		return false;
	}

	for (const TRPEntry& entry : m_entries)
	{
		if (get_entry_name(entry) == filename)
		{
			return true;
		}
	}
	return false;
}

void TRPLoader::RemoveEntry(std::string_view filename)
{
	if (filename.size() >= sizeof(TRPEntry::name))
	{
		return;
	}

	std::vector<TRPEntry>::iterator i = m_entries.begin();
	while (i != m_entries.end())
	{
		if (get_entry_name(*i) == filename)
		{
			i = m_entries.erase(i);
		}
		else
		{
			i++;
		}
	}
}

void TRPLoader::RenameEntry(std::string_view oldname, std::string_view newname)
{
	if (oldname.size() >= sizeof(TRPEntry::name) || newname.size() >= sizeof(TRPEntry::name))
	{
		return;
	}

	for (TRPEntry& entry : m_entries)
	{
		if (get_entry_name(entry) == oldname)
		{
			strcpy_trunc(entry.name, newname);
		}
	}
}
