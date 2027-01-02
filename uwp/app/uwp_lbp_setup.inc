// Xbox can prepare the mounted drive for the supported upstream application.
// No Xbox code modifies the game executable or submits a Beacon login.
void lbp_drive_steps(const std::string& hdd)
{
	if (uwp_lbp::refresher::destination(hdd).empty())
	{
		show_modal("Patch with Refresher on Windows",
			"Active PS3 folder\n" + hdd + "\n\n"
			"Use Download Refresher to get the Windows tool on your PC. Update the game, quit Nexia and back up this folder. "
			"Choose Patch LBP1/2/3 for RPCS3 and select a working copy of dev_hdd0 on your PC.");
		return;
	}
	show_modal("Patch with Refresher on Windows",
		"1. Update the game, back up its data and fully quit Nexia before moving the USB drive.\n"
		"2. On your PC extract the Refresher ZIP from RPCS3. Run Refresher and choose Patch LBP1/2/3 for RPCS3.\n"
		"3. Select " + hdd + " (drive letter may change). Choose your game and server. You can switch servers in Nexia later.\n"
		"4. Reconnect the drive to Xbox. Choose Check this game’s patch here.");
}

bool lbp_drive_active(const std::string& hdd, const std::string& id)
{
	return g_game_settings && !g_in_game && !g_installing && !g_rpcn_busy &&
		g_host.no_storage.empty() && Emu.IsStopped(true) &&
		g_game_settings->title_id == id && uwp_lbp::supported(id, g_game_settings->title) &&
		!hdd.empty() && hdd == rpcs3::utils::get_hdd0_dir();
}

void prepare_lbp_drive(const std::string& hdd, const std::string& id)
{
	if (!lbp_drive_active(hdd, id)) return;
	const auto path = uwp_lbp::refresher::destination(hdd);
	if (path.empty())
	{
		lbp_drive_steps(hdd);
		return;
	}
	show_modal("Save Refresher to USB?", "Download the official Windows x64 portable ZIP (5.1 MB) from GitHub to\n" +
		path + "\n\nNexia verifies the file. You run Refresher on a PC to patch your game. No game or account files are uploaded.",
		"Save to USB", [hdd, id]
		{
			if (!lbp_drive_active(hdd, id)) return;
			run_rpcn_job("Preparing Refresher on USB...", [hdd, id]() -> std::function<void()>
			{
				const auto error = uwp_lbp::download_refresher(hdd);
				return [hdd, id, error]
				{
					if (!lbp_drive_active(hdd, id)) return;
					if (error.empty()) lbp_drive_steps(hdd);
					else show_modal("Refresher", error, "Show download QR", []
					{
						show_online_guide(uwp_lbp::guides[uwp_lbp::refresher_release]);
					});
				};
			});
		});
}

void check_lbp_patch(const std::string& hdd, const std::string& id)
{
	if (!lbp_drive_active(hdd, id)) return;
	run_rpcn_job("Checking this game’s Patchwork files...", [hdd, id]() -> std::function<void()>
	{
		const auto report = uwp_lbp::patchwork::inspect_game(hdd, id);
		const auto current = uwp_lbp::patchwork::inspect(hdd);
		return [hdd, id, report, current]
		{
			if (!lbp_drive_active(hdd, id)) return;
			open_lbp_online();
			show_modal("Patchwork  ·  " + id, report + "\n\n" + current.message +
				"\n\nThis checks the active game file and drive settings. Test the online connection in the game.");
		};
	});
}

void open_lbp_online()
{
	if (!g_game_settings || g_in_game || g_installing || !g_host.no_storage.empty()) return;
	const auto& gs = *g_game_settings;
	if (!uwp_lbp::supported(gs.title_id, gs.title)) return;
	const std::string hdd = rpcs3::utils::get_hdd0_dir();
	const auto current = uwp_lbp::patchwork::inspect(hdd);
	refresh_rpcn_account();
	auto menu = std::make_unique<list_menu>();
	menu->title = "LittleBigPlanet Online";
	const auto game = gs.title_id + "  ·  " + (gs.app_version.empty() ? "Unknown version" : gs.app_version);
	menu->header = [game, current]()
	{
		return game + (game_uses_rpcn() ? "  ·  RPCN selected" : game_is_offline() ? "  ·  Offline" : "  ·  Custom network settings") +
			"\n" + (current.editable ? "Game drive  ·  " + current.message : current.message);
	};
	menu->build = [id = gs.title_id, hdd, current]()
	{
		std::vector<menu_item> items;
		const auto add_guide = [&](unsigned index)
		{
			const auto guide = uwp_lbp::guides[index];
			items.push_back({guide.label, guide.detail, [guide] { show_online_guide(guide); }});
		};
		const auto add_check = [&]
		{
			items.push_back({"Check this game’s patch", "Inspect this title after running Refresher or installing a game update.",
				[hdd, id] { check_lbp_patch(hdd, id); }});
		};
		const auto add_prepare = [&]
		{
			if (!uwp_lbp::refresher::destination(hdd).empty())
				items.push_back({"Prepare Refresher on USB", "Get the Windows tool on your game drive. Finish patching on a PC.",
					[hdd, id] { prepare_lbp_drive(hdd, id); }});
			items.push_back({"How to patch on PC", "Set up Patchwork to choose Beacon, Bonsai (Refresh) or Infinite on Xbox.",
				[hdd] { lbp_drive_steps(hdd); }});
		};
		// Always offer both actions. Simulated PSN or a disconnected network
		// with RPCN selected is neither of these two complete configurations.
		items.push_back({game_uses_rpcn() ? "[x] Online via RPCN" : "[ ] Online via RPCN",
			"Connect this game only. Community play needs a patched game and accounts.",
			[id] { set_game_online(id, true); }});
		items.push_back({game_is_offline() ? "[x] Fully offline" : "[ ] Fully offline",
			"Disconnect Network and PSN for this game only. Keep your patch and account.",
			[id] { set_game_online(id, false); }});
		items.push_back({"DLC or EULA trouble?", "Try installed level packs offline or check your community connection.", []
		{
			show_modal("Installed DLC and online terms",
				"Choose Fully offline, then start the game. In LBP1 try LittleBigStore and My Content. "
				"If a pack is missing, check the game version, region and license. Some packs only add costumes.\n\n"
				"For Community or a server EULA, check this game’s patch, enable RPCN and sign in to the selected server. "
				"Approve your own connection and review the terms in the game.");
		}});
		if (current.editable || current.needs_repair)
		{
			add_patchwork_items(items, hdd, current);
			add_check();
		}
		else
		{
			items.push_back({"Game updates", "Install the latest version before patching.", [] { open_game_addons(); }});
			add_prepare();
			add_check();
			items.push_back({"Friends’ join code", "Available after setting up Patchwork on this drive.", []
			{
				show_modal("Friends’ join code", "Run Refresher first. Then enter the same Patchwork Join Key as your friends with the controller. Beacon account approval is separate.");
			}});
		}
		const auto& account = g_ui->rpcn_account;
		items.push_back({"RPCN account", account.npid.empty() ? "Create an emulator account or sign in." : "Your RPCN name is " + account.npid, open_rpcn_menu});
		items.push_back({"Check RPCN login", "Test your saved emulator account.", []
		{
			run_rpcn_job("Checking RPCN...", []() -> std::function<void()>
			{
				const auto result = uwp_rpcn::check_login();
				return [result]()
				{
					show_modal("RPCN login", result.ok ? "RPCN accepted the account. Check community access separately in the game." : result.message);
				};
			});
		}});
		add_guide(uwp_lbp::beacon_register);
		add_guide(uwp_lbp::beacon_approval);
		if (current.editable || current.needs_repair) add_prepare();
		add_guide(uwp_lbp::refresher_release);
		add_guide(0);
		add_guide(uwp_lbp::bonsai_setup);
		add_guide(uwp_lbp::bonsai_register);
		add_guide(uwp_lbp::infinite_account);
		return items;
	};
	g_ui->menu = std::move(menu);
	g_ui->dirty = true;
}
