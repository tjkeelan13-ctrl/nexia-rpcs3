// UI entry points for the startup queue and the last check before boot.
// All work is serialized with downloads, firmware and manual installation.
// No installation starts while a game is running or a dialog is open.
namespace addons
{
	std::string off_path(const std::string& id)
	{
		return g_host.local_dir + "rpcs3/game-updates-off-" + (id.empty() ? "all" : id) + ".txt";
	}

	bool automatic_enabled(const std::string& id)
	{
		return uwp_title_updates::valid_id(id) && !fs::is_file(off_path({})) && !fs::is_file(off_path(id));
	}

	void update_preferences(view data)
	{
		std::vector<menu_item> rows;
		if (paused)
			rows.push_back({"Resume automatic updates", "Continue checking the rest of your library", [data] { paused = false; home(data); }});
		const auto option = [&](std::string id, const std::string& label)
		{
			const auto path = off_path(id);
			const bool off = fs::is_file(path);
			rows.push_back({label, off ? "Off  ·  Select to turn on" : "On  ·  Select to turn off", [data, path, off]
			{
				const bool saved = off ? fs::remove_file(path) : fs::write_file(path, fs::rewrite, std::string{"1"});
				if (!saved) { show_modal("Could not save preference", "Check the app's storage and retry."); return; }
				update_preferences(data);
			}});
		};
		option({}, "Update library at startup");
		if (uwp_title_updates::valid_id(data->id)) option(data->id, "Include this game");
		rows.push_back({"Back to DLC & Updates", {}, [data] { home(data); }});
		page("Automatic game updates", "Nexia installs available PS3 updates one game at a time. If an update remains at launch, you can play first. Both switches must be on. Manual checks always work.", std::move(rows), [data] { home(data); });
	}

	void start_chain(game_entry game, std::shared_ptr<const update_result> result, bool play_after)
	{
		if (g_in_game || g_installing || g_rpcn_busy || !Emu.IsStopped(true) || !g_host.no_storage.empty() ||
			!result || result->packages.empty() || !result->error.empty()) return;
		auto data = std::make_shared<library>();
		data->id = game.title_id;
		data->version = effective_app_version(game.title_id, game.version);
		data->hdd = rpcs3::utils::get_hdd0_dir();
		if (data->hdd.empty() || g_installing.exchange(true)) return;
		g_addon_job = std::make_shared<addon_job>();
		g_addon_job->automatic = true;
		g_addon_job->step("Updating " + game.title);
		std::thread([data, game, result, play_after, job = g_addon_job]
		{
			std::string error;
			std::size_t done = 0;
			for (const auto& p : result->packages)
			{
				if (job->stop.load()) break;
				const auto current = effective_app_version(data->id, data->version);
				if (uwp_title_updates::version_number(p.version) <= uwp_title_updates::version_number(current)) continue;
				const auto label = game.title + "  ·  " + p.version + "  ·  " + std::to_string(done + 1) + "/" + std::to_string(result->packages.size());
				error = install(*job, *data, nullptr, &p, label);
				if (!error.empty()) break;
				++done;
			}
			const auto version = effective_app_version(data->id, data->version);
			auto remaining = std::make_shared<update_result>(*result);
			std::erase_if(remaining->packages, [&](const update_package& p)
			{
				return uwp_title_updates::version_number(p.version) <= uwp_title_updates::version_number(version);
			});
			publish(data->id, version, remaining);
			post_ui([game, version, done, error, play_after, job]
			{
				const bool stopped = job->stop.load();
				g_addon_job.reset();
				g_installing = false;
				if (stopped) paused = true;
				if (done) rescan();
				if (!error.empty() && !stopped)
				{
					set_status(game.title + "  ·  Update stopped  ·  Retry in DLC & Updates", col_warn);
					const auto message = game.title + "  ·  Version " + version + "\n" + error +
						"\n\nCompleted updates are kept. Use Menu > DLC & Updates to retry.";
					if (play_after) show_modal("Update stopped", message, "Play installed version", [game] { start_game_entry(game, true); });
					else show_modal("Automatic update stopped", message);
					return;
				}
				if (stopped) set_status("Automatic updates paused for this session", col_warn);
				else set_status(game.title + "  ·  Updated to " + version, col_ok);
				if (play_after) start_game_entry(game, true);
			});
		}).detach();
	}

	void run_queued_update()
	{
		if (paused || g_installing || g_in_game || !g_host.no_storage.empty()) return;
		game_entry game;
		std::shared_ptr<const update_result> result;
		{
			std::lock_guard lock(g_data_mutex);
			if (ready_updates.empty() || g_pending_modal || g_scanning) return;
			const auto key = std::move(ready_updates.front());
			ready_updates.pop_front();
			const auto state = checks.find(key);
			if (state == checks.end()) return;
			result = state->second.result;
			const auto found = std::find_if(g_games.begin(), g_games.end(), [&](const game_entry& item)
			{
				return item.title_id == key.first && item.version == key.second;
			});
			if (found == g_games.end() || !handled.insert(key.first).second) return;
			game = *found;
		}
		if (!automatic_enabled(game.title_id) || !result || !result->error.empty() || result->packages.empty()) return;
		start_chain(game, result, false);
	}
}

bool offer_pending_update(const game_entry& game)
{
	if (!g_host.no_storage.empty() || !addons::automatic_enabled(game.title_id) ||
		!uwp_title_updates::version_number(game.version) || !firmware_installed()) return false;
	const auto version = effective_app_version(game.title_id, game.version);
	auto data = std::make_shared<addons::library>();
	data->id = game.title_id;
	data->version = version;
	const auto result = addons::available(data);
	if (!result || !result->error.empty() || result->packages.empty()) return false;
	u64 total = 0;
	for (const auto& p : result->packages) total += p.size;
	// Never start a background update behind a player's choice to play first.
	{
		std::lock_guard lock(g_data_mutex);
		addons::handled.insert(game.title_id);
		std::erase_if(addons::ready_updates, [&](const auto& key) { return key.first == game.title_id; });
	}
	g_ui->dialog = std::make_unique<modal>(modal{"Update before playing?",
		game.title + "  ·  " + version + " to " + result->latest + "\n" +
		std::to_string(result->packages.size()) + " package(s), " + std::to_string((total + 999999) / 1000000) +
		" MB. Version-specific patches may change.",
		"Update and play", [game, result] { addons::start_chain(game, result, true); },
		"Play installed version", [game] { start_game_entry(game, true); }});
	g_ui->dirty = true;
	return true;
}
