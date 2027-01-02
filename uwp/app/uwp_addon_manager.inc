// Included inside uwp_frontend.cpp's private namespace. Game metadata is
// fetched away from the UI and never downloads a package on its own.
namespace addons
{
	using version_key = std::pair<std::string, std::string>;
	using update_result = uwp_title_updates::result;
	struct check_state
	{
		std::string version;
		std::shared_ptr<const update_result> result;
	};

	// These maps share g_data_mutex with the game snapshot. One low-priority
	// queue serves both scan passes, including USB and newly installed games.
	std::map<version_key, check_state> checks;
	std::deque<version_key> pending, ready_updates;
	std::set<std::string> handled; // one automatic attempt or launch choice per serial per session
	bool paused = false; // UI thread, for the remainder of this app session
	bool automatic_enabled(const std::string& id);

	bool checking = false;

	void check_worker()
	{
		thread_ctrl::scoped_priority low_prio(-1);
		for (;;)
		{
			version_key key;
			{
				std::lock_guard lock(g_data_mutex);
				if (pending.empty())
				{
					checking = false;
					return;
				}
				key = std::move(pending.front());
				pending.pop_front();
			}
			const auto version = effective_app_version(key.first, key.second);
			auto result = std::make_shared<update_result>(uwp_title_updates::check(key.first, version));
			{
				std::lock_guard lock(g_data_mutex);
				const auto it = checks.find(key);
				if (it != checks.end() && !it->second.result)
				{
					if (result->error.empty() && !result->packages.empty() && !handled.contains(key.first)) ready_updates.push_back(key);
					it->second = {version, std::move(result)};
					++g_data_serial;
				}
			}
		}
	}

	void publish(const std::string& id, const std::string& version, std::shared_ptr<const update_result> result)
	{
		std::lock_guard lock(g_data_mutex);
		for (auto& [key, state] : checks)
		{
			if (key.first == id && uwp_title_updates::version_number(version) >= uwp_title_updates::version_number(key.second))
				state = {version, result};
		}
		++g_data_serial;
	}

	std::shared_ptr<const update_result> cached(const std::string& id, const std::string& version)
	{
		std::lock_guard lock(g_data_mutex);
		for (const auto& [key, state] : checks)
			if (key.first == id && state.version == version && state.result) return state.result;
		return {};
	}
}

void queue_title_checks_locked()
{
	if (!g_host.no_storage.empty() || g_fw_version.empty()) return;
	for (const auto& game : g_games)
	{
		if (!uwp_title_updates::valid_id(game.title_id) || !uwp_title_updates::version_number(game.version)) continue;
		const addons::version_key key{game.title_id, game.version};
		if (addons::checks.try_emplace(key).second) addons::pending.push_back(key);
	}
	if (!addons::checking && !addons::pending.empty())
	{
		addons::checking = true;
		std::thread(addons::check_worker).detach();
	}
}

std::string update_badge_locked(const game_entry& game, std::string& version)
{
	const auto it = addons::checks.find({game.title_id, game.version});
	if (it == addons::checks.end() || !it->second.result) return {};
	version = it->second.version;
	const auto& result = *it->second.result;
	return result.error.empty() && !result.packages.empty() ? "Update " + result.latest : std::string{};
}

namespace addons
{
	struct pack
	{
		std::string id, name, type, hint;
		bool included = false;
		std::optional<uwp_addon::installed_pack> installed;
		std::string path, url, license, license_url;
		bool licensed = false;
		bool needs_license = false;
		const uwp_addon::source* remote = nullptr;

		bool with_license() const { return licensed || !license.empty() || !license_url.empty(); }
		bool direct() const { return remote && path.empty() && url.empty() && !included && !installed; }
		bool ready() const
		{
			// Never queue the entire online catalog. Bulk selection is limited to
			// supplied packages or add-ons with a matching personal license.
			return !included && !installed && ((!path.empty() || !url.empty()) ? (!needs_license || with_license()) :
				(remote && with_license()));
		}
		std::string status() const
		{
			if (installed) return installed->disabled ? "Disabled" :
				(!licensed && needs_license ? "Installed  ·  Check license" : "Installed");
			if (included) return "Included on disc";
			if (direct()) return with_license() ? "Download with license" : "Download";
			if (ready()) return path.empty() ? "Game Share" : "Ready to install";
			if (!path.empty() || !url.empty()) return "License needed";
			return "Catalog only";
		}
	};

	struct library
	{
		std::string id, version, hdd;
		std::vector<pack> packs;
	};
	using view = std::shared_ptr<const library>;
	using action = std::function<void()>;

	void home(view data);
	void update_preferences(view data);
	void load(std::string id, std::string version, std::string message = {});
	void page(std::string title, std::string header, std::vector<menu_item> items, action back = {})
	{
		auto menu = std::make_unique<list_menu>();
		menu->title = std::move(title);
		menu->header = [header = std::move(header)] { return header; };
		menu->build = [items = std::move(items)] { return items; };
		menu->back = std::move(back);
		g_ui->menu = std::move(menu);
		g_ui->dirty = true;
	}

	// An exclusive job owns the progress panel. A transfer may be cancelled
	// until validation starts. Extraction and local writes cannot be interrupted.
	void run(std::string id, std::string title, std::function<action(addon_job&)> task)
	{
		if (!g_game_settings || g_game_settings->title_id != id || g_in_game || g_rpcn_busy ||
			!Emu.IsStopped(true) || g_installing) return;
		if (!g_host.no_storage.empty() || rpcs3::utils::get_hdd0_dir().empty())
		{
			show_modal("Storage unavailable", "Reconnect your PS3 storage and try again.");
			return;
		}
		if (g_installing.exchange(true)) return;
		g_addon_job = std::make_shared<addon_job>();
		g_addon_job->step(std::move(title));
		std::thread([id = std::move(id), job = g_addon_job, task = std::move(task)]
		{
			auto then = task(*job);
			post_ui([id, then = std::move(then)]
			{
				g_addon_job.reset();
				g_installing = false;
				if (then && !g_in_game && g_game_settings && g_game_settings->title_id == id) then();
			});
		}).detach();
	}

	std::string pkg_id(const package_reader& reader)
	{
		const auto& header = reader.get_header();
		return uwp_addon::content_id({reinterpret_cast<const char*>(&header), sizeof(header)});
	}

	bool matches_dlc(const package_reader& reader, const std::string& id)
	{
		if (!reader.is_valid() || !uwp_addon::valid_id(id) || pkg_id(reader) != id) return false;
		const auto& meta = reader.get_metadata();
		const auto& sfo = reader.get_psf();
		const auto serial = psf::get_string(sfo, "TITLE_ID");
		const auto category = psf::get_string(sfo, "CATEGORY");
		return meta.content_type == PKG_CONTENT_TYPE_GAME_DATA && !(meta.package_type & (PKG_FLAG_PATCH | PKG_FLAG_EBOOT)) &&
			(serial.empty() || serial == std::string_view(id).substr(7, 9)) && (category.empty() || category == "GD") &&
			psf::get_string(sfo, "TARGET_APP_VER").empty();
	}

	std::string exdata_dir()
	{
		const auto disk = profiles();
		const auto selected = disk.load();
		return selected ? disk.path(selected->front()) + "exdata/" : std::string{};
	}

	bool license_present(const std::string& path)
	{
		fs::stat_t st{};
		return !path.empty() && fs::get_stat(path, st) && !st.is_directory && !st.is_symlink && st.size == 16;
	}

	std::string basename_of(const std::string& path)
	{
		return path.substr(path.find_last_of("/\\") + 1);
	}

	void scan(library& data, const std::vector<install_entry>& local, const std::vector<games_net::entry>* shared)
	{
		std::map<std::string, pack> index;
		const auto& serial = data.id;
		for (const auto& row : uwp_addon::catalog)
		{
			if (!uwp_addon::compatible(serial, row.id)) continue;
			auto& p = index[std::string(row.id)];
			p.name = row.name;
			p.type = row.type;
			p.hint = row.version;
			p.remote = uwp_addon::find_source(row.id);
			if (p.remote) p.needs_license = p.remote->separate_license_listed;
			p.included = serial == "BCUS98372" && row.bundled_se;
		}
		for (auto& item : uwp_addon::scan_installed(data.hdd, serial))
		{
			auto& p = index[item.id];
			p.installed = std::move(item);
		}
		std::map<std::string, std::string> licenses;
		for (const auto& file : local)
		{
			if (file.type == install_entry::kind::license && file.size == 16)
			{
				const auto id = uwp_addon::license_id(basename_of(file.path));
				if (uwp_addon::compatible(serial, id)) licenses.emplace(id, file.path);
			}
			if (file.type != install_entry::kind::package) continue;
			// Read only the fixed header of unrelated games on removable storage.
			char bytes[128];
			fs::file input(file.path);
			if (!input || input.read(bytes, sizeof(bytes)) != sizeof(bytes)) continue;
			const auto id = uwp_addon::content_id({bytes, sizeof(bytes)});
			if (!uwp_addon::compatible(serial, id)) continue;
			input.close();
			package_reader reader(file.path);
			if (!matches_dlc(reader, id)) continue;
			auto& p = index[id];
			p.path = file.path;
			p.needs_license = (reader.get_metadata().package_type & PKG_FLAG_REQUIRE_LICENSE) != 0;
			if (p.name.empty()) p.name = file.title;
		}
		if (shared)
		{
			for (const auto& file : *shared)
			{
				if (!uwp_addon::compatible(serial, file.content_id)) continue;
				auto& p = index[file.content_id];
				if (p.path.empty() && !file.url.empty()) p.url = file.url;
				if (p.name.empty()) p.name = file.name;
				p.license_url = file.license_url;
			}
		}
		const auto exdata = exdata_dir();
		for (auto& [id, p] : index)
		{
			p.id = id;
			if (p.name.empty()) p.name = id.substr(20);
			if (p.type.empty()) p.type = "Add-on";
			if (const auto it = licenses.find(id); it != licenses.end()) p.license = it->second;
			if (!p.included)
				p.licensed = !exdata.empty() && license_present(exdata + id + ".rap");
			data.packs.push_back(std::move(p));
		}
		std::sort(data.packs.begin(), data.packs.end(), [](const pack& a, const pack& b) { return a.name < b.name; });
	}

	void load(std::string id, std::string version, std::string message)
	{
		auto data = std::make_shared<library>();
		data->id = id;
		data->version = version;
		data->hdd = rpcs3::utils::get_hdd0_dir();
		std::vector<install_entry> local;
		{
			std::lock_guard lock(g_data_mutex);
			local = g_installs;
		}
		run(id, "Finding add-ons", [data, local = std::move(local), shared = g_library_items, message](addon_job&)
		{
			scan(*data, local, shared.get());
			return [data, message]
			{
				home(data);
				if (!message.empty()) show_modal("DLC & Updates", message);
			};
		});
	}

	// Read exactly one matching license when requested. Do not overwrite
	// an existing license or persist a Game Share address.
	std::string prepare_license(const pack& item, bool required, std::string& path, std::string& bytes)
	{
		const auto dir = exdata_dir();
		if (!dir.empty() && license_present(dir + item.id + ".rap")) return {};
		if (item.license.empty() && item.license_url.empty())
			return required ? "This add-on requires its matching .rap license." : "";
		if (dir.empty()) return "Select a Player 1 profile before importing a license.";
		if (!item.license.empty())
		{
			if (uwp_addon::license_id(basename_of(item.license)) != item.id || !license_present(item.license))
				return "The matching license changed. Refresh the library first.";
			fs::file input(item.license);
			if (input && input.size() == 16) bytes = input.to_string();
		}
		else bytes = games_net::read_sidecar(item.license_url, true);
		if (bytes.size() != 16) return "Could not read the matching 16-byte license.";
		fs::create_path(dir);
		path = dir + item.id + ".rap";
		if (fs::exists(path)) return "A different license is already present. No files were replaced.";
		return {};
	}

	std::string save_license(const std::string& path, const std::string& bytes)
	{
		if (path.empty()) return {};
		fs::file out(path, fs::write_new);
		if (!out) return "Could not create the license. Check storage and import the .rap separately.";
		if (uwp_storage::write_all(out, bytes.data(), bytes.size())) return {};
		out.close();
		fs::remove_file(path);
		return "Could not save the license. Import the .rap separately.";
	}

	// The patch map belongs to the UI thread. Capture the decision before
	// starting an exclusive job, outside g_data_mutex. Never read it in an
	// installer thread. Recheck the drive after each download as well.
	uwp_update_guard::review update_risk(const library& data)
	{
		const auto file = uwp_update_guard::check(data.hdd, data.id);
		if (file == uwp_update_guard::executable::unreadable) return {file, false};
		return {file, uwp_update_guard::has_patch(uwp_patches::list(data.id, data.version).rows)};
	}

	bool allow_update(const library& data, uwp_update_guard::review permission)
	{
		if (data.hdd != rpcs3::utils::get_hdd0_dir() || effective_app_version(data.id, data.version) != data.version) return false;
		const auto now = update_risk(data);
		return permission.permits(now.file) && (!now.patched || permission.patched);
	}

	using update_package = uwp_title_updates::package;
	struct collection_review
	{
		uwp_addon::collection::assessment report;
		staged_game stage;
	};
	std::string install(addon_job& job, const library& data, const pack* item, const update_package* update, const std::string& label,
		std::shared_ptr<collection_review>* pending = nullptr, const collection_review* approved = nullptr,
		uwp_update_guard::review permission = {})
	{
		if (data.hdd != rpcs3::utils::get_hdd0_dir() || data.hdd.empty()) return "PS3 storage changed. Open this game again.";
		fs::device_stat space{};
		if (!fs::statfs(data.hdd, space)) return "Reconnect the PS3 installation drive.";
		staged_game stage;
		std::string path = item ? item->path : std::string{};
		if (approved && !approved->stage.path.empty()) path = approved->stage.path;
		if (path.empty())
		{
			auto progress = std::make_shared<games_net::progress>();
			job.step("Downloading " + label, progress);
			path = fs::generate_neighboring_path(data.hdd + "nexia", 0);
			fs::file out(path, fs::write_new);
			if (!out) return "Cannot create a temporary package on your PS3 drive.";
			stage.path = path;
			const auto sink = [&](const char* bytes, std::size_t size) { return uwp_storage::write_all(out, bytes, size); };
			games_net::format type{};
			const bool catalog = item && item->direct();
			auto error = update ? uwp_title_updates::download(*update, *progress, space.avail_free, sink) :
				catalog ? uwp_addon::download(*item->remote, *progress, space.avail_free, sink) :
					games_net::download(item->url, *progress, space.avail_free, sink, type);
			out.close();
			if (!error.empty()) return error;
			if (!update && !catalog && type != games_net::format::pkg) return "Game Share did not send a PS3 package.";
		}

		job.step("Verifying " + label);
		fs::stat_t file{};
		if (!fs::get_stat(path, file) || file.is_directory || file.is_symlink || !fs::statfs(data.hdd, space) ||
			space.avail_free < (64u << 20) || file.size > space.avail_free - (64u << 20))
			return "Check the package and free space on your PS3 drive.";
		std::deque<package_reader> readers;
		auto& reader = readers.emplace_back(path);
		if (!reader.is_valid()) return "RPCS3 could not open this PS3 package.";
		std::string license_path, license_bytes;
		if (update)
		{
			const auto& sfo = reader.get_psf();
			const auto current = effective_app_version(data.id, data.version);
			const auto& meta = reader.get_metadata();
			const auto& header = reader.get_header();
			const auto category = psf::get_string(sfo, "CATEGORY");
			const bool disc_patch = category == "GD" && meta.content_type == PKG_CONTENT_TYPE_GAME_DATA;
			bool digital_patch = false;
			if (category == "HG" && meta.content_type == PKG_CONTENT_TYPE_GAME_EXEC && (meta.package_type & PKG_FLAG_PATCH))
			{
				const auto original = psf::load_object(data.hdd + "game/" + data.id + "/PARAM.SFO");
				const auto target = psf::get_string(sfo, "TARGET_APP_VER");
				digital_patch = psf::get_string(original, "CATEGORY") == "HG" &&
					psf::get_string(original, "TITLE_ID") == data.id && (target.empty() ||
						uwp_title_updates::version_number(target) == uwp_title_updates::version_number(current));
			}
			if (update->title_id != data.id || update->size != file.size || (!disc_patch && !digital_patch) ||
				std::string_view(header.title_id + 7, 9) != data.id || (!meta.install_dir.empty() && meta.install_dir != data.id) ||
				psf::get_string(sfo, "TITLE_ID") != data.id ||
				uwp_title_updates::version_number(psf::get_string(sfo, "APP_VER")) != uwp_title_updates::version_number(update->version) ||
				!uwp_title_updates::version_number(current) || uwp_title_updates::version_number(current) >= uwp_title_updates::version_number(update->version))
				return "The ID or version does not match this game. Check for updates again.";
		}
		else
		{
			if (!uwp_addon::compatible(data.id, item->id) || !matches_dlc(reader, item->id))
				return "This is not a matching add-on. Check the region and package type.";
			if (item->direct())
			{
				const auto& dest = reader.get_metadata().install_dir;
				const auto serial = item->id.substr(7, 9);
				if (file.size != item->remote->size || (!dest.empty() && dest != serial && dest != serial + "DLC0"))
					return "Add-on package has an unexpected installation directory or size.";
			}
			// Apply the same payload checks to the catalog, Game Share and USB.
			{
				auto report = uwp_addon::collection::check(reader, data.hdd, true);
				if (!report.error.empty()) return report.error;
				if (approved && approved->report != report) return "The DLC collection changed. Review it again.";
				if (report.multiple() && !approved)
				{
					if (!pending) return "Review this DLC collection separately.";
					*pending = std::make_shared<collection_review>();
					(*pending)->report = std::move(report);
					(*pending)->stage.path.swap(stage.path);
					return {};
				}
			}
			// As with a manually selected PKG, extraction does not create an
			// entitlement. Let RPCS3 check the EDAT at use. If a matching user
			// file was selected, validate it before starting the extraction.
			if (!approved)
			{
				if (auto error = prepare_license(*item, false, license_path, license_bytes); !error.empty()) return error;
			}
		}
		if (update && (data.hdd != rpcs3::utils::get_hdd0_dir() ||
			!permission.permits(uwp_update_guard::check(data.hdd, data.id))))
			return "Game files changed or became unreadable. Review the update again in DLC & Updates.";
		job.step("Installing " + label);
		package_install_result result{};
		std::deque<std::string> bootables;
		named_thread worker("PKG Installer", [&] { result = package_reader::extract_data(readers, bootables, false); });
		worker();
		if (result.error == package_install_result::error_type::app_version)
			return "This package needs another game version. Check for game updates first.";
		if (result.error != package_install_result::error_type::no_error)
			return "Installation failed. Check free space and the package before retrying.";
		if (update && uwp_title_updates::version_number(effective_app_version(data.id, data.version)) != uwp_title_updates::version_number(update->version))
			return "Could not confirm the installed game version. Reopen this game and check again.";
		if (auto error = save_license(license_path, license_bytes); !error.empty()) return "Package installed. " + error;
		return {};
	}

	void install_selection(view data, std::vector<std::size_t> chosen, std::vector<update_package> updates = {},
		uwp_title_updates::source origin = uwp_title_updates::source::live, std::shared_ptr<const collection_review> approved = {},
		uwp_update_guard::review permission = {})
	{
		if (!updates.empty())
		{
			if (!allow_update(*data, permission))
			{
				show_modal("Update held", "Game files or patches changed. Reopen DLC & Updates and check again.");
				return;
			}
			std::lock_guard lock(g_data_mutex);
			handled.insert(data->id);
		}
		run(data->id, "Preparing packages", [data, chosen = std::move(chosen), updates = std::move(updates), origin, approved, permission](addon_job& job)
		{
			const auto count = chosen.size() + updates.size();
			std::size_t done = 0;
			std::string error;
			std::shared_ptr<collection_review> pending;
			for (; done < count; ++done)
			{
				const auto* item = updates.empty() ? &data->packs[chosen[done]] : nullptr;
				const auto* update = item ? nullptr : &updates[done];
				const auto label = std::to_string(done + 1) + "/" + std::to_string(count) + "  " +
					(item ? item->name : "PS3 update " + update->version);
				error = install(job, *data, item, update, label, &pending, done == 0 ? approved.get() : nullptr, permission);
				if (pending) break;
				if (!error.empty())
				{
					error = label + "\n" + error;
					break;
				}
			}
			const auto version = effective_app_version(data->id, data->version);
			if (!updates.empty() && !version.empty())
			{
				auto remaining = std::make_shared<update_result>();
				remaining->latest = updates.back().version;
				remaining->origin = origin;
				for (const auto& p : updates)
					if (uwp_title_updates::version_number(p.version) > uwp_title_updates::version_number(version)) remaining->packages.push_back(p);
				publish(data->id, version, remaining);
			}
			std::vector<std::size_t> rest;
			if (pending) rest.assign(chosen.begin() + done, chosen.end());
			return [data, version, done, count, error, pending, rest = std::move(rest)]
			{
				if (pending)
				{
					const auto prefix = done ? std::to_string(done) + " packages already installed.\n" : std::string{};
					if (done) rescan();
					show_modal("Install DLC collection?", prefix + data->packs[rest.front()].name + "\n" +
						pending->report.summary() + "\n\nExisting DLC will be kept. Licenses are not imported with collections. "
						"Some items may stay locked. A failed install can leave partial files.", "Install collection",
						[data, rest, pending] { install_selection(data, rest, {}, uwp_title_updates::source::live, pending); });
					return;
				}
				g_game_settings->app_version = version;
				g_game_settings->patches_listed = false;
				++g_game_settings_serial;
				rescan();
				load(data->id, version, std::to_string(done) + " of " + std::to_string(count) + " packages installed." +
					(error.empty() ? "\nStart the game to use the changes." : "\n" + error));
			};
		});
	}

	void review_updates(view data, std::shared_ptr<const update_result> result)
	{
		if (!result->error.empty())
		{
			show_modal("Could not check updates", result->error);
			return;
		}
		if (result->packages.empty())
		{
			show_modal("PS3 game updates", data->id + "  ·  " + data->version + "\n" +
				(result->latest.empty() ? "No update is listed for this edition." :
					result->origin == uwp_title_updates::source::live ? "This version is up to date." :
						"No newer update is in the backup list. Retry the live check later."));
			return;
		}
		u64 bytes = 0;
		for (const auto& p : result->packages) bytes += p.size;
		const auto risk = update_risk(*data);
		if (risk.file == uwp_update_guard::executable::unreadable)
		{
			show_modal("Update held", risk.warning());
			return;
		}
		show_modal("Update to " + result->latest + "?", data->id + "  ·  Currently " + data->version + "\n" +
			std::to_string(result->packages.size()) + " PlayStation package(s), " + std::to_string((bytes + 1048575) >> 20) +
			" MB. " + (result->origin == uwp_title_updates::source::live ? "" : "Using a backup list. ") +
			"Completed updates are kept. The next launch may need to compile new modules." +
			(risk.held() ? "\n\n" + risk.warning() : ""),
			risk.held() ? "Update anyway" : "Download and install",
			[data, result, risk] { install_selection(data, {}, result->packages, result->origin, {}, risk); });
		g_ui->dialog->cancel_first = risk.held();
	}

	std::shared_ptr<const update_result> available(view data)
	{
		if (auto result = cached(data->id, data->version); result && result->error.empty()) return result;
		if (!uwp_title_updates::snapshot_xml(data->id).empty() && uwp_title_updates::version_number(data->version))
			return std::make_shared<update_result>(uwp_title_updates::bundled(data->id, data->version));
		return cached(data->id, data->version);
	}

	void check_updates_for(view data, bool force = false)
	{
		if (auto result = available(data); !force && result && result->error.empty() && !result->packages.empty())
		{
			review_updates(data, result);
			return;
		}
		run(data->id, "Checking PlayStation for updates", [data](addon_job&)
		{
			auto result = std::make_shared<update_result>(uwp_title_updates::check(data->id, data->version));
			publish(data->id, data->version, result);
			return [data, result] { home(data); review_updates(data, result); };
		});
	}

	void confirm_packs(view data, std::vector<std::size_t> chosen)
	{
		if (chosen.empty()) return;
		const std::string names = chosen.size() == 1 ? data->packs[chosen.front()].name : std::to_string(chosen.size()) + " ready add-ons";
		const auto& item = data->packs[chosen.front()];
		const std::string note = chosen.size() != 1 ? "Matching .rap files will be imported for Player 1. Installation stops at the first error." :
			item.licensed ? "Your installed license will be kept." :
			item.with_license() ? "Nexia will also import your matching .rap for Player 1." :
			"Package only. This add-on may stay locked in the game until a matching license is present.";
		const bool direct = chosen.size() == 1 && item.direct();
		const std::string transfer = direct ?
			"\nDownload from PlayStation using a community listing. Nexia checks the file before installing." : "";
		show_modal("Install DLC?", names + transfer + "\n\n" + note +
			(direct ? "" : "\nCollections require another review and do not import licenses."),
			direct ? "Download and install" : "Install", [data, chosen = std::move(chosen)] { install_selection(data, chosen); });
	}

	void details(view data, std::size_t index, action back)
	{
		const auto& p = data->packs[index];
		std::string text = p.type + "  ·  " + p.status() + "\n" + p.id;
		if (!p.hint.empty()) text += "\nReleased with standard edition update " + p.hint + ". Other editions may differ.";
		if (p.licensed) text += "\nMatching license file found for Player 1.";
		else if (!p.license.empty() || !p.license_url.empty()) text += "\nMatching license available to import.";
		std::vector<menu_item> rows;
		if (p.installed && p.installed->manageable)
		{
			const bool enable = p.installed->disabled;
			const std::string label = enable ? "Enable" : "Disable";
			rows.push_back({label, "Reversible for this single-file add-on", [data, index, enable, label]
			{
				show_modal(label + " add-on?", data->packs[index].name + "\n\nThis renames its data file for all profiles. You can reverse it here.", label,
					[data, index, enable]
					{
						run(data->id, "Changing add-on", [data, index, enable](addon_job&)
						{
							const bool ok = data->hdd == rpcs3::utils::get_hdd0_dir() &&
								uwp_addon::set_enabled(data->hdd, data->id, *data->packs[index].installed, enable);
							return [data, ok] { load(data->id, data->version, ok ? "Add-on changed." : "The file is unavailable or changed. Refresh and try again."); };
						});
					});
			}});
		}
		else if (p.installed) text += "\nThis installation cannot be safely switched off as a single file.";
		else if (p.included) text += "\nIncluded with the US Special Edition. No separate download needed.";
		else if (p.direct())
		{
			const auto kib = std::to_string((p.remote->size + 1023) / 1024) + " KB";
			rows.push_back({"Download and install", "PlayStation  ·  " + kib +
				(p.with_license() ? "  ·  License file found" : "  ·  Package only"),
				[data, index] { confirm_packs(data, {index}); }});
		}
		else if (p.ready() || !p.path.empty() || !p.url.empty())
		{
			rows.push_back({"Install add-on", p.path.empty() ? "Verify and install from Game Share" : basename_of(p.path),
				[data, index] { confirm_packs(data, {index}); }});
		}
		else text += "\nProvide your own matching package and any required license on USB or in Game Share. The catalog does not grant access.";
		if (!p.included && !p.with_license()) text += "\nSome packs need a separate license before they appear in the game.";
		if (p.installed && !p.licensed && (!p.license.empty() || !p.license_url.empty()))
		{
			rows.push_back({"Import matching license", "For the selected Player 1 profile", [data, index]
			{
				show_modal("Import license?", data->packs[index].name, "Import", [data, index]
				{
					run(data->id, "Importing license", [data, index](addon_job&)
					{
						std::string path, bytes;
						auto error = prepare_license(data->packs[index], true, path, bytes);
						if (error.empty()) error = save_license(path, bytes);
						return [data, error] { load(data->id, data->version, error.empty() ? "License file present." : error); };
					});
				});
			}});
		}
		rows.push_back({"Back to list", {}, back});
		page(p.name, text, std::move(rows), back);
	}

	std::string fold(std::string s)
	{
		for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
		return s;
	}

	enum class filter { all, ready, installed, included, online };

	void browse(view data, filter which, std::string query, std::size_t offset);
	menu_item search_row(view data, std::string initial = {})
	{
		return {"Search DLC", initial.empty() ? "Search all pages by name, type or content ID" : "Change or clear “" + initial + "”", [data, initial]
		{
			ask_text(text_entry::kind::search, "Find DLC", "Search all add-ons. Leave blank to show everything.", initial,
				[data](std::string query) { browse(data, filter::all, std::move(query), 0); }, true);
		}};
	}

	void browse(view data, filter which, std::string query = {}, std::size_t offset = 0)
	{
		constexpr std::size_t per_page = 12;
		std::vector<std::size_t> matches;
		const auto needle = fold(query);
		for (std::size_t i = 0; i < data->packs.size(); ++i)
		{
			const auto& p = data->packs[i];
			if ((which == filter::ready && !p.ready()) || (which == filter::installed && !p.installed) ||
				(which == filter::included && !p.included) || (which == filter::online && !p.direct())) continue;
			if (needle.empty() || fold(p.name + " " + p.type + " " + p.id).find(needle) != std::string::npos)
				matches.push_back(i);
		}
		const auto again = [data, which, query, offset] { browse(data, which, query, offset); };
		std::vector<menu_item> rows;
		rows.push_back(search_row(data, query));
		const auto end = std::min(offset + per_page, matches.size());
		if (offset) rows.push_back({"Previous page", {}, [data, which, query, offset] { browse(data, which, query, offset - per_page); }});
		for (auto i = offset; i < end; ++i)
		{
			const auto index = matches[i];
			const auto& p = data->packs[index];
			rows.push_back({p.name, p.status() + "  ·  " + p.type, [data, index, again] { details(data, index, again); }});
		}
		if (end < matches.size()) rows.push_back({"Next page", data->packs[matches[end]].name, [data, which, query, end] { browse(data, which, query, end); }});
		if (which == filter::ready && matches.size() > 1)
			rows.push_back({"Install all ready add-ons", std::to_string(matches.size()) + " across all pages", [data, matches] { confirm_packs(data, matches); }});
		rows.push_back({"Back to DLC & Updates", {}, [data] { home(data); }});
		std::string summary = matches.empty() ? "No matching add-ons" :
			std::to_string(offset + 1) + "–" + std::to_string(end) + " of " + std::to_string(matches.size());
		if (!query.empty()) summary += "  ·  " + query;
		page("Add-ons  ·  " + summary, data->id + "  ·  Select an add-on to review the download and license status.", std::move(rows), [data] { home(data); });
	}

	void connect_share(view data)
	{
		ask_text(text_entry::kind::game_url, "Nexia Game Share", "Enter the folder address shown on your computer. Share only your own files.",
			g_library_address, [data](std::string address)
			{
				if (!games_net::validate_source(address, true))
				{
					show_modal("Check folder address", "Use the folder link from Nexia Game Share.");
					return;
				}
				run(data->id, "Reading Game Share", [data, address](addon_job& job)
				{
					auto progress = std::make_shared<games_net::progress>();
					job.step("Reading Game Share", progress);
					auto entries = std::make_shared<std::vector<games_net::entry>>();
					auto error = games_net::browse(address, *progress, *entries);
					return [data, address, entries, error]
					{
						if (!error.empty()) { show_modal("Game Share", error); return; }
						g_library_items = entries;
						g_library_address = address;
						load(data->id, data->version);
					};
				});
			});
	}

	// Only official level-kit entries. User-supplied packages, titles already
	// installed and items included with an edition are never in the batch.
	void level_kits(view data)
	{
		std::vector<std::size_t> picks;
		std::vector<menu_item> rows;
		u64 bytes = 0;
		std::size_t missing = 0;
		for (std::size_t i = 0; i < data->packs.size(); ++i)
		{
			const auto& p = data->packs[i];
			if (p.type != "Level kit" || !p.remote) continue;
			rows.push_back({p.name, p.status(), [data, i] { details(data, i, [data] { level_kits(data); }); }});
			if (!p.direct()) continue;
			picks.push_back(i);
			bytes += p.remote->size;
			if (!p.with_license()) ++missing;
		}
		if (!picks.empty())
		{
			const auto label = "Download " + std::to_string(picks.size()) + " remaining from PlayStation";
			const auto size = std::to_string((bytes + 1023) / 1024) + " KB";
			rows.insert(rows.begin(), menu_item{label, size + "  ·  Review before installing", [data, picks, missing, label, size]
			{
				const auto note = missing ? std::to_string(missing) + " without a matching license file. Protected kits may stay locked." :
					"Matching license files found. In-game access can still vary.";
				show_modal("Install level kits?", label + " (" + size + "). " + note +
					"\n\nMatching personal licenses will be imported for Player 1. Stops on the first error. Completed kits are kept.",
					"Download and install", [data, picks] { install_selection(data, picks); });
			}});
		}
		rows.push_back({"Back to DLC & Updates", {}, [data] { home(data); }});
		page("Official level kits", "Select one kit or review the remaining PlayStation downloads. Local packages are separate.",
			std::move(rows), [data] { home(data); });
	}

	void home(view data)
	{
		std::size_t ready = 0, installed = 0, included = 0, online = 0;
		for (const auto& p : data->packs)
		{
			ready += p.ready();
			online += p.direct();
			installed += p.installed.has_value();
			included += p.included;
		}
		std::vector<menu_item> rows;
		std::string label = "Check for game updates";
		std::string detail = "Review official updates before installing";
		bool review = false;
		if (const auto result = available(data))
		{
			if (!result->error.empty()) detail = "Startup check unavailable  ·  Select to retry";
			else if (!result->packages.empty())
			{
				review = true;
				label = "Review update " + result->latest;
				detail = update_risk(*data).held() ? "Automatic install held  ·  Select to review" : std::to_string(result->packages.size()) + " PS3 package(s) available" +
					(result->origin == uwp_title_updates::source::live ? "" : "  ·  Backup list");
			}
			else detail = result->latest.empty() ? "No update listed for this edition" :
				result->origin == uwp_title_updates::source::live ? "Up to date  ·  Select to check again" : "No newer version in the backup list";
		}
		rows.push_back({label, detail, [data] { check_updates_for(data); }});
		if (review) rows.push_back({"Check for game updates", "Refresh from PlayStation now", [data] { check_updates_for(data, true); }});
		rows.push_back({"Automatic game updates", paused ? "Paused  ·  Review settings" :
			automatic_enabled(data->id) ? "On  ·  Updates at startup" : "Off  ·  Manual checks available", [data] { update_preferences(data); }});
		if (!data->packs.empty()) rows.push_back(search_row(data));
		if (std::any_of(data->packs.begin(), data->packs.end(), [](const pack& p) { return p.remote && p.type == "Level kit"; }))
			rows.push_back({"Official level kits", "Review individual kits or download the remaining kits together", [data] { level_kits(data); }});
		if (online) rows.push_back({"Download DLC  ·  " + std::to_string(online), "Browse PlayStation packages", [data] { browse(data, filter::online); }});
		if (ready) rows.push_back({"Ready to install  ·  " + std::to_string(ready), "Review matching packages", [data] { browse(data, filter::ready); }});
		if (installed) rows.push_back({"Installed  ·  " + std::to_string(installed), "Detected add-on files, including disabled items", [data] { browse(data, filter::installed); }});
		if (included) rows.push_back({"Included on disc  ·  " + std::to_string(included), "Special Edition packs and individual items", [data] { browse(data, filter::included); }});
		if (!data->packs.empty())
		{
			rows.push_back({"All add-ons  ·  " + std::to_string(data->packs.size()), "A to Z  ·  Includes catalog listings", [data] { browse(data, filter::all); }});
		}
		rows.push_back({g_library_items ? "Refresh or change Game Share" : "Connect Game Share", "Match your shared packages to this game", [data] { connect_share(data); }});
		rows.push_back({"Find my DLC", "USB, local packages and matching licenses", []
		{
			show_modal("Find my DLC", "Use Download DLC or Search DLC to install from the catalog. A package may still need a license to work. Nexia automatically matches personal .rap files from exdata on USB or Nexia Game Share. Press Y on Games after connecting a drive.");
		}});
		page("DLC & Updates", data->id + "  ·  Game version " + (data->version.empty() ? "unknown" : data->version) +
			"\nNexia checks for PS3 updates at startup. Community patches are in Patches.", std::move(rows));
	}
}
