#include "stdafx.h"
#include "uwp_lbp_eboot.h"
#include "uwp_lbp_patchwork_store.h"
#include "Crypto/sha1.h"
#include "Crypto/utils.h"
#include "Loader/PSF.h"
#include "uwp_storage.h"

#include <mutex>

namespace uwp_lbp::patchwork
{
	namespace
	{
		std::mutex config_mutex;

		bool plain_dir(const std::string& path)
		{
			fs::stat_t stat{};
			return fs::get_stat(path, stat) && stat.is_directory && !stat.is_symlink;
		}

		std::optional<std::size_t> file_size(const std::string& path, std::size_t limit)
		{
			fs::stat_t stat{};
			if (!fs::get_stat(path, stat))
			{
				if (fs::g_tls_error == fs::error::noent) return 0;
				return {};
			}
			if (stat.is_directory || stat.is_symlink || !stat.size || stat.size > limit) return {};
			return static_cast<std::size_t>(stat.size);
		}

		std::optional<std::string> read_file(const std::string& path, std::size_t limit)
		{
			const auto size = file_size(path, limit);
			if (!size) return {};
			if (*size == 0) return std::string{};
			// Synchronous local disk handle. A drive removed mid-read should
			// return a recoverable error. Read one extra byte to detect growth.
			fs::file input{path};
			std::string data(*size + 1, '\0');
			DWORD count = 0;
			if (!input || !ReadFile(input.get_handle(), data.data(), static_cast<DWORD>(data.size()), &count, nullptr)
				|| count != *size)
				return {};
			data.resize(*size);
			return data;
		}

		struct elf_digest
		{
			sha1_context context{};
			elf_digest() { sha1_starts(&context); }
			void update(const unsigned char* data, std::size_t size) { sha1_update(&context, data, size); }
			std::array<unsigned char, 20> finish()
			{
				std::array<unsigned char, 20> value{};
				sha1_finish(&context, value.data());
				return value;
			}
		};

		eboot::result check_eboot(const std::string& hdd, const std::string& id, bool& backup)
		{
			using eboot::result;
			if (!eboot::valid_serial(id) || hdd.empty() || !plain_dir(hdd)) return result::unreadable;
			const auto games = hdd + (hdd.ends_with('/') || hdd.ends_with('\\') ? "" : "/") + "game";
			const auto title = games + "/" + id;
			const auto usrdir = title + "/USRDIR";
			const auto path = usrdir + "/EBOOT.BIN";
			for (const auto* directory : {&games, &title, &usrdir})
			{
				fs::stat_t stat{};
				if (!fs::get_stat(*directory, stat))
					return fs::g_tls_error == fs::error::noent ? result::missing : result::unreadable;
				if (!stat.is_directory || stat.is_symlink) return result::unreadable;
			}

			// Refresher prefers the backup if one exists, even if the active
			// executable has since been replaced with a newer update.
			backup = fs::exists(path + ".ORIG");
			if (!backup && fs::g_tls_error != fs::error::noent) return result::unreadable;
			fs::stat_t stat{};
			if (!fs::get_stat(path, stat))
				return fs::g_tls_error == fs::error::noent ? result::missing : result::unreadable;
			if (stat.is_directory || stat.is_symlink) return result::unreadable;

			auto metadata = read_file(title + "/PARAM.SFO", 1u << 20);
			if (!metadata) return result::unreadable;
			if (metadata->empty()) return result::unknown;
			const auto sfo = psf::load_object(fs::make_stream(std::move(*metadata)), "PARAM.SFO");
			const auto category = psf::get_string(sfo, "CATEGORY");
			if (psf::get_string(sfo, "TITLE_ID") != id || (category != "GD" && category != "HG"))
				return result::unknown;

			fs::file input{path};
			if (!input) return result::unreadable;
			elf_digest hash;
			return eboot::scan(stat.size, [&](unsigned char* data, std::size_t size) -> std::size_t
			{
				DWORD count = 0;
				if (!ReadFile(input.get_handle(), data, static_cast<DWORD>(size), &count, nullptr))
					return std::string_view::npos;
				return count;
			}, hash);
		}

		struct game_drive
		{
			const std::string& hdd;
			const std::string plugins = hdd + (hdd.ends_with('/') || hdd.ends_with('\\') ? "" : "/") + "plugins";
			const std::string config = plugins + "/patchwork/";

			bool ready() const
			{
				if (hdd.empty() || !plain_dir(hdd) || !plain_dir(plugins) || !plain_dir(config))
					return false;
				// Never write 1.3 files alongside a newer TOML-based setup.
				if (fs::exists(config + "patchwork.toml") || fs::g_tls_error != fs::error::noent)
					return false;
				const auto module = read_file(plugins + "/patchwork.sprx", detail::module_size);
				return module && module->size() == detail::module_size &&
					sha256_get_hash(module->data(), module->size(), true) == detail::module_sha256;
			}

			std::optional<std::string> read(const char* name, std::size_t limit) const
			{
				return read_file(config + name, limit);
			}

			std::optional<std::size_t> key_size(const char* name) const
			{
				// The UI only needs to know whether a key exists.
				return file_size(config + name, 15);
			}

			std::optional<bool> key_staged() const
			{
				fs::stat_t stat{};
				if (!fs::get_stat(config + detail::next_key, stat))
				{
					if (fs::g_tls_error == fs::error::noent) return false;
					return {};
				}
				// The drive may have disappeared before the first byte.
				if (stat.is_directory || stat.is_symlink || stat.size > 15) return {};
				return true;
			}

			// Avoid fs::pending_file on USB. Its Windows commit path expects
			// the handle to remain available throughout a disposition change.
			bool create(const char* name, std::string_view bytes) const
			{
				const auto path = config + name;
				const auto temp = fs::generate_neighboring_path(path, 0);
				fs::file out{temp, fs::write_new};
				if (!out) return false;
				const bool ok = uwp_storage::write_all(out, bytes.data(), bytes.size()) && FlushFileBuffers(out.get_handle());
				out.close();
				if (ok && fs::rename(temp, path, false)) return true;
				fs::remove_file(temp);
				return false;
			}

			bool stage_key(std::string_view key) const
			{
				fs::file out{config + detail::next_key, fs::write_new};
				return uwp_storage::write_all(out, key.data(), key.size()) && FlushFileBuffers(out.get_handle());
			}

			bool move(const char* source, const char* dest) const
			{
				return fs::rename(config + source, config + dest, false);
			}

			bool remove(const char* name) const
			{
				return fs::remove_file(config + name);
			}
		};
	}

	status inspect(const std::string& hdd)
	{
		std::lock_guard lock(config_mutex);
		const game_drive disk{hdd};
		return detail::store<const game_drive>{disk}.load().info;
	}

	std::string inspect_game(const std::string& hdd, const std::string& id)
	{
		bool backup = false;
		const auto state = check_eboot(hdd, id, backup);
		return eboot::message(state, backup, state == eboot::result::detected && inspect(hdd).editable);
	}

	std::string set_provider(const std::string& hdd, provider target)
	{
		std::lock_guard lock(config_mutex);
		const game_drive disk{hdd};
		return detail::store<const game_drive>{disk}.select(target);
	}

	std::string set_join_key(const std::string& hdd, std::string_view key)
	{
		std::lock_guard lock(config_mutex);
		const game_drive disk{hdd};
		return detail::store<const game_drive>{disk}.set_key(key);
	}

	std::string recover(const std::string& hdd)
	{
		std::lock_guard lock(config_mutex);
		const game_drive disk{hdd};
		return detail::store<const game_drive>{disk}.recover();
	}
}
