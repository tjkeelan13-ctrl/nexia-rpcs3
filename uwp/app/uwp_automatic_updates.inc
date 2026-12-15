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
		option("background", "Run startup updates in background");
		if (uwp_title_updates::valid_id(data->id)) option(data->id, "Include this game");
		rows.push_back({"Back to DLC & Updates", {}, [data] { home(data); }});
		page("Automatic game updates", "Browse Nexia while updating. Y shows progress. Select a game to pause safely and play. Patched games wait for your review. Keep Nexia open.", std::move(rows), [data] { home(data); });
	}

	void start_chain(game_entry game, std::shared_ptr<const update_result> result, bool play_after,
		uwp_update_guard::review permission = {}, std::string reviewed_version = {})
	{
		if (g_in_game || g_installing || g_rpcn_busy || !Emu.IsStopped(true) || !g_host.no_storage.empty() ||
			!result || result->packages.empty() || !result->error.empty()) return;
		auto data = std::make_shared<library>();
		data->id = game.title_id;
		data->version = effective_app_version(game.title_id, game.version);
		data->hdd = rpcs3::utils::get_hdd0_dir();
		// Automatic checks still populate the library. A protected title holds
		// only its own install, without interrupting the rest of the queue.
		if ((play_after && data->version != reviewed_version) || !allow_update(*data, permission))
		{
			if (play_after) show_modal("Update held", "Game files or patches changed. Review the update in DLC & Updates.",
				"Play installed version", [game] { start_game_entry(game, true); });
			else set_status(game.title + "  ·  Update held  ·  Review in DLC & Updates", col_warn);
			return;
		}
		if (g_installing.exchange(true)) return;
		g_addon_job = std::make_shared<addon_job>();
		g_addon_job->automatic = true;
		g_addon_job->startup = !play_after;
		g_addon_job->updating_id = game.title_id;
		g_addon_job->background = !play_after && g_xaml_ui && !fs::is_file(off_path("background"));
		g_addon_job->step("Updating " + game.title);
		std::thread([data, game, result, play_after, permission, job = g_addon_job]
		{
			std::string error;
			std::size_t done = 0;
			for (const auto& p : result->packages)
			{
				if (job->stop.load()) break;
				const auto current = effective_app_version(data->id, data->version);
				if (uwp_title_updates::version_number(p.version) <= uwp_title_updates::version_number(current)) continue;
				const auto label = game.title + "  ·  " + p.version + "  ·  " + std::to_string(done + 1) + "/" + std::to_string(result->packages.size());
				error = install(*job, *data, nullptr, &p, label, nullptr, nullptr, permission);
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
			post_ui([game, version, done, error, play_after, job, remaining]
			{
				if (g_addon_job != job) return;
				const bool stopped = job->stop.load();
				const bool cancelled = stopped && error == "Download cancelled.";
				job->failed = !error.empty() && !cancelled;
				g_addon_job.reset();
				g_installing = false;
				if (stopped && !job->play_when_safe) paused = true;
				if (stopped && !job->failed && !remaining->packages.empty())
				{
					// A play request pauses only until the game exits. A manual
					// stop keeps this entry pending until Resume is selected.
					std::lock_guard lock(g_data_mutex);
					handled.erase(game.title_id);
					std::erase_if(ready_updates, [&](const auto& key) { return key.first == game.title_id; });
					const version_key key{game.title_id, game.version};
					checks[key] = {version, remaining};
					ready_updates.push_back(key);
				}
				if (done) rescan();
				if (job->failed)
				{
					set_status(game.title + "  ·  Update stopped  ·  Retry in DLC & Updates", col_warn);
					const auto message = game.title + "  ·  Version " + version + "\n" + error +
						"\n\nCompleted updates are kept. Use Menu > DLC & Updates to retry.";
					if (play_after) show_modal("Update stopped", message, "Play installed version", [game] { start_game_entry(game, true); });
					else if (!job->background) show_modal("Automatic update stopped", message);
					else ui_log.warning("UI: background game update stopped for %s at %s", game.title_id, version);
					return;
				}
				if (job->play_when_safe)
				{
					// A completed extraction is durable. Partial downloads are
					// discarded by staged_game before we release the job.
					const auto& next = *job->play_when_safe;
					start_game_entry(next, next.title_id == job->updating_id);
					return;
				}
				if (stopped) set_status("Automatic updates paused for this session", col_warn);
				else set_status(game.title + "  ·  Updated to " + version, col_ok);
				if (play_after && !stopped) start_game_entry(game, true);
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

void offer_pause_for_play(const game_entry& game)
{
	const auto job = g_addon_job;
	if (!job || !job->startup || !job->background || job->stop.load() || g_in_game || g_ui->dialog) return;
	g_ui->dialog = std::make_unique<modal>(modal{"Pause updates to play?",
		game.title + "\n\nA download restarts from the current package. An installation finishes safely first. Updates resume when you return to Nexia.",
		"Pause and play", [job, game]
		{
			if (g_in_game || g_rpcn_busy || !g_host.no_storage.empty() || !Emu.IsStopped(true)) return;
			if (job->failed)
			{
				show_modal("Update stopped", "Check the game and storage before starting it again.");
				return;
			}
			if (!g_installing && !g_addon_job)
			{
				// The last package completed while the question was displayed.
				start_game_entry(game, game.title_id == job->updating_id);
				return;
			}
			if (job != g_addon_job || !job->background || job->stop.load()) return;
			job->play_when_safe = game;
			job->background = false;
			std::lock_guard lock(job->mutex);
			job->stop = true;
			if (job->transfer) job->transfer->cancel();
		}, "Keep updating", {}});
	g_ui->dirty = true;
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
	data->hdd = rpcs3::utils::get_hdd0_dir();
	const auto risk = addons::update_risk(*data);
	if (risk.file == uwp_update_guard::executable::unreadable)
	{
		set_status("Update held  ·  Check the game drive in DLC & Updates", col_warn);
		return false;
	}
	g_ui->dialog = std::make_unique<modal>(modal{"Update before playing?",
		game.title + "  ·  " + version + " to " + result->latest + "\n" +
		std::to_string(result->packages.size()) + " package(s), " + std::to_string((total + 999999) / 1000000) +
		" MB." + (risk.held() ? "\n\n" + risk.warning() : " The next launch may need to compile new modules."),
		risk.held() ? "Update anyway" : "Update and play",
		[game, result, risk, version] { addons::start_chain(game, result, true, risk, version); },
		"Play installed version", [game] { start_game_entry(game, true); }, false, risk.held()});
	g_ui->dirty = true;
	return true;
}
