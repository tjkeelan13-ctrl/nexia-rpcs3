# Nexia RPCS3 for Xbox

Nexia RPCS3 is an experimental fork of Emelin's Xbox Series X|S Developer Mode port. The first run can download PS3 firmware directly from PlayStation after you confirm on the console. A local firmware file works offline. Game and firmware code is compiled on the Xbox and cached on your storage drive. [Original Xbox port](https://github.com/emelin2004/rpcs3-xbox) · [RPCS3](https://rpcs3.net)

**Upstream Xbox demonstration**

[![RPCS3 for Xbox running on an Xbox Series X](https://img.youtube.com/vi/VAKe_y5I3iw/maxresdefault.jpg)](https://youtu.be/VAKe_y5I3iw)

Building, packaging and console installation are covered in the [Xbox build guide](uwp/README.md).

## Upstream compatibility observations (October 2026)

The following results came from the original port's builds 0.1.34.73 through 0.1.35.7. Nexia test results should include the build, console and game version.

Many games below can stop with "Out of host memory". That is not real memory pressure: the Xbox's
graphics driver rejects one frame. It is the main crash left, it affects the whole port, and it is
being worked on.

| Game | State |
| --- | --- |
| PS3 system menu (XMB, firmware 4.93) | Works, 60 fps; network and web browser work |
| Grand Theft Auto: San Andreas | Fully playable |
| Minecraft PlayStation 3 Edition | Playable, 50–57 fps with small stutters (pick "Continue playing offline" at the PSN prompt); sessions up to 37 min |
| Minecraft: Story Mode | Playable, 30 fps (the game's own cap); sessions over 2 hours |
| DRIVER San Francisco | Playable, ~59 fps |
| Jetpack Joyride Deluxe | Playable, ~58 fps |
| Marvel vs. Capcom 2 | Playable, 60 fps (from 0.1.35.5 on) |
| Portal 2 | Playable, ~26 fps (limited by the emulated PPU main thread); short stutters |
| X-Men Origins: Wolverine | Playable, 22–24 fps; can crash after about 30 minutes |
| WipEout HD Fury | In-game, ~45 fps with shader-compile stutters |
| Naughty Bear Gold Edition | In-game, 45–56 fps (limited by the emulated SPUs) |
| Dragon Ball: Raging Blast 2 | In-game, full speed |
| GTA V | In-game, ~22 fps (limited by the emulated SPUs); drops while new SPU code compiles |
| PlayStation Home | In-game, 20–30 fps; sometimes crashes in the main plaza |
| inFamous | In-game, 10–30 fps (GPU-bound) |
| LittleBigPlanet | In-game, ~20 fps; freezes and crashes after a few minutes |
| 50 Cent: Blood on the Sand, SAW II | In-game, but crash often |
| BLEACH: Soul Resurreccion | In-game, ~35 fps; crashes after a few minutes |
| Mortal Kombat vs. DC Universe (PSN), Mortal Kombat Komplete Edition, Injustice: Gods Among Us | In-game, but crash within 1–2 minutes |
| Resistance 2 | In-game, ~20 fps; crashes after about a minute |
| 007 Legends | Boots, intro scene around 40–55 fps |
| Plants vs. Zombies Garden Warfare, Watch Dogs | In-game briefly, not playable |
| L.A. Noire | Menus and intro only, crashes within a minute |
| Formula One Championship Edition, Mortal Kombat vs. DC Universe (disc) | Boot, crash before gameplay |
| FIFA Street | Doesn't boot (the game exits at once) |

Tried a game that isn't listed? Compatibility reports are welcome (see [Contributing](#contributing)).

Some games need a setting changed first: see [uwp/GAME_SETTINGS.md](uwp/GAME_SETTINGS.md).

Heavy games are mostly CPU-bound: the Xbox runs the PPU/SPU recompilers fine, but big games need
more CPU and memory than a UWP game app gets (5 GB). The first start of the XMB or a game compiles
its code and shaders and can take several minutes; later starts use the cache.

## Installing on your Xbox

Use an Xbox Series X|S in **Developer Mode**, a PC on the same network, an external storage drive and your own game dump.

1. Put the console in Developer Mode (Microsoft's "Xbox Dev Mode" app and a developer account) and
   enable the Device Portal in Dev Home. Open it in a browser on your PC: `https://<your-xbox-ip>:11443/`.
2. The **Xbox beta package** Actions workflow produces a **NexiaRPCS3-Xbox-Beta** artifact after a successful build. Extract the app, public development certificate and x64 WinUI dependency on your PC. The test app installs alongside the original port, has its own LocalState and can reuse existing caches on your external drive.
3. In Device Portal: **Home > Add**, choose the RPCS3 `.appx`, then on the next page add
   `Microsoft.UI.Xaml.2.8.appx` as a dependency, and install.
4. In Dev Home, highlight **Nexia RPCS3 (Xbox Beta)**, open **View details** and choose the **Game** app type.
5. Connect the drive and start the app. In **Install**, select **Install PS3 firmware 4.93 from PlayStation** and confirm. B cancels the download. For an offline install, select your own `PS3UPDAT.PUP` from the drive root or `PS3/UPDATE/`. [Sony's firmware page](https://www.playstation.com/en-us/support/hardware/ps3/system-software/)
6. Choose a game source below. Boot installed games from **Games**. Press **Y** to scan again.

### Install games from the console

Keep your external drive connected. Only use files you own and trust. The app does not include games, sign in to the PlayStation Store or supply licenses.

- **Install → Send from phone or PC** opens a one-time local page. Scan the TV code with your phone on the same home network, or open the address on your PC. Paste a direct link and tap **Send to Xbox**. Verify the source on the console and confirm. You can also send a Game Share folder address. The receiver closes after one submission, after three minutes or when you press B. The page uses local HTTP. Only use it on a trusted private network, never forward ports, and keep account credentials out of links. If local connections are blocked, the manual link, shared folder and USB options still work.
- **Install → Install a game from a link** accepts a direct HTTPS URL for an ISO, PS3 PKG or ZIP with a single ISO. The server must send the file size. Sign-in pages, split archives and password-protected files are unsupported. The built-in ZIP reader streams a stored or deflated ISO to the drive and verifies its size and CRC, including ZIP64 sizes. Use a simple single-disc archive. Extract unusual archives first.
- **Install → Browse a shared folder** works with [Nexia Game Share](uwp/share/NexiaGameShare.py) on your PC or a simple HTTP file index. It lists up to 128 ISO, ZIP and PKG files. Enter a private IPv4 address and port such as `192.168.1.8:8000` on your home network or an HTTPS folder URL. Select a file and confirm. The list stays available until you exit. Use **Change or refresh folder** to reload it.
- **USB** works offline. Put game folders containing `PS3_GAME` or ISO files in `GAMES/`, `PS3ISO/` or the drive root. Put PKG and RAP files in `PKG/` or the root, then select them on **Install**. Keep matching keys beside encrypted USB images.

#### Personal disc keys

A decrypted ISO needs no disc key. For encrypted downloads the installer checks your own .dkey or .key files in PS3KEYS and PS3ISO on the game drive and in RPCS3’s keys directory. When you choose an ISO or ZIP from Game Share you can explicitly include a same-name key in the share. People with the local share address can read it. Xbox only requests it when a key is needed and checks it against the image before saving it. This does not search public key collections.

An encrypted image without a matching key remains on the drive as a .awaitkey file. Put your key in PS3KEYS, then choose **Install → Retry disc**. The completed image is reused. No key files are included with the app.

#### Using a game folder on your PC

1. Extract **NexiaGameShare.py** from the beta ZIP. Open it on your PC with Python 3.9 or later and Tkinter. Windows users with the Python launcher can run `py NexiaGameShare.py`.
2. Select **Choose a game folder** and pick the folder containing **PS3_DISC.SFB** and **PS3_GAME**. You can also choose individual ISO, ZIP or PKG files. Only share trusted backups over a private home network.
3. Confirm the share. In the Xbox app select **Install → Browse a shared folder** and enter the full address shown, including the port and number after the slash. Choose your game and confirm. A folder appears as an ISO because the helper creates a readable disc image as it transfers, without storing another copy on your PC.
4. Keep both devices awake until the transfer completes, then close the PC window. The temporary HTTP address allows devices on the network with the link to read your selection. The helper does not change firewall settings. For disc folders it includes PS3_GAME, PS3_DISC.SFB and PS3_EXTRA if present.
5. Select **Play now** or launch the game later from **Games**. For USB-only play, use a layout such as `GAMES/LittleBigPlanet/PS3_GAME/` with `PS3_DISC.SFB` beside PS3_GAME, or `PS3ISO/LittleBigPlanet.iso`. No PC helper is needed for USB or a direct link.

#### Other file servers

For a temporary home library, put just the game files in a dedicated folder on a computer with Python 3. From that folder run `python -m http.server 8000 --bind 192.168.1.8`, substituting the computer's private IPv4 address. Enter that address and port on Xbox. This shares every file in that folder without a password. Use only a trusted home network, avoid port forwarding, and stop sharing with Ctrl+C when done. An ordinary Windows network share alone does not provide an HTTP index.

Press **B** during download to cancel. Keep the app open. The installer checks disc metadata before adding an ISO under its title ID in `PS3ISO/` on the game drive. Existing images at that path stay intact. A downloaded PKG needs room for the download and installed files. Check the title and confirm extraction. Some digital games require importing your corresponding RAP separately. Interrupted downloads restart from the beginning.

### Controls

| Xbox | PS3 |
| --- | --- |
| A / B / X / Y | Cross / Circle / Square / Triangle |
| Menu / View | Start / Select |
| View + Menu (PS button) | Pause menu (resume, restart, trophies, friends, screenshot, save states, stop the game, the game's settings). On the XMB, hold ~1 s |

In the app menu: D-pad or left stick to move, A select, B back, LB/RB switch tabs, Y rescan.

## Testing startup on Series X

1. Record your build and firmware versions, the game title ID and whether this drive already has a cache.
2. Time a launch to the first controllable screen. Stop the game through the pause menu, fully quit the app, then repeat with the same drive, game version and settings. Keep existing caches and saves.
3. With LittleBigPlanet, check the Pod, Popit and a story level. Spend five minutes in the level with **Stats overlay** enabled. Note the FPS range, sound and the exact point of any freeze.
4. The local `LocalState/rpcs3/RPCS3.log` records the cache path and a `startup PPU modules ready` timing. After a crash, collect the log before another boot rotates it. Use the relevant timing and error lines when reporting results.

Nexia builds leave diagnostic logs on the console. The update indicator follows this fork's GitHub releases.

## Contributing

Pull requests are very welcome, and so are compatibility reports: if you try a game, open an issue
with the game's name and title ID, what happened (fps, crashes, glitches) and the app version.

## License and credits

The local sharing screen uses [Project Nayuki’s QR Code generator v1.8.0](https://github.com/nayuki/QR-Code-generator/tree/v1.8.0/c). Its MIT license is included in the [vendored source](uwp/app/third_party/qrcodegen/qrcodegen.c).

This port is based on [RPCS3](https://github.com/RPCS3/rpcs3) and keeps its license (GPL-2.0, see
[LICENSE](LICENSE)); all emulation credit goes to the RPCS3 team and contributors. Graphics run on
[Mesa](https://mesa3d.org)'s Dozen driver (Vulkan on D3D12, MIT license) with Microsoft's DXIL
signer. The menu uses Microsoft's WinUI 2 (MIT). The source of everything in a release is in this
repository.

The upstream RPCS3 README follows.

---

RPCS3
=====

[![GitHub Actions](https://img.shields.io/github/actions/workflow/status/RPCS3/rpcs3/rpcs3.yml?branch=master&logo=github&label=Actions)](https://github.com/RPCS3/rpcs3/actions/workflows/rpcs3.yml)
[![RPCS3 Discord Server](https://img.shields.io/discord/272035812277878785?color=5865F2&label=RPCS3%20Discord&logo=discord&logoColor=white)](https://discord.gg/rpcs3)

The world's first free and open-source PlayStation 3 emulator/debugger, written in C++ for Windows, Linux, macOS and FreeBSD.

You can find some basic information on our [**website**](https://rpcs3.net/). Game info is being populated on the [**Wiki**](https://wiki.rpcs3.net/).
For discussion about this emulator, PS3 emulation, and game compatibility reports, please visit our [**forums**](https://forums.rpcs3.net) and our [**Discord server**](https://discord.gg/RPCS3).

[**Support the Lead Developers on Patreon**](https://rpcs3.net/patreon)

## Contributing

If you want to help the project but do not code, the best way to help out is to test games and make bug reports. See:
* [Quickstart](https://rpcs3.net/quickstart)

If you want to contribute as a developer, please take a look at the following pages:

* [Coding Style](https://github.com/RPCS3/rpcs3/wiki/Coding-Style)
* [Developer Information](https://github.com/RPCS3/rpcs3/wiki/Developer-Information)

**Before opening a pull request, please read our [contribution guidelines](.github/CONTRIBUTING.md).** In short:

* Discuss new ideas with the developers first, either in the **#development** channel on [Discord](https://discord.gg/RPCS3) or by opening a GitHub issue.
* Pull requests from first-time contributors must link an issue that a maintainer has assigned to them (`Fixes #<issue number>` in the description). Pull requests without one are closed automatically.
* Test your changes before submitting them. AI-assisted contributions must be disclosed, and you must fully understand and own any code you submit. See the [AI use policy](.github/CONTRIBUTING.md#ai-use).

## Building

See [BUILDING.md](BUILDING.md) for more information about how to setup an environment to build RPCS3.

## Running

Check our friendly [quickstart](https://rpcs3.net/quickstart) guide to make sure your computer meets the minimum system requirements to run RPCS3.

Don't forget to have your graphics driver up to date and to install the [Visual C++ Redistributable Packages for Visual Studio 2022](https://aka.ms/vs/17/release/VC_redist.x64.exe) if you are a Windows user.

## License

Most files are licensed under the terms of GNU GPL-2.0-only License; see LICENSE file for details. Some files may be licensed differently; check appropriate file headers for details.
