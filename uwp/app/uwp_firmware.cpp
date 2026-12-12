// PS3 firmware (PS3UPDAT.PUP) installation without Qt. Same steps as desktop RPCS3's
// main_window::HandlePupInstallation: validate the PUP, take the update_files TAR, decrypt
// each dev_flash_* package and extract it into dev_flash.

#include "stdafx.h"
#include "uwp_firmware.h"
#include "uwp_firmware_cache.h"
#include <atomic>

#include "Crypto/key_vault.h"
#include "Crypto/sha256.h"
#include "Crypto/unself.h"
#include "Emu/VFS.h"
#include "Emu/vfs_config.h"
#include "Loader/PUP.h"
#include "Loader/TAR.h"
#include "Utilities/File.h"
#include "util/sysinfo.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <curl/curl.h>
#include "uwp_storage.h"

LOG_CHANNEL(fw_log, "UWPFW");

namespace uwp_firmware
{
	static std::string install_pup(fs::file pup_f, const std::string& path, progress& prog)
	{
		if (!pup_f)
		{
			fw_log.error("Error opening PUP file %s (%s)", path, fs::g_tls_error);
			return "The firmware file couldn't be opened.";
		}

		pup_object pup(std::move(pup_f));

		switch (pup.operator pup_error())
		{
		case pup_error::header_read:
			fw_log.error("%s", pup.get_formatted_error());
			return "The firmware file is empty.";
		case pup_error::header_magic:
			fw_log.error("Not a PUP file: %s", path);
			return "The file is not a PS3 firmware (PUP) file.";
		case pup_error::expected_size:
			fw_log.error("%s", pup.get_formatted_error());
			return "The firmware file is incomplete. Try downloading it again.";
		case pup_error::header_file_count:
		case pup_error::file_entries:
		case pup_error::stream:
			fw_log.error("PUP file is invalid: %s", pup.get_formatted_error());
			return "The firmware file is corrupted.";
		case pup_error::hash_mismatch:
			fw_log.error("PUP hash check failed");
			return "The firmware file's contents are corrupted.";
		case pup_error::ok:
			break;
		}

		fs::file update_files_f = pup.get_file(0x300);
		const usz update_files_size = update_files_f ? update_files_f.size() : 0;
		if (!update_files_size)
		{
			fw_log.error("Couldn't find the installation packages database");
			return "The firmware file's contents are corrupted.";
		}

		fs::device_stat dev_stat{};
		if (fs::statfs(g_cfg_vfs.get_dev_flash(), dev_stat) && dev_stat.avail_free < update_files_size)
		{
			fw_log.error("Out of disk space ('%s', needed: %d bytes)", g_cfg_vfs.get_dev_flash(), update_files_size - dev_stat.avail_free);
			return "Not enough free space.";
		}

		tar_object update_files(update_files_f);

		// The main TAR holds dev_flash_* entries, which are encrypted TARs of the dev_flash files.
		auto names = update_files.get_filenames();
		names.erase(std::remove_if(names.begin(), names.end(), [](const std::string& s) { return s.find("dev_flash_") == umax; }), names.end());
		if (names.empty())
		{
			fw_log.error("No dev_flash_* packages were found");
			return "The firmware file's contents are corrupted.";
		}

		std::string version;
		if (fs::file v = pup.get_file(0x100))
			version = v.to_string();
		if (const usz pos = version.find('\n'); pos != umax)
			version.erase(pos);
		if (version.empty())
		{
			fw_log.error("No version data was found");
			return "The firmware file's contents are corrupted.";
		}

		prog.version = version;
		prog.total = ::size32(names);
		prog.done = 0;

		if (const std::string installed = utils::get_firmware_version(); !installed.empty())
			fw_log.warning("Reinstalling firmware: old=%s, new=%s", installed, version);
		fw_log.notice("Installing firmware %s from %s (%u packages)", version, path, prog.total.load());

		// tar_object::extract() writes through this mount point.
		fs::create_path(g_cfg_vfs.get_dev_flash());
		vfs::mount("/dev_flash", g_cfg_vfs.get_dev_flash());

		for (const auto& name : names)
		{
			auto stream = update_files.get_file(name);
			if (stream->m_file_handler)
			{
				// Forcefully read all the data
				stream->m_file_handler->handle_file_op(*stream, 0, stream->get_size(umax), nullptr);
			}

			fs::file update_file = fs::make_stream(std::move(stream->data));

			SCEDecrypter self_dec(update_file);
			self_dec.LoadHeaders();
			self_dec.LoadMetadata(SCEPKG_ERK, SCEPKG_RIV);
			self_dec.DecryptData();

			auto dev_flash_tar_f = self_dec.MakeFile();
			if (dev_flash_tar_f.size() < 3)
			{
				fw_log.error("PUP contents are invalid (package=%s)", name);
				return "The firmware could not be decompressed.";
			}

			tar_object dev_flash_tar(dev_flash_tar_f[2]);
			if (!dev_flash_tar.extract())
			{
				fw_log.error("TAR contents are invalid (package=%s)", name);
				return "The firmware contents could not be extracted.";
			}

			prog.done++;
		}

		fw_log.success("Installed PS3 firmware version %s", version);
		return {};
	}

	std::string install(const std::string& path, progress& prog)
	{
		return install_pup(fs::file(path), path, prog);
	}

	namespace
	{
		// Complete retail 4.93 PUP linked by PlayStation Support. The published PS3 URL uses HTTP.
		// Verify the entire file against this pinned SHA-256 before any firmware is extracted.
		constexpr std::array<u8, 32> official_hash = {
			0x15, 0x84, 0x71, 0xfd, 0x83, 0x4f, 0x8e, 0xa8, 0x03, 0x61, 0x36, 0xb6, 0xaa, 0xb4, 0x3c, 0xd8,
			0x6c, 0x7b, 0xa7, 0x3d, 0x79, 0xca, 0x30, 0xe0, 0xaf, 0x3c, 0x0f, 0xe0, 0x00, 0x1c, 0xf3, 0x65
		};

		std::array<std::string, 2> backups;
		std::array<std::atomic<bool>, 2> failed{};

		// Only our private staging name is disposable. A previous good copy survives a
		// failed/cancelled transfer. Keep the write-locked handle across the same-drive rename.
		struct staged_pup
		{
			std::string path;
			fs::file file;

			~staged_pup()
			{
				if (file && !path.empty())
				{
					file.close();
					fs::remove_file(path);
				}
			}
		};

		struct transfer
		{
			fs::file& file;
			progress& prog;
			mbedtls_sha256_context hash{};
			bool write_failed = false;
		};

		size_t receive(char* data, size_t size, size_t count, void* opaque) noexcept
		{
			auto& t = *static_cast<transfer*>(opaque);
			const u32 received = t.prog.received.load();
			if (!size || count > (download_size - received) / size || t.prog.download.load() == download_state::cancelled)
				return 0;
			const size_t bytes = size * count;
			t.write_failed = !uwp_storage::write_all(t.file, data, bytes);
			if (t.write_failed || mbedtls_sha256_update_ret(&t.hash, reinterpret_cast<const u8*>(data), bytes))
				return 0;
			t.prog.received = received + static_cast<u32>(bytes);
			return bytes;
		}

		int check_cancel(void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
		{
			return static_cast<progress*>(opaque)->download.load() == download_state::cancelled ? 1 : 0;
		}
	}

	void set_storage(const std::string& local, const std::string& storage_root)
	{
		backups[0] = backup_path(storage_root.empty() ? local : storage_root, official_version);
		if (!storage_root.empty()) backups[1] = backup_path(local, official_version);
	}

	std::string saved_copy()
	{
		for (usz i = 0; i < backups.size(); ++i)
		{
			if (backups[i].empty() || failed[i]) continue;
			if (fs::file file{backups[i]}; file && file.size() == download_size) return backups[i];
		}
		return {};
	}

	std::string restore(const std::string& path, progress& prog)
	{
		if (path.empty() || (path != backups[0] && path != backups[1])) return "Refresh the Install tab.";
		fs::file file{path, fs::read + fs::write + fs::lock};
		if (!file) return "Reconnect the drive holding the saved firmware, then refresh the Install tab.";
		mbedtls_sha256_context hash{};
		mbedtls_sha256_init(&hash);
		std::array<u8, 32> digest{};
		const bool ok = !mbedtls_sha256_starts_ret(&hash, 0) &&
			read_backup(file.size(), download_size, [&](u8* data, u32 n)
			{
				DWORD got = 0;
				return ReadFile(file.get_handle(), data, n, &got, nullptr) && got == n;
			}, [&](const u8* data, u32 n)
			{
				prog.received += n;
				return prog.download.load() != download_state::cancelled && !mbedtls_sha256_update_ret(&hash, data, n);
			}) && !mbedtls_sha256_finish_ret(&hash, digest.data()) && digest == official_hash;
		mbedtls_sha256_free(&hash);
		if (prog.download.exchange(download_state::idle) == download_state::cancelled) return "Download cancelled.";
		if (!ok)
		{
			failed[path == backups[0] ? 0 : 1] = true;
			return "The saved copy failed verification. Refresh Install and download a new copy from PlayStation.";
		}
		file.seek(0);
		return install_pup(std::move(file), path, prog);
	}

	std::string download_and_install(progress& prog, bool save_only)
	{
		if (backups[0].empty()) return "Restart the app to select a firmware drive.";
		staged_pup temp;
		usz selected = 0;
		for (; selected < backups.size(); ++selected)
		{
			if (backups[selected].empty()) continue;
			const auto dir = fs::get_parent_dir(backups[selected]);
			fs::device_stat space{};
			if (!fs::create_path(dir) || (fs::statfs(dir, space) && space.avail_free < download_size)) continue;
			temp.path = backups[selected] + ".part";
			// Remove only a stale partial from an interrupted download, never a complete PUP.
			fs::remove_file(temp.path);
			if (temp.file.open(temp.path, fs::read + fs::write + fs::create + fs::excl + fs::lock)) break;
		}
		if (!temp.file)
			return "Make at least 197 MiB available on the game drive or Xbox, or select a USB firmware file.";

		std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
		if (!curl)
			return "The download could not start. Retry or select a USB firmware file.";
		transfer t{temp.file, prog};
		mbedtls_sha256_init(&t.hash);
		if (mbedtls_sha256_starts_ret(&t.hash, 0))
		{
			mbedtls_sha256_free(&t.hash);
			return "Could not start firmware verification.";
		}
		curl_easy_setopt(curl.get(), CURLOPT_BUFFERSIZE, 256L * 1024L);
		curl_easy_setopt(curl.get(), CURLOPT_URL, official_url);
		curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
		curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
		curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 15L);
		curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT, 1024L);
		curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME, 60L);
		curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 1800L);
		curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, receive);
		curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &t);
		curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, check_cancel);
		curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &prog);
		const CURLcode result = curl_easy_perform(curl.get());
		long status = 0;
		curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
		std::array<u8, 32> digest{};
		const int hash_error = mbedtls_sha256_finish_ret(&t.hash, digest.data());
		mbedtls_sha256_free(&t.hash);
		if (prog.download.exchange(download_state::idle) == download_state::cancelled)
			return "Download cancelled.";
		if (result != CURLE_OK || status != 200 || prog.received.load() != download_size || hash_error || digest != official_hash)
		{
			fw_log.warning("Firmware download rejected: HTTP %d, curl %d, %u bytes", status, static_cast<int>(result), prog.received.load());
			if (t.write_failed)
				return "The firmware drive stopped accepting writes. Reconnect it or free space, then try again.";
			return "A complete, verified firmware download was unavailable. Retry or select PS3UPDAT.PUP from USB.";
		}
		if (!FlushFileBuffers(temp.file.get_handle()))
			return "The firmware drive could not finish writing. Check the drive and free space, then retry.";
		if (!fs::rename(temp.path, backups[selected], true))
		{
			// Some removable drives require closing the source first. Reverify the
			// reopened handle in this case before using it for installation.
			temp.file.close();
			if (!fs::rename(temp.path, backups[selected], true))
			{
				fs::remove_file(temp.path);
				return "The verified firmware could not be saved. Check the drive and free space, then retry.";
			}
			failed[selected] = false;
			if (save_only) return {};
			prog.received = 0;
			prog.download = download_state::verifying;
			return restore(backups[selected], prog);
		}
		temp.path.clear();
		failed[selected] = false;
		if (save_only) return {};
		temp.file.seek(0);
		return install_pup(std::move(temp.file), backups[selected], prog);
	}
}
