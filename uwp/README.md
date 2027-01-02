# Nexia RPCS3 for Xbox Developer Mode

This technical guide covers the Nexia fork of the experimental RPCS3 Xbox port. The compatibility table below comes from upstream console tests.

The port is one development package (`NexiaRPCS3.Dev`): a XAML controller menu (games, installs, settings) plus
the full emulator. It is built on Linux with a zig/clang cross toolchain, needs no Qt and no Windows
PC, and is installed through the Xbox Device Portal.

## Upstream console results (2026-10-24)

| What | Status |
| --- | --- |
| PS3 XMB (firmware 4.93) | Boots from the Games tab ("PS3 System Menu (XMB)") in ~20 s warm, steady 60 fps with PPU LLVM |
| Network and XMB web browser | Works; network is "Connected" by default, browser opens (lazily committed 256 MB `sys_vm` mapping) |
| Controller, audio | Windows.Gaming.Input pads 1–6, XAudio2 |
| Portal 2 (BLES01222) | Playable, ~28 fps in big rooms, no compile stalls; bound by the game's PPU main thread |
| Minecraft PlayStation 3 Edition | Playable, ~57 fps (PS3 network off for it automatically) |
| Jetpack Joyride Deluxe | Runs, locked 60 fps |
| PlayStation Home | Launches and works, ~20 fps; sometimes crashes in the main plaza when it runs out of memory |
| GTA V | Boots, ~10 fps, SPU-bound; not playable |
| Watch Dogs (BLES01854) | Title screen; in-game loading runs out of the 5 GB limit. Not playable |
| Plants vs. Zombies Garden Warfare (BLES02021) | Main menu at 5-7 fps with the PS3 network off (EA servers are gone). Not playable |
| Stats overlay | Settings > Stats overlay (FPS, CPU, GPU, top right) |

The first XMB launch compiles required PPU code locally with LLVM. Later starts reuse the cache. See the Home cache settings below for timing and worker counts.

### Known issues
- ~3 s and ~2.8 s pauses right after the XMB appears (guest polling, not compile time). PR #7 has
  diagnostics; deprioritised behind Watch Dogs performance.
- Game mode gives the app 5 GB of RAM (App mode only 1 GB). Big games hit that limit; see PR #9.
- The XMB "Corrupted Data" entry is normal (same on RPCS3 for PC).
- Keep the same writable cache drive connected for repeat launches. Automatic selection follows the game drive, normally `E:/RPCS3/`, and records the cache location in `LocalState/cache_home`. If the drive is unavailable the cache can fall back to LocalState. The `storage` override takes precedence. Switching drives preserves any previous LocalState cache.
- If the app data is reset, re-check that the renderer is Vulkan (since b92d610 it is forced).
- RPCN (online play) is set up from Settings > RPCN account; not yet tested on the console.
- The Xbox GPU only exposes D3D12 feature level 11_0 / SM 6.4 to apps.

## How it works

- `uwp/app`: XAML shell (UWP XAML, `Windows.UI.Xaml`; WinUI 3 doesn't run in UWP/Xbox apps). `uwp_main.cpp`
  sets Xbox defaults and test switches, `uwp_xaml.cpp` is the UI (menu, progress and error screens, pause
  menu), `uwp_frontend.cpp` is the menu logic behind it (game scan, installs, settings, boot),
  `uwp_input.cpp` the controllers,
  `uwp_firmware.cpp` firmware/package installs, `uwp_sysstubs.c` and `uwp_lazyimports.c` stand in for
  Win32 DLLs the Xbox doesn't have.
- UI: the pages are real XAML in `uwp/app/xaml/*.xaml`, embedded into the exe at build time and parsed
  at run time with `XamlReader` (there is no XAML compiler on Linux). `uwp_xaml.cpp` finds the named
  elements, fills the lists from the menu model and handles events; focus and the D-pad, A and LB/RB
  tab switching are XAML's own. The WinRT ABI (vtables, IIDs) comes from the Windows SDK metadata:
  `uwp/toolchain/gen_winrt_abi.py` generates `uwp/app/winrt_xaml_abi.h` (checked in; the script's header
  says how to regenerate it). The game picture is a `SwapChainPanel`, behind the menu.
  Settings > RPCN account opens the account screen of `uwp_frontend.cpp` as a XAML page; its fields
  are XAML text boxes, so A on a field opens the Xbox keyboard.
  `LocalState/legacy_ui` (an empty file) starts the earlier software-drawn menu (`uwp_frontend.cpp`
  still has it) instead, as a way back while the XAML shell is new.
  The controls have the Windows 11 look of WinUI 2: the app's Application object hands XAML the
  WinUI 2 types (`IXamlMetadataProvider`) and uses `XamlControlsResources` as its resources, from the
  `Microsoft.UI.Xaml.2.8` framework package the manifest depends on. The pages use the Windows 11
  dark palette (#202020 base, #2B2B2B cards with rounded corners, content-dialog style popups).
- Graphics: RPCS3's Vulkan renderer on Mesa **Dozen** (Vulkan over D3D12, `vulkan_dzn.dll`) with
  Microsoft's `dxil.dll`. There is no Vulkan loader: `uwp/vkshim` forwards `vk*` calls to Dozen.
  Frames are read back and presented (~1 ms) by the shell's render thread into a D3D11 composition
  swapchain that the XAML `SwapChainPanel` shows.
- CPU: PPU LLVM recompiler, SPU LLVM recompiler (LocalState/spu_asmjit for ASMJIT), 6 LLVM threads. Precompilation and background PRX
  compilation are off by default (they starved the XMB).
- Memory: UWP can't map executable or sparse-file views, so shared memory uses pagefile sections;
  `sys_vm` memory is committed lazily in 64 KB granules on first touch.

## Building (Linux host)

Tools: `pip install ziglang cmake ninja meson`, plus nasm, llvm-dlltool, llvm-windres (symlink it from
`llvm-windres-18` if needed), llvm-nm, makemsix (github.com/microsoft/msix-packaging) and
osslsigncode. The toolchain targets `x86_64-windows-gnu` with `-mcpu=x86_64_v3`.

```sh
# 1. FFmpeg
git clone --depth 1 --branch n8.1 https://github.com/FFmpeg/FFmpeg.git ffmpeg-src
uwp/toolchain/build-ffmpeg.sh ffmpeg-src ffmpeg-build ffmpeg-install

# 2. LLVM for the PPU/SPU recompilers (X86 only, static; about 2 h)
uwp/toolchain/build-llvm.sh llvm-build llvm-install

# 3. RPCS3 (Vulkan-Headers checkout for the headers)
cmake -S . -B build-uwp -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=uwp/toolchain/toolchain-uwp.cmake -DCMAKE_BUILD_TYPE=Release \
  -DRPCS3_UWP=ON -DRPCS3_UWP_FFMPEG_LIB_DIR=$PWD/ffmpeg-install/lib \
  -DUSE_VULKAN=ON -DRPCS3_UWP_VULKAN_INCLUDE_DIR=$PWD/Vulkan-Headers/include \
  -DWITH_LLVM=ON -DBUILD_LLVM=OFF -DSTATIC_LINK_LLVM=ON -DLLVM_DIR=$PWD/llvm-install/lib/cmake/llvm \
  -DUSE_NATIVE_INSTRUCTIONS=OFF -DUSE_PRECOMPILED_HEADERS=OFF \
  -DUSE_SDL=OFF -DUSE_FAUDIO=OFF -DUSE_SYSTEM_ZLIB=OFF -DUSE_SYSTEM_CURL=OFF -DUSE_SYSTEM_SDL=OFF \
  -DUSE_DISCORD_RPC=OFF -DUSE_GAMEMODE=OFF -DUSE_LIBEVDEV=OFF
ninja -C build-uwp rpcs3_uwp rpcs3_uwp_importcheck

# 4. Mesa Dozen (after step 3, which creates the import libraries it links against)
uwp/toolchain/build-mesa-dzn.sh mesa-26.2.5 build-dzn
```

`build-mesa-dzn.sh` applies `mesa-dzn-uwp.patch` (unsized UBO arrays, logging) and
`mesa-dzn-depth-typeless.patch` (sampled depth as typeless resources; without it Watch Dogs and
Garden Warfare crash). Release builds use LTO (`-DUSE_LTO=ON`) for the XMB's 60 fps.

## Packaging

```sh
export UWP_EXTRA_FILES=build-dzn/src/microsoft/vulkan/vulkan_dzn.dll:/path/dxil.dll:/path/dxcompiler.dll:/path/DXIL-LICENSE.txt
MAKEMSIX=/path/to/makemsix uwp/package/package.sh build-uwp NexiaRPCS3.appx cert.pfx <password>
```

`dxil.dll` and `dxcompiler.dll` come from the Microsoft.Direct3D.DXC NuGet package. The package version displayed by the menu comes from `uwp/package/AppxManifest.xml`. Increase it when preparing an upgrade to an installed build.

## Installing on the Xbox

Download and extract the **NexiaRPCS3-Xbox-Beta** artifact from a successful [Xbox beta package build](https://github.com/tjkeelan13-ctrl/nexia-rpcs3/actions/workflows/xbox-beta.yml).

1. Put the console in Developer Mode and open the Device Portal (`https://<xbox-ip>:11443/`).
2. In **Home > Add**, select `NexiaRPCS3-Xbox-Beta.appx`. On first install add the included `Microsoft.UI.Xaml.2.8.appx` as a dependency, then install.
3. In Dev Home, select Nexia RPCS3 > View details and set **App type: Game** (5 GB RAM instead of 1 GB).
   A reinstall can reset this.
4. On **Install**, confirm **Install PS3 firmware 4.93 from PlayStation**, or select a local `PS3UPDAT.PUP`. The download is checked against a pinned size and SHA-256, then stored in `RPCS3/firmware/Nexia/PS3UPDAT-4.93.PUP` on the selected game drive. LocalState is the fallback. When 4.93 is already installed, **Save PS3 firmware 4.93 for offline use** only saves a copy. Select **Repair** to reinstall from a verified backup. Keep the drive connected and update the app in place to preserve settings and pairing. Removing the app erases its LocalState. Boot the XMB or a game from **Games**.

## Using the menu

Profiles are separate from controller slots. In **Settings → Profiles**, use **Create profile** to add a user, then pick a player slot to assign them. Keep up to 16 saved profiles and assign up to six at a time. Each game sets its own player limit. Players 5 and 6 start as guests. Set them both back to Guest before using an older version that reads four slots. After quitting a game, **Reset profile saves** keeps a backup. **Delete data** permanently clears the selected profile's native saves across all games after confirmation and leaves the profile itself in place.

- **Games**: the XMB, game folders and `.iso` files in `LocalState/games/`, games installed into the
  emulated HDD, and folders/ISOs in `GAMES/`, `PS3ISO/` or the root of a USB drive. Encrypted
  (redump) ISOs need their `.dkey` next to them. Opens on the last played game.
- **Install**: firmware (`PS3UPDAT.PUP`), packages (`.pkg`) and licenses (`.rap`) from `LocalState/`,
  `LocalState/firmware/`, `LocalState/packages/` or a USB drive (root, `PS3/UPDATE/`, `PKG/`,
  `packages/`, `exdata/`). Installing a package also installs the `.rap` files next to it.
- **Settings**: resolution scale, frame limit, VSync, shader mode, network, PSN mode, stats overlay
  and more, saved to `config.yml` right away.
- **Settings > RPCN account**: RPCN, RPCS3's PSN replacement for online play. Create an account
  (username, password, email for the activation token) or log in with one made in desktop RPCS3,
  enter the token, check the login, reset the password, or pick another server. Text fields open
  the Xbox system keyboard (Enter or Menu confirms, A reopens it, B cancels; a USB keyboard works
  too). If the system keyboard can't be shown, the menu draws its own (A type, B delete, X shift,
  Y symbols, Menu done, View shows a password).
  A successful login sets PSN to RPCN. The Xbox build protects the whole local login in
  `LocalState/rpcs3/rpcn.yml` with the Windows user’s data protection key. This is a binary file.
  Install updates over the existing app. On first use Nexia migrates the previous standard Xbox
  config after locally verifying that it can decrypt the new copy. If protection fails the old
  file remains in place and the account screen shows a warning. Do not share either file.
  People playing under the same Xbox app user share the emulator’s RPCN account.

### Before uninstalling or resetting Nexia

Under **Settings → RPCN account → Back up RPCN login**, choose a unique recovery phrase of 12–64 bytes and keep it somewhere separate from the drive. The encrypted file is `<drive>/RPCS3/Nexia-RPCN.backup`. It contains one login, including the activation token if present. It uses AES-256-GCM and a fresh salt with PBKDF2-HMAC-SHA256 (600,000 rounds). Replace it when your login changes. Removing the local account leaves the drive copy intact. Keep both the file and phrase private.

After reinstalling, connect the game drive, select the same RPCN server and choose **Restore RPCN login**. Enter the recovery phrase. Restore checks the encrypted file before replacing the local login. **Check the login** tests access and can enable RPCN. A missing backup, lost phrase or changed server credentials may require signing in again. The backup covers only RPCN. Keep separate copies of games and saves.

### Choosing game storage

After confirming a QR link or choosing a shared file, select **USB** or **Xbox local**. The menu shows reported free space and usable space after a 128 MiB reserve. **Refresh storage** checks again. The transfer rechecks the destination and never switches drives automatically. ISO downloads and single-disc ZIP contents stay in `E:/PS3ISO/` on the default USB drive or `LocalState/games/` on Xbox. The Games tab identifies `D:` as Xbox internal developer storage. Existing installations on other letters keep their saved paths. Uninstalling the app removes local copies. Keep your existing drive connected for saved data, updates and play. For a PKG, the choice is temporary download space. The package installs into the mounted PS3 system drive so games, patches and DLC share the same installation.

### Local diagnostics

The XAML game panel wakes on newly submitted PS3 frames. During a static image or loading screen it reuses the displayed picture and refreshes the surface once per second. When testing, watch the Pod and Popit for flicker and confirm that the picture resumes immediately after the Xbox pause menu closes.

The Nexia app excludes the upstream log uploader from its build. The `startup PPU modules ready` line in `LocalState/rpcs3/RPCS3.log` measures startup analysis and initialization. Compare it with time to the first interactive screen on the same console and drive.

### Version and update notice

The version badge checks for uploaded Xbox packages at launch and when returning from a game after four hours. **Settings → Nexia updates** lets you check again or scan the release QR code. Download the newer NexiaRPCS3-Xbox-Beta.appx and install it in place with Xbox Device Portal. Keep the existing app installed to preserve its local data. Checks include betas and report connection failures separately. [Release history](https://github.com/tjkeelan13-ctrl/nexia-rpcs3/releases)

### Controls

| Xbox | PS3 |
| --- | --- |
| A / B / X / Y | Cross / Circle / Square / Triangle |
| Menu / View | Start / Select |
| View + Menu (PS button) | Pause menu: resume, restart, trophies, RPCN friends, screenshot (PNG in `<drive>/RPCS3/screenshots/`), save / load state (in `<drive>/RPCS3/savestates/`), stop the game (back to the app menu), and the settings of RPCS3's home menu (video, audio, stats overlay, notifications, input, advanced, debug) that apply to the running game. In a game it replaces RPCS3's own home menu; on the XMB a tap is the PS button and holding ~1 s opens the pause menu |

Menu: D-pad or left stick to move, A select, B back, LB/RB tabs, Y rescan, Menu on a game in the
Games tab opens that game's own settings. The Xbox button stays with the system. In the pause menu
the game is paused; B resumes it.

### LocalState switches (for testing)

Empty files in the app's `LocalState` folder (via Device Portal file explorer):

- `autoboot`: skip the menu; contents `xmb`, a title ID, or a full path (ISO). Delete it afterwards.
- `autopress`: scripted button presses for remote test runs.
- `storage`: `local` or a folder path for the cache location.
- `system_styles`: keep the standard (Windows 10) control styles instead of WinUI 2's.
- `legacy_ui`: use the earlier software-drawn menu instead of the XAML one (no pause menu; hold View + Menu stops the game).
- `precompile`: turn LLVM precompilation back on.
- `background_compile` enables extra firmware preparation after the XMB has run for 30 seconds and produced frames. It defaults to off. The older `no_background_compile` override still takes priority. A completed pass is remembered for the firmware, cache location and compilation mode.
- `xmb_standard` selects normal compilation for Home. Both options are available under **Settings > PS3 Home cache**.
- `no_network`, `null_audio`, `null_renderer`, `heap_guard`, `ext_host_mem`: debugging switches.
- `detailed_memory` enables process memory scans, allocation caller totals and Direct3D resource tracing on the next app launch. Remove the file and restart to turn tracing off. Leave it off for gameplay tests.
- `compile_headroom`, `compile_job_mb`: a new PPU/SPU compile job starts only while
  headroom + job_mb per running job is left of the app's memory (defaults 1280 and 128 MB).
- `default_timer`: don't raise the system timer resolution (the app raises it to the finest the
  device allows, as desktop RPCS3 does; the log shows both).
- `rsx_idle_sleep`: microseconds the RSX thread sleeps per check once the game has given it
  nothing to do, or kept it waiting on a semaphore, for 1 ms, instead of spinning (default 200;
  `0` spins as RPCS3 does).
- `spu_workers`: number of SPU LLVM background compile threads (default 4; RPCS3 picks 2 for the
  Xbox's 8 threads; `0` uses RPCS3's count). More threads shorten the slow stretch while a game's
  new SPU code compiles (GTA V new areas, WipEout HD's first race).
- `dynamic_stencil_bias`: keep stencil masks and depth bias as Vulkan dynamic state. By default
  they are baked into the pipelines, because Dozen otherwise builds a D3D12 PSO for each new value
  at draw time on the RSX thread (hitches of 0.1-4 s in Portal 2).
- `sync_shader_compile`: compile new shaders (GLSL to SPIR-V) on the RSX thread as RPCS3 does.
  By default the pipeline compiler threads do it, since a room load in Portal 2 brings dozens of
  new shaders at ~12 ms each.

Per-game settings: Menu on a game in the Games tab opens the pause menu's settings plus SPU block
size, SPU loop detection, write color buffers and network, for that game only. They are saved to
`LocalState/rpcs3/config/custom_configs/config_<serial>.yml` with only the settings that differ from
the app's (the file can also be written by hand, as any subset of config.yml). It overrides everything.
For suggested per-game settings, see [GAME_SETTINGS.md](GAME_SETTINGS.md).
Starting in .76, the tested US discs BCUS98148 and BCUS98372 always use low-latency pacing.
BCUS98148 uses the built-in glass and particle fixes with compatible rendering settings at 100% scale.
BCUS98372 uses adaptive SPU wakeups. Nexia handles the verified SPU MLAA program automatically
wherever its full digest and segment layout match. The MLAA label in the pause menu is informational.
"Use the app's settings" in that menu removes the file. Its Patches section holds RPCS3's community
patches (as the desktop Patch Manager): "Download patches" fetches `patch.yml` from rpcs3.net into
`LocalState/rpcs3/config/patches/` (checked against its SHA-256 and by the patch engine first; later
the menu checks for a newer list once per app start), and each patch listed for the game's serial and
version (a disc game's installed update counts) has a switch. Switches are saved to
`patch_config.yml` and apply from the game's next start; turning one on turns off the others of its
patch group. Shared SPU patches appear after launching that game version in this app session. The menu excludes the SPU program managed by the built-in MLAA fix. A shared toggle applies to that exact binary in every game. Adjustable values keep their defaults. The menu also lists entries from `imported_patch.yml` and `<serial>_patch.yml` in that folder. A setting changed in the pause menu goes to the
game's file when the game has that setting of its own, otherwise to config.yml.

Logs: `LocalState/rpcs3/RPCS3.log` and `LocalState/mesa.log`; the previous run's are kept as
`RPCS3.prev.log` and `mesa.prev.log`, and the last run that booted a game also as
`RPCS3.game.log` (written when the game stops, or at the next launch). `LocalState/memory.log` (and `memory.prev.log`) keeps the
app memory trend even when RPCS3.log has hit its size cap. A fatal error shows its log line on the red screen.

## Xbox graphics event queue

Beta 0.1.35.24 backports [RPCS3 #20139](https://github.com/RPCS3/rpcs3/pull/20139) to this fork's context API. A full graphics event queue used to leave the sender holding the context lock during the retry delay. The interrupt handler can now acquire it to drain the queue. Before resending, the sender reacquires the lock and checks the context ID, driver and event port. A lost or replaced context cancels the retry.

Report bit 2048 indicates that a full queue triggered this path at least once during a session. A retry can be normal. The intended hardware test is to launch the same game with the same settings, keep the cache, and confirm whether loading completes. This does not change SPU settings, networking or the memory limit.

## Private Xbox crash reports

The beta saves diagnostic counters in LocalState/diagnostics. Uploads are off by default. The fork owner can open [Nexia Xbox Diagnostics](https://nexia-xbox-diagnostics.yummy-badge-3091.chatgpt.site/), sign in, and generate a single-use eight-digit code. On Xbox select **Settings → Crash reports → Pair Xbox**. A test report confirms delivery. Disconnect in the same menu to stop sending. Revoke the pairing on the site to invalidate the console credential. Keep the local pairing file private.

A watchdog samples independently of the game loop. It flags 90 seconds without frames and compiler progress, or a stopped compositor while game frames continue. Pause and suspension suppress stall reports. A long load can be a false positive. The watchdog records subsequent recovery and never stops a game. A checkpoint every five seconds during active play supports recovery on a later launch. An interrupted run can also mean a forced quit. The first upgrade can summarize recognized categories from the tail of an older retained game log. That summary is historical and cannot establish a crash.

Pairing sends any saved reports plus future incidents to the fork owner's private inbox. There are eight offline queue slots and one last report. The client retries pending deliveries while open. The report contains a random event identifier, app version, event type, fault flags, device removal code and up to 13 rows of numeric counters. Starting with 1.4.0.4 the paired inbox identifies LittleBigPlanet 1, 2, 3 and inFamous with fixed numeric categories. Other games are unclassified. No title text, serials, filenames, credentials, raw logs, URLs or game data are included. The web service stores at most 100 reports and supports clearing them. As with other HTTPS requests the hosting provider handles the network connection.

Each row records elapsed seconds, frames, seconds since a frame / compiler change / main loop / overlay / successful Present, used and allowed MiB, completed PPU jobs, linked objects, jobs waiting for the memory gate, jobs compiling, PPU done and total, files done and total, last RSX queue observation (0 unknown, 1 empty, 2 pending), and pause state. Timers start with the watchdog's first sample. The last RSX value comes from the existing limited stall logger and can be stale. The schema and fault bits are defined in uwp_watchdog.h and uwp_diagnostics.h.

### Reviewing diagnostics before each Xbox build

Compare the latest paired reports with the previous build. If a failure still has multiple plausible causes, add a low-cost measurement that distinguishes them across games. Keep collection off the render path where possible. Test recovery after interruption and verify that the receiver still reads earlier reports. Keep raw logs, credentials and game content local.

For each beta, keep a baseline for smooth play too. Match the game, workload, settings and length of the test. Separate startup and shutdown from sustained gameplay. Compare frame time, stutters, missed audio and rendering quality alongside average FPS. Where a healthy or slow path is still poorly understood, add a bounded counter that answers one specific question. Check its cost, validate its totals against existing counters, and run a sample through the receiver before shipping. Record what remains unverified on hardware.

When the monitor wakes late, the incident history retains its last active observation before the gap. It also preserves the highest sampled memory reading when the timestamps allow. Check the waits on both sides of the gap. A recorded wait indicates activity at that instant. A period when the monitor itself could not sample leaves the intervening work unknown.

### Audio and shutdown timing in 1.4.0.9

The paired gameplay summary and automatic checkpoints keep the 568-column format and the existing size limit. Read the zero-based columns below **only when 220 equals `0x415501` or `0x415502`**. Other rows keep the earlier six five-second bins at 220–243, including manual 30-second tests and their checkpoints. A checkpoint and its completed window can describe the same events.

| Column | Measurement |
| --- | --- |
| 221–224 | Mixer slots where a previously audible port is now missing, then subsets with all started ports missing, a mixer wake at least 2 ms late, or an RSX signal pending |
| 225–226 | Missing slots near ring wrap and under MIX queue pressure, including continued gaps |
| 227–229 | Starts after an unsuccessful writer hold, returns on the same port at the next index after such a hold, and audible returns after exactly eight missing slots regardless of hold |
| 230 | Longest time to a same-port audible return in µs, measured from the hold opening when applicable or the first missing commit otherwise |
| 231–232 | Successful XAudio2 submissions and callback intervals exceeding the previous buffer's duration by over 2 ms |
| 233–235 | Peak µs between successful callback starts, from entry through a successful submit, and from the submit call to OnBufferStart |
| 236 | SubmitSourceBuffer failures |
| 237–238 | Frame intervals with audio evidence and the subset over 50 ms |
| 239–241 | First frame observing game signal, accepted output, and at least 1 ms of nonquiet output respectively. Times are rounded up to ms from the start of each window. Zero means unobserved |
| 242–243 | End offset in ms and flag mask of the highest-priority interval. See `uwp_audio_observations::flag` |

An onset counts once per slot, even if multiple ports stop together. Eight 256-sample slots at 48 kHz span about 43 ms of game audio. Hold time, scheduling and buffering can change wall-clock timing. A stop, restart or supplied silent slot ends an episode without crediting a return. A return may fall in a later window.

The local RPCS3 log includes one `Audio timing v1` summary and up to eight `Audio interval v1` entries per completed window, covering the first, highest-priority and six most recent distinct intervals. The monitor also writes `Audio frame gap v1` deltas on its existing stall and recovery schedule, even if the game has stopped presenting frames. Compare requests, accepted duration, missing duration, quiet duration and guest activity over each interval. Logs use counts and timestamps only. The detailed lines stay on the console.

Quiet output may be intentional, and music can mask missing dialogue. An idle flag requires 100 ms of mixer activity without accepted output. The quiet flag requires game signal during 100 ms of quiet output, extended to 500 ms before the first nonquiet output in each window to allow for initial buffering. A late callback may have queued audio in reserve. OnBufferStart measures voice processing, which precedes physical playback. Independently sampled counters can land on adjacent frames. Timing overlap alone cannot establish a cause.

#### Optional timing detail

When **220 equals `0x415502`**, all of the port counters for ports 3 through 7 were zero. Columns 190–219 then contain the following extension. The other marker preserves every port. Manual trials always keep the original port and time series layout.

| Column | Meaning |
| --- | --- |
| 190–193 | Four counts per word, least significant byte first, capped at 255. In order, successful scans, sync, event, timer, media, GPU, other, all observed PPUs waiting, all observed SPUs waiting, busy registry, file, network, ready PPU, ready SPU, PPU position changed, SPU position changed |
| 194–197 | inFamous cubemap requests including cache hits, changed direction transforms, missing bindings, valid bindings |
| 198–201 | Supplied quiet primary blocks classified as raw zero, below threshold, attenuated or nonfinite |
| 202–205 | Elevated mixer waits, those at least 2 ms late, scheduling API failures, simultaneous empty slots covered from queued sound |
| 206–211 | Visibility reads, deferred checks on later query pieces, early submissions, submission and result times in µs, mandatory reads that had to wait |
| 212–215 | Object cleanup phase, current family, slowest completed phase and family packed as four bytes in 212. The next three words give the fixed class code (slowest on completion), elapsed object reset ms and slowest completed object ms |
| 216–219 | Current renderer step, step age in ms, slowest completed renderer step, duration in ms. A step contains its code in the low byte, one-based compiler worker in the next, then current job state if available |

A scan is attempted once per second for five minutes, then once every two seconds. Waiting categories can overlap. Position changes are a progress hint. Only counts leave the device. The per-frame sampler caps each scan count at 15 before adding it to the window. The query timings can overlap other GPU measurements.

If a quit stalls during object cleanup with no active draw, column 50 of the final 66-field incident sample carries `0x515401`. Columns 51–58 give packed phases and families, fixed class code, reverse ordinal, object count, age, elapsed reset time, slowest completed type and ms. Columns 62–64 give the renderer step including worker state, age in ms and longest completed step duration. The family table and step definitions are in `uwp_teardown.h` and `uwp_quit_progress.h`. The type code comes from the compiled emulator type name. It contains no guest data.

#### Automatic timing detail in 1.4.0.10

When `(row[220] & 0xffff00) == 0x415600`, bits in the low byte identify the following alternatives to the previous extension. The 568-column length, game code, manual trial layout and active audio ports are unchanged. All columns are zero-based. A missing measurement is unknown.

- **Bit 0 set** keeps the four sky fields. Columns 195–196 have 24-bit counts with saturated high bytes for unexpected cubemap views or layer geometry and insufficient mip levels respectively. With bit 0 clear, 194–197 instead record summed command fence µs, summed result publication µs after the fence, longest individual result retrieval µs and the corresponding draw context. Bits 0–9, 10–17, 18–23 and 24–29 of the context are frame draws so far, guest query draws, uploaded MiB rounded up and one-based read ordinal, all saturated. Bits 30–31 mean early submission in the frame and a split query.
- **Bit 1 set** keeps 212–219 for shutdown. Steps 17–23 distinguish query objects, primary command pool, primary fences, secondary pool, secondary fences, shader queue closure and packing, then heaps and upscaler. Step 9 now measures the remaining shader writer join.
- **Bit 1 clear** uses 215 for notification wakes and timeouts in the low and high 16 bits. Columns 216–219 count adaptive single-port holds, audible returns during those holds, missing-sound onsets below 65 ms of queued output and onsets after early refill within eight slots. The last two categories may overlap.
- **Bit 2 set** uses 212–214 for call groups seen at least once and on every observation in the longest sampled gap, then its last observed age in ms. See `uwp_stall_calls::classify` for the bit mapping. Multiple threads can contribute a group. These measurements record coincidence and cannot prove which thread blocked progress.
- **Bits 1 and 2 clear** use 212–214 for SPU startup. **Bit 3 set** moves those startup fields to 206–208 when a gap uses 212–214 and the query totals are empty. The first word packs misses with inline timer generation and misses under 32 words in the low and high 16 bits. The second packs byte-limit skips and oversized objects. The third is summed backend ms across workers. These per-launch values may repeat across windows.
- **Bit 4 set** packs the original four quiet-source counts into 198–199, low half first. Column 200 contains an error-channel mask in the low half and the graphics error count in the high half. Column 201 contains the most frequent channel group in the low byte and its count above it. See `uwp_error_classes::family`. Counts saturate in their respective fields. The categories use fixed channel names, with no log text or user data in the measurement.

#### Automatic timing detail in 1.4.0.11

For this release, test `(row[220] & 0xfffe00) == 0x415600` and decode the previous extension with these additional bits. Active port data and manual trials still take precedence.

- **Bit 5** packs four single-port audio counts into the high halves of 216–219. They measure short holds using time gained during early refill, audible recoveries on those holds, onsets with under 47 ms queued, and onsets directly after an accelerated block. The low halves keep the four previous metrics. If a value exceeds 16 bits, the extension stays off and the original words remain intact.
- **Bit 6 with bit 0** uses otherwise empty query columns for inFamous rendering. Columns 206–207 count corrected cubemap upload spans and rejected cube layout aliases. Columns 208–211 count completed draw clauses using extended clip values on the lower-precision path, nondefault legal viewport ranges on the double-precision path on restricted hardware, reversed bounds, and flat far planes at depth one. Categories may overlap. No image, texture or geometry is transmitted.
- **Bit 6 without bit 0** packs counts 207 and 211 into the high halves of 206 and 208 respectively. Columns 207 and 211 now describe the same slowest query as column 196. In 207, bits 0–11 count geometry draws in its submission, 12–23 count draws after query close, and 24–28 give the one-based submission number. These counts saturate. Bits 29, 30 and 31 indicate an early submission ahead of the first report, an expedited query submission and a matched closure. Column 211 is the time from submission to acquisition in µs, or UINT32_MAX for an unavailable recording.
- **Bit 7** identifies a previous gap carried forward in 212–214. A long session can retain the worst sampled gap in every eighth report when there is no newer gap in that window. Do not count this as a new incident. Call mask bits 28–31 distinguish connect or accept, polling, receiving and sending. They describe observed waits, without identifying an endpoint.
- **Bit 8** uses 209–210 for aggregate SPU worker time in 4 ms units. The low and high halves of 209 cover IR preparation and optimization. Those of 210 cover key generation and object compilation, lookup and linking. The last interval overlaps backend time. Startup values may repeat across reports.
- On shutdown, steps 24 and 25 separate shader compiler and interpreter cleanup from pipeline map release. At primary pool release or renderer completion, the low byte of 216 keeps the step. Bits 8–17 give the primary slot high-water mark, 18–27 the deepest pending queue, and 28–31 the number of times all 512 slots were occupied, capped at 15.

#### Automatic timing detail in 1.4.0.12

When `(row[220] & 0xfffe00) == 0x415800` the low nine flags retain their 1.4.0.11 meanings. Decode the pairs below before using any of the old counters. Each pair keeps both original values in the **first** column, low 16 bits first. The **second** column carries the new measurement. A window without new measurements or with a source count above 65,535 retains the earlier layout. As before, active upper ports and manual trials have priority. Checkpoints leave pending observations intact.

| Original columns | New measurement in second column |
| --- | --- |
| 202, 203 | Preventive mixer sleeps and those at least 2 ms late, low and high halves |
| 204, 205 | Worst wake delay of at least 2 ms. Bits 16–31 count 10 µs units. Bits 0–13 give queue depth before that wait in 100 µs units. Bits 14–15 identify ordinary, reactive, preventive or short probe waits, respectively |
| 221, 222 | Trophy installation and callback pacing in ms, low and high halves. On shutdown this changes to planned shader pack rewrites avoided and successful writes in KiB, rounded up |
| 223, 224 | Trophy registration status or shutdown shader cache status, detailed below |
| 225, 226 | Texture binding and temporary resource work in µs on frames uploading at least 3 MiB. Compare with 532 |
| 227, 228 | Three saturated 10-bit counts, low first. Short first visibility reports delayed at least 50 ms behind heavy work, submissions ahead of a query, and the subset launched at query entry |
| 231, 232 | Total µs for the longest completed file read of at least 20 ms |
| 229, 236 | Time before data transfer for that same read, in µs. Includes prechecks, lock waits and scheduling delays |
| 237, 238 | That read's guest mount class in bits 0–2 (other, disc, HDD0, HDD1, USB), file type in bits 3–4 (regular, SDATA, EDATA), offset read in bit 5, short read in bit 6 and requested bytes capped to 24 bits in bits 8–31 |

With bit 1 of the marker clear, 224 shows other registration ms in bits 0–15, peak pending callbacks in 16–23, stage in 24–26 (idle, opening, header, install, user data, sync, callbacks, done), failure or abort in bit 27 and registrations in bits 28–31. The latest registration can repeat across windows. With bit 1 set, 224 holds the total SPIR-V save pass in ms in bits 0–23 and completed file count in 24–26. Bits 27–30 flag path or space checks, write failure, low memory and snapshot failure. Bit 31 indicates a published result. A missing sample is unknown. The local log separates snapshot, space check and commit times and distinguishes background and final driver cache saves.

#### Automatic timing detail in 1.4.0.13

In the 0x415800 timing layout, bit 7 of column 238 indicates that 236 now measures just mount lock acquisition in µs. Column 232 still gives the whole host read time. Keep the earlier interpretation when bit 7 is clear.

For full 568-column automatic reports with either 0x415600 or 0x415800 in the previous layout check, bit 24 of column 220 marks the extra fields below. These fields appear only when the original counters in 365–373 are all zero. Treat missing fields as unknown. Manual trials and live upper audio ports take priority. Unless noted, pairs are unsigned 16-bit values, low half first, saturated at 65,535.

| Column | Meaning |
| --- | --- |
| 365 | Full 32-bit elapsed ms of trophy verification and installation combined. The original timing in 222 still saturates at 65,535 ms. |
| 366 | Low four bits give verification status. Codes 0–7 mean unchecked, identical, absent, different file set or sizes, different content, read failure, unsupported entry and blocked. Bits 4–15 count files matched so far. High half gives verification ms. Launch values can repeat across windows. |
| 367 | With the read marker above, ms waiting on the file cursor and ms in the transfer including guest copies. Scheduling may affect all three intervals. |
| 368 | Sample of the longest full VBlank queue. Bits 14–31 give age in ms. Bits 8–13 give the highest one-based call group bit for the previous recipient if waiting. Low bits 0–7 mean recipient known, found, waiting, suspended, paused, signaled, memory wait and stopped. The previous recipient may differ from the next reader. No ID is uploaded. |
| 369 | Multiport holds limited by a pending graphics dependency and those with sound returning on a watched port in the same slot. |
| 370 | Polling gaps covered after a slot refill and catch-up time used in units of 10 µs. |
| 371 | On shader cache save, low 10 bits give snapshot ms, next 10 quota-check ms and high 12 commit time rounded up in 8 ms units. |
| 372 | Compiled cubemap bindings using temporary views and those differing from the shader's expected dimension. |
| 373 | Interpreter cubemap references and skipped draw clauses with at least one cubemap descriptor. These counters include reflections and other materials. They cannot identify a visible sky defect by themselves. |

#### Automatic timing detail in 1.4.0.14

Read column 220 as an unsigned word. Test the low layout marker with the same `0xfffe00` mask as before. Interpret bits 25–27 only in a full 568-column report with bit 24 set. Missing measurements are unknown. The original audio counters, shader save phases and live cubemap counts take priority.

| Bit of 220 | Meaning when set |
| --- | --- |
| 25 | Column 371 holds the number of event-driven missing blocks covered from queued audio and the number of transitions to silence softened by the mixer, low 16 bits first. Each saturates at 65,535. |
| 26 | Column 372 gives the call mask for PPU threads that entered a new LV2 sleep and then stayed blocked at the same call. Column 373 gives the sleep counts below. This refers to the gap in 212–214, including any replay marker. |
| 27 | Columns 372 and 373 give the number of eligible indexed draw layout checks and exact matches in the window. Bits 26 and 27 are mutually exclusive. |
| 28 | The socket or cellNet channel logged an error. |
| 29 | The HTTP or SSL channel logged an error. |
| 30 | An HTTP or SSL error included the named HTTPS handshake failure or its exact error code. This may be absent if the game only draws a dialog. No destination, certificate or message text is sent. |

For bit 26, each stable thread must have the same LV2 sleep stamp and call for at least three consecutive observations with wait and suspend set and signal clear. The observer compares the first sample to the last successful moving-frame scan within four seconds, then compares adjacent gap samples. Only a change in the stamp identifies a new sleep. An unchanged background poll is excluded from 372. Repeated polling and fixed waits can share a saved program counter.

Column 373 has four six-bit counts, lowest first, capped at 63. They count stable sleeps, stable sleeps with a new stamp since the baseline, stable sleeps with a timeout, and threads with a new stamp since the previous gap sample. Bits 24–29 give the highest one-based call mask bit of a stable sleeper in the first PPU slot, or zero. Bit 31 marks a complete sample. The first slot need not be the thread producing frames. No thread IDs, timestamps or program counters leave the console from this observation.

With both low profile bits of column 288 clear, bit 5 in 306 marks the LBP3 tile trace. Bit 2 in 288 still reports whether tiling is enabled. Bits 0–4 in 306 indicate a 720-row encode, a 720-row decode, a partial tile, a pitch mismatch and an unsupported mipmapped decode. Column 315 counts recorded encodes and decodes since boot, low 16 bits first, capped at 65,535 each. Check these against the visible image and frame times. The counters alone cannot indicate that a rendering defect was corrected.

#### Automatic timing detail in 1.4.0.15

Read column 220 as unsigned. Bit 31 applies to the automatic layouts `0x415600` and `0x415800` under mask `0xfffe00`. When clear, keep the previous interpretation. When set, first save the new measurements from 234, 239 and 241. Then split each of 233, 235 and 240 into low and high 16-bit halves to reconstruct the original pairs (233, 234), (235, 239) and (240, 241). The writer leaves all six values intact and skips this extension if any original exceeds 65,535. Manual trial bins are unchanged.

| Column | Interpretation with bit 31 set |
| --- | --- |
| 234 | Low 16 bits give mixer time restored by the slow refill in 10 µs units. High 16 bits count overlapping matches of changing eight-block phrases, allowing for gain changes. Each half saturates at 65,535. Intentional musical repetition can match too. No samples or signatures are transmitted. |
| 239 and 241 with the LBP3 tile trace | When the low two bits of 288 are clear and bit 5 of 306 is set, 239 counts partial and full background loads for forced 2D atlas requests. Column 241 gives whole MiB of source reads avoided and rejected cached 2D candidates. Each pair is low half first, cumulative from launch, capped at 65,535 per half. More than one candidate can be rejected for a single request. |
| 239 and 241 otherwise | Per-window counts of layout matches that relocated vertex buffers and draws that reused clean descriptor bindings, respectively. These are full 32-bit counters. Relocations are a subset of the matches in 373 when bit 27 is set. |

#### Automatic timing detail in 1.4.0.16

Decode this extension before checking earlier markers. With mask `0xfffe00`, values `0x417600` and `0x417800` in column 220 mark the following automatic window data. Save columns 245, 247, 251 and 253, then unpack 244, 246, 250 and 252 into adjacent low and high 16-bit values to restore the original measurements. Clear bit 13 of column 220 to recover the previous marker, keeping bit 31 and other flags. All measurements stay in the old layout when any original value exceeds 65,535. The two extensions can occur independently. Manual samples retain their previous layout.

| Column | Meaning |
| --- | --- |
| 245 | Four bytes from least to most significant. Shorter group waits, returns with sound during those waits, additional single-writer probes and returns with sound during those probes. Each caps at 255 per window. |
| 247 | Low and high 16-bit counts of frames submitted earlier for new uploads and for sustained dense geometry, respectively. Counts are per window. |
| 251 | With the LBP3 tile trace active, low and high 16-bit counts of direct and other large host color uploads. |
| 253 | With that trace active, low and high 16-bit elapsed milliseconds for those uploads and for temporary texture lookups including hits. Times may overlap. |

Halves saturate at 65,535. Columns 251 and 253 are cumulative from launch when the two low bits of 288 are clear and bit 5 of 306 is set. Compare successive readings from one session. Zero without the trace gives no information about performance. All of these measurements fit in the shorter automatic report.

#### Automatic timing detail in 1.4.0.17

Decode this extension first. Bit 15 in column 220 identifies extra detail when clearing bits 15, 17 and 18 leaves one of the .16 or earlier layout markers under mask `0xfffe00`. Preserve those three bits until the renderer type is known. Save columns 157, 159, 161 and 163, then split 156, 158, 160 and 162 into adjacent low and high 16-bit counts. Clear bits 15, 17 and 18 and decode .16 as usual. If the original eight counts do not fit, they are kept in full without this extension. No manual test bins or active port lanes are replaced.

| Column | Measurement |
| --- | --- |
| 157 | Eight 3-bit counts, low to high, capped at seven per window. List requests, new slot choices, existing slot choices, user cancellations, dialog failures or invalid results, declined confirmations, successful native commits and successful loads with actual data. The last two include fixed and automatic operations. |
| 157 bits 24–31 | Flags for separate PS3 import or export requests, a guest callback reporting no space, failure, broken data, no data or invalid input, and confirmation dialog errors, in that order. Import and export requests do not imply completed transfers. |
| 159 | Low and high 16-bit counts of paced inFamous audio refills and new gaps within four same-port commits of a paced refill. A gap can land in the following window. |
| 161 and 163, type 1 | LBP2 minimum and maximum automatic pipeline limits in the low and high halves of 161. Column 163 is cumulative retirements since renderer startup. |
| 161 and 163, type 2 | LBP3 low and high halves of 161 count reused and newly allocated temporary images. Low and high halves of 163 measure storage and view setup and dynamic refresh in milliseconds. Cumulative from launch. These timers overlap other texture measurements. |
| 161 and 163, type 3 | Frames with a geometry submission moved earlier by the new timing rule, then compiled transform uploads using direct mapping, both per window. |

Renderer type is `(column[220] >> 17) & 3`. Compare cumulative counts only within one launch. All halves saturate at 65,535. The save measurements contain no names, paths or save contents. A slot selection alone cannot establish that a game wrote a save.

#### Automatic timing detail in 1.4.0.18

Decode this extension before .17. Bit 19 of column 220 signals extra automatic detail. With mask `0xfffe00` and bits 13, 15, 17–21 removed, the marker must be `0x415600` or `0x415800`. Type `(column[220] >> 20) & 3` is 1 for the LBP2 pipeline budget, 2 for the LBP3 tile trace or 3 for other windows. Each field listed below occupies the odd column of a pair. Save all odd fields, then split the preceding even columns into their original low and high 16-bit counts. Clear bits 19–21 and decode .17 normally. The original layout wins if any original count exceeds 65,535. Manual bins and active upper ports retain their original layout.

Counts within each field are ordered from least to most significant. Byte and half-word counts saturate. Timers for overlapping work must not be added together.

| Column | Measurement |
| --- | --- |
| 113 | Two 16-bit counts of newly protected inFamous mixer waits and the subset that woke at least 2 ms late. |
| 117 | Two halves. LBP2 refill time recovered in 10 µs units and uncovered whole-mix silence blocks during interruptions of previously audible sound. |
| 119 | Four byte counts for slow reads of 20 ms or more. At least half spent waiting for a mount, write observed over a long mount wait, flush observed over a long mount wait and another foreground read observed. Overlap alone does not prove a cause. |
| 121 | Longest read. Low 16 bits give host transfer ms, next byte gives calls. Bits 24–29 indicate a write, flush, competing read, staged transfer, larger batch and regular read-only HDD handle. The direct timer includes the surrounding checks. |
| 123 | Four byte counts of automatic save commits, candidates before the game filters its list, remaining candidates and autosave rows shown. Listing a slot twice can count twice. No slot contents, names or file paths are included. |
| 127 | Low nibble gives the index of the largest bucket from 183–189. Next nibble repeats the existing game code from 523 for short reports. High 24 bits give the largest count, zero if no errors in those groups. |
| 171, 173 | Packed vertex layout writes and clean sampler resolutions, per window. |
| 175, 177, 179, 181 for type 1 | Launch totals in pairs of halves. Read and link passes in 10 ms units, candidates and unique shader pairs, nearby pair overlaps before and after scheduling, then nearby shared stages including pairs before and after. Overlaps estimate ordering only. |
| 175, 177, 179, 181 for type 2 | Launch totals in pairs of halves. Static hit and miss lookup time and lock wait in ms, background and section recording in ms, misses including bypass and requested backgrounds, then newly eligible direct uploads and their texel MiB. |
| 183 | Storage error bytes for missing file, existing file, I/O or permission or space failure and other storage errors. |
| 185 | Graphics error bytes for program or shader, texture or image, memory and remaining graphics messages. |
| 187, 189 | Previously uncategorized errors in eight byte buckets. Empty channel, loader, virtual memory, system or thread, file operation, unsupported operation, graphics terms and unclassified. These are hints from fixed categories, never raw messages. |

#### Automatic timing detail in 1.4.0.19

Decode this extension first. Column 220 must have bits 23 and 19 set, a nonzero .18 type and the .18 marker after masking off bit 23. Save the odd fields below, then unpack each preceding even field into its original low and high 16-bit counts. Clear bit 23 before decoding .18. If any original count exceeds 65,535 the window retains its older layout. The extension adds no columns. Pairs are listed low half first and saturate at 65,535 per half.

| Column | Measurement |
| --- | --- |
| 109 | Per window, LBP2 audible returns after eight empty blocks and empty blocks covered using the learned pattern. |
| 111 | Per window, inFamous refill commits paced using earned time and gaps immediately following such commits. |
| 129, 131 | Per window, packed multi-stream vertex layout writes and regular uploads that reuse a checked vertex range. |
| 133, 137 for types 1 and 3 | LBP1 effective minimum and maximum pipeline limits in this window, then cumulative retirements at the last sample. Zero when inactive. |
| 141, 143 for types 1 and 3 | Startup read and link wall time in ms, available at the end of each pass. |
| 133, 137 for type 2 | Cumulative LBP3 CPU recording ms per copy group, classified once. Pairs cover groups with format conversion and groups with scaling only, then remaining direct copies and the specialized native path. |
| 141, 143 for type 2 | Cumulative input regions in units of 16 and Vulkan image copy calls saved, then multi-region calls and the subset batched. |
| 145, 147 | Startup pipeline creation calls on link workers and the subset taking at least 50 ms, then total driver ms summed across workers. Concurrent times overlap. |
| 149, 151 | Calls with a pipeline cache handle and peak simultaneous calls, then progress updates presented and their elapsed ms. A handle alone does not establish a cache hit. |
| 153, 155 | Longest startup pipeline call in µs, then progress updates combined and errors classified as unsupported on link workers. |

#### Automatic timing detail in 1.4.0.20

Decode .20 before .19. Column 220 has bits 23 and 19 set, a nonzero .18 type and bit 16 clear. Restoring bit 16 must produce a valid .19 marker. Save the ten new fields in order, then split the immediately preceding column into the original two values, low half first. Set bit 16 and decode .19 normally. A missing .19 extension or an original value above 65,535 keeps the previous layout. Manual bins, active upper ports, row lengths and session IDs are unchanged.

Pairs use low and high 16-bit values and saturate independently. In type 2, fields 274 through 282 are cumulative LBP3 counters for this launch. Other entries are per window. Timers measure elapsed CPU time and may overlap.

| Column | Measurement |
| --- | --- |
| 266 | inFamous extra polling checks paid for by earlier audio delivery and checks returning audible audio. |
| 268 | Gaps with a tagged successor at low reserve and final empty blocks covered by the queued audio. |
| 270, 272 | Accelerated native triangle or restart strip uploads and small LBP3 overlay uploads refreshed after a cache hit. |
| 274, 276 for type 2 | Color and depth conversion regions in units of 16, then input regions accepted in units of 16 and successful batch calls. |
| 280, 282 for type 2 | CPU ms recording accepted batches and all multi-region conversions, then reused images with a changed channel map and additional mask protections. |
| 274, 276 for type 3 | inFamous compressed 2D material lookups and index hits. The live section must pass its normal format, size and memory checks. |
| 280, 282 for type 3 | Eligible inFamous compressed chains staged together and candidates that took the ordinary path, then staged bytes in units of 16 KiB and total levels. |
| 311 | On LBP3 and inFamous texture misses, total ms preparing layouts, upgrading locks and invalidating ranges, then total ms in the CPU upload routine including image creation. |
| 313 | Number of measured texture misses and longest such preparation plus upload in ms. |

## Branches

- `main` is the base for console-tested changes.
- Experimental changes are reviewed and tested on a separate branch.

## Xbox beta 0.1.35.25

The Xbox builds SPU code locally. A cold game cache can use up to about six seconds of speculative compilation for embedded functions, plus time for in-flight work. The full firmware scan stays off. A warm start replays existing per-game records with buffered reads, retaining CRC and analyzer checks. Background workers account for private batches when distributing new blocks.

This build includes the [SPU compilation race fix](https://github.com/RPCS3/rpcs3/pull/20172) and [audio queue checks](https://github.com/RPCS3/rpcs3/commit/e0ab89bfbc82391d1f95695bf25f7a2a4301f392) from upstream RPCS3. It adapts the [SPU function bounds fix](https://github.com/RPCS3/rpcs3/commit/3707d20f22124ab1b43098b1561754fb84436561) for Xbox. The Xbox video decoder uses padded packets, bounded slice threading, direct planar copies when formats match, and repeat-field timing. Its invalid-data recovery still acknowledges input to the guest.

Automatic reports keep the first 19 fields and append eight numeric counters per sample. They count cached SPU functions, successful startup builds, queued and optimized runtime SPU blocks, video packets, decoded pictures, output pictures and decoder errors. These are activity counts. A title using a different decoder can show zero. Early checkpoints are saved about once a second for three minutes. Only recognized failure flags from the last run can supplement an interrupted checkpoint. No raw text leaves the console.

For a hardware comparison, leave the cache intact, run the same intro twice with the stats overlay and check both runs for sustained frame rate, A/V sync and unexpected exits. On an exit, reopen once to deliver the last checkpoint. Performance and stability still need Xbox testing.

## Xbox beta 0.1.35.26

### PS3 Home

Open **Settings > PS3 Home cache**. Quick mode uses lighter LLVM code generation for newly compiled Home code and Home plugins. It reads compatible objects from earlier versions and stores new quick objects under separate names. Games and shared system libraries keep standard optimization. Choose Standard if menu performance regresses. It may need to compile additional code.

Normal startup allows up to six workers by default, subject to hardware, the LLVM thread setting, available jobs and memory. The last Home startup measurement shows PPU setup time, cache reuse and peak active workers. It excludes time spent on later plugins. A fully cached launch may use zero workers. New objects are saved on disk. When memory allows, up to 32 MiB of the new objects are passed directly to the linker during startup.

Extra background preparation is optional. One file is analyzed at a time, using up to two low-priority PPU workers for separate chunks if at least three compiler slots are available. Otherwise it uses one. Leaving this off avoids a long firmware sweep. A plugin can still pause the menu on its first use.

### Performance and local multiplayer

In a game, open the pause menu with **View + Menu**. It shows frame arrivals at the Xbox shell over the first 30 seconds from the first frame and the latest completed window of about five seconds. Loading screens can contribute frames. Pausing and suspending break the time interval. These measurements exclude repeated UI refreshes. They stay on the console. Compare the same point in a game on consecutive runs with the same drive and settings. Check long frame gaps as well as the 30 FPS target.

SPU workers now keep at most one job waiting behind the active job so the profiler can reprioritize other blocks. The video scaler reuses its alpha plane. This build brings over RPCS3 changes for [video buffer validation](https://github.com/RPCS3/rpcs3/commit/1df616a952cafdb6d89813b0deb5cec5abff0614), [PAMF thread ownership](https://github.com/RPCS3/rpcs3/commit/13f4e0d760ddef6b0a920e36fce2282e434ec3a7), [ZCULL synchronization](https://github.com/RPCS3/rpcs3/commit/4ccbf5801cad9844d460d7b5ba35dfa6abfb4ce4), [depth format selection](https://github.com/RPCS3/rpcs3/commit/26c0f450b42c28a9fe745fdfe8ff4246543a36c5) and [Vulkan compiler shutdown](https://github.com/RPCS3/rpcs3/commit/df2dd9c3de730bb9a4044873ab94e6ca0b7de196).

Connect the pads, then open **Settings > Controllers**. Hold RT on each pad to identify its slot. Choose a connected pad to swap with P1 during this session. The default profile maps up to six pads. If an older profile has empty slots, use **Enable unused player slots**. The **Only P1 can open pause** switch restricts the shortcut. Use the game's local join prompt. Multiplayer support depends on the title.

In LittleBigPlanet 1–3, choose a local PS3 profile when a guest joins. For a prompt such as “Select profile for wireless controller 2,” Nexia remembers the choice for the rest of that game. Returning guests use their selected profiles automatically when the game offers them. If one guest disconnects and Xbox supplies a new or missing device ID, the next controller filling that slot can inherit its profile. When several unidentified guests join together, choose their profiles manually. Quitting the game clears the temporary links and leaves saved profile settings alone.

These are experimental Xbox changes. Verify the menu twice, intro playback and two-player controls on hardware before treating them as stable.

## Xbox beta 0.1.35.27

### Game startup and frame pacing

**Settings > Game SPU cache** defaults to **Quick**. Both modes read the existing per-game SPU instructions, validate them and rebuild all valid blocks on the console. Leave the same cache drive connected. No cache wipe or firmware reinstall is required. An empty cache still has the cold preparation allowance described above.

Quick uses lighter LLVM machine code generation during startup, reuses a private pass pipeline per worker, clears analysis results between blocks and builds one dispatch tree per occupied prefix after workers join. The interpreter, live LLVM optimization level, graphics quality, decoder and memory gate are unchanged. **Standard** restores the previous game startup compiler path if a title regresses. Both modes use the same cache format and the same table-based checksum. During play the optimizer registers a burst of SPU work under one profiler lock and compares the live counters directly when choosing the next block.

After exiting a game, the cache menu shows the last successful game SPU setup time in this app session, saved blocks, successful builds and peak simultaneous jobs admitted by the memory gate. The timer includes the cache read, interpreter setup and dispatch work. It excludes PPU preparation and gameplay. New code can still cause pauses on a first visit.

### Stick response

**Settings > Controllers > Stick response** toggles **Responsive** and **Classic** for the stock Xbox stick curves on all six slots. Responsive holds the center steady through 7% of left travel and 8% of right travel. It reaches a 13% output at 14% and 16% respectively. The radial curve keeps full travel and adds no smoothing delay. Custom deadzones and anti-deadzones are preserved. The mode stays on the Xbox across launches. Use Classic for the original response.

### Upstream changes

These are three selected batches of five RPCS3 commits. The Xbox toolchain and renderer stay on their existing versions.

- Batch 1 covers [PSF bounds](https://github.com/RPCS3/rpcs3/commit/66f94a1b616efe0d0c97b2e3f878d67e610ab040), [PSF integer comparisons](https://github.com/RPCS3/rpcs3/commit/73782cb3fae6dbc4a2ba4955129ce507d7e75af2), [partial FIFO packets](https://github.com/RPCS3/rpcs3/commit/c3e2fff0317235aefc84df45f76f372ee220728e), [neutral pad initialization](https://github.com/RPCS3/rpcs3/commit/e61d5eaf0f7135e578a5280b2bb2bd5c8a1c439f), [RSX tile bank](https://github.com/RPCS3/rpcs3/commit/9b8974d32e73c897a5fcd6bdf69413ca7e436b01).
- Batch 2 covers [game data callback timing](https://github.com/RPCS3/rpcs3/commit/006c39a8b5520f3315d720e5782d09929aa769a5), [save flags](https://github.com/RPCS3/rpcs3/commit/3bfac607760d39dcdbe77eb137ab6dbb723b3b36), [ISO parent paths](https://github.com/RPCS3/rpcs3/commit/d264e2f19ff82d8313474549a8e78ae8f03b8060), [empty SPU thread sets](https://github.com/RPCS3/rpcs3/commit/0ca5eb0efe50ec4e8aa07892ab86d57842246eb4), [pending reboot](https://github.com/RPCS3/rpcs3/commit/36b12f94af5aae3a3c4d797b7e463393d368e0cc).
- Batch 3 covers [JPEG output stride](https://github.com/RPCS3/rpcs3/commit/4e670cb0f8fb84f33f2d134f52795c4fce433680), [Zstandard allocation](https://github.com/RPCS3/rpcs3/commit/8382e81c45811cfc894efb692599793f7541b21d), [Zstandard cleanup](https://github.com/RPCS3/rpcs3/commit/a6f13d7e27d3a439a7c57daf287c6d7583770e2e), [Windows directory rename](https://github.com/RPCS3/rpcs3/commit/6ecaa5607ad51159291a82ba78d54fae2fcb8f35), [fragment shader control flow](https://github.com/RPCS3/rpcs3/commit/a997a0fc32ffac901efe1c93314d11c5fd644238).

### Series X checks

Update in place. Compare Quick and Standard on the same drive with the same settings and an already populated cache. Replay the same section twice before comparing. For LittleBigPlanet, check the intro, Pod and first playable level. Repeat for LittleBigPlanet 2 and 3 as available. Use **View + Menu** during the same stretch of gameplay to compare the recent FPS, gaps over 50 ms and longest gap. Check for idle drift, slow walks, direction changes, jumps and a second pad joining. Check that progress saves and reloads. The 30 FPS goal and title compatibility require hardware testing.

## Xbox beta 0.1.35.28

### Stutter when entering new areas

This build includes the Quick SPU startup mode and stick settings above. The Xbox distributes graphics work according to queued and active jobs. Waiting SPU blocks stay eligible for priority changes until a worker is free. The graphics cache writer can delay its snapshot during a burst, up to two minutes between save attempts.

Play through the same scene twice with the same settings and cache drive. After at least five seconds of steady play, hold **View + Menu**. Compare the latest FPS, gaps over 50 ms and longest gap. The same window now counts newly queued SPU blocks and completed graphics or compute pipelines. A pipeline can finish using cached data. Overlap with a long frame is a lead for investigation. The counts alone cannot identify a cause. These extra measurements stay on the console.

### LittleBigPlanet Online

1. Highlight LittleBigPlanet, LittleBigPlanet 2 or LittleBigPlanet 3 under **Games**. Press **Menu**, then choose **Network → LittleBigPlanet Online**. The shortcut recognizes the standard English titles and common editions. Other titles still have the regular network settings.
2. Install the matching game updates in order from the **Install** tab and check that the updated game boots. Keep a backup of your saves and game data.
3. Use **RPCN account** to set up an emulator account. Signing in from that account screen can enable RPCN globally. **Enable RPCN for this game** sets Connected and RPCN only for this title. **Check RPCN login** tests the saved account without changing settings. A successful login confirms RPCN authentication only. Do not enter Sony account credentials.
4. Pick one community server. Scan the [Beacon](https://www.lbpunion.com/beacon/) or [Bonsai](https://docs.lbpbonsai.com/rpcs3.html) guide and follow its registration and Patchwork instructions. Quit Nexia before disconnecting the drive. **Prepare the game drive** shows which dev_hdd0 folder to select in [Refresher](https://github.com/LittleBigRefresh/Refresher/releases) on a computer. Choose its LBP1/2/3 RPCS3 mode. Keep the community server address separate from the RPCN account host.
5. Reconnect the drive before restarting Nexia. Reopen the screen to check the game version and presence of game files, the Patchwork plugin and server file. These checks cannot verify the game patch, update level or live service. Test community level browsing before multiplayer. Follow the chosen provider's instructions again after an update if necessary.

With the Refresher 2.3.4 RPCS3 build of Patchwork 1.3 installed, reopen **LittleBigPlanet Online** and choose **Switch to Beacon** or **Switch to Bonsai**. Nexia recognizes the plugin by SHA-256 and matches the server URL and digest to the two providers’ published settings. It leaves other plugin versions and custom configurations alone. Use **Repair interrupted change** if a drive went offline during a change. Server settings apply to all patched LBP games on that drive. Community progress and account approval are provider-specific. A server switch preserves the join key. The game endpoints use HTTP.

**Set a join key** takes a unique, shared value of 1–15 ASCII letters, digits, hyphens or underscores. Patchwork stores it in readable form on the drive. Share only with trusted players and never use an account password or token. **Remove join key** restores randomized keys. Recheck the community guide after any update to the game, plugin or server configuration.

The community QR codes are static HTTPS addresses. They contain no account or game data. The Xbox does not install Patchwork or sign up for a community service automatically. Neither server is operated by Nexia. Reachability and matchmaking on Series X need hardware testing.

## Xbox beta 0.1.35.29

### Game launches and new scenery

- During a normal LLVM game launch, the compiler can pass fresh PPU objects straight to the linker after saving them. This uses the same 32 MiB allowance and memory checks as Home. Full precompilation, debugging and background work keep their usual path. The game keeps its normal optimization level.
- On repeat launches, preload workers share reads of the same vertex and fragment programs. Each entry owns its bytes. The temporary index retains up to 4 MiB of program data per stage and goes away before pipeline linking. It skips missing, short and misaligned reads. All valid pipelines still go through the regular compilation step.
- While playing, an asynchronous graphics worker makes a finished pipeline available before saving its inputs. A small per-session index avoids repeated file checks for the same shader and size. It checks the file again after 63 hits and retries failed writes. A synchronous compilation still waits for its own cache write.

### Five RPCS3 graphics backports

- [Preserve non-finite fragment constants](https://github.com/RPCS3/rpcs3/commit/ea602f81f0ba5fc8f1628c50f6a5d055628abd4f)
- [Detect 8-bit framebuffers](https://github.com/RPCS3/rpcs3/commit/94dbb7b5858a52fce4ea69c9ca7b7bb49223d157)
- [Keep fragment output inputs through register annotation](https://github.com/RPCS3/rpcs3/commit/e4375a5f2eff045488e43c148e5e5da41c95e215)
- [Correct source and destination register precision](https://github.com/RPCS3/rpcs3/commit/0b3bf15d6dbd7b27e0bb69893ff312d1467d67ab)
- [Use the matching programmable blend flag](https://github.com/RPCS3/rpcs3/commit/c05ef180e787fa162ff0506231bafb5f69d53748)

### Series X test

Keep the same cache drive and settings. Time the game from launch to the first interactive scene twice, without clearing caches. For LittleBigPlanet, use the Pod. Enter a new area and then replay the same route. Hold **View + Menu** immediately after each pass to compare the latest five seconds of gameplay, especially gaps over 50 ms, longest gap, FPS and new pipelines. Check the intro and effects for visual changes. A faster repeat pass can also come from an already warm cache. Compare the same populated cache on both builds when measuring a version change.

## Xbox beta 0.1.35.30

### Gameplay and frame delivery

**Settings > Game SPU cache > Gameplay** uses full LLVM optimization for saved game code while keeping the shared compiler setup and batched dispatch from Quick. This is the default on new installs and upgrades from Quick. An existing Standard selection stays on Standard. A launch can take longer with Gameplay. Select Quick for lighter startup compilation or Standard for the original unbatched path. Changes take effect on the next game launch. All three modes read the same cache.

The frame copy worker now waits for the GPU to finish the current image and sends it to the Xbox shell immediately. Previously it needed another game frame before it could start. The renderer keeps one copy in flight and waits before reusing its buffer. A failed GPU wait skips the readback. For a comparison, an empty `LocalState/sync_present_copy` file retains the earlier synchronous path. Restart the app after adding or removing this file.

When the graphics pipeline cache is over budget, the renderer records when a pipeline could next become eligible for eviction. It can skip full scans until then. The default 512-pipeline budget and ten-second idle threshold are unchanged.

### Upstream changes

This build includes ten selected changes from RPCS3 through December 9. The Xbox port still uses its own Vulkan integration and toolchain.

- [Guest memory cleanup](https://github.com/RPCS3/rpcs3/commit/a90588e7ee8dc10aeaaa9441df674edd48d0d271), [video format pointer](https://github.com/RPCS3/rpcs3/commit/0cf5fa5777a88597a754643abf9629fbf2804a0f), [game data status](https://github.com/RPCS3/rpcs3/commit/46be76f751026674bd5dd0b0842ab9d9656c5538), [parallel patch application](https://github.com/RPCS3/rpcs3/commit/67d376314e61f6505b59cbe63734dacbac8528b4) and [serialization buffer reuse](https://github.com/RPCS3/rpcs3/commit/df28607d0bab0a298fc35bc07bbe7d40e01e7e38).
- [Vulkan adapter fallback](https://github.com/RPCS3/rpcs3/commit/37ef930888784724fbf59a77efe4139c2ef523af), [3D texture scale](https://github.com/RPCS3/rpcs3/commit/10714e5f6158ae72c1cd444dda3d524ce29b156b) with the Xbox cubemap fallback, [fragment interpreter branches](https://github.com/RPCS3/rpcs3/commit/746c8b694fefc7bf654f77dc5abcabbcd24eaaad) and [loops](https://github.com/RPCS3/rpcs3/commit/07fc5bc0117c754782df3bf52bb89802b9e55d75), plus only the shared [SPU stop notification](https://github.com/RPCS3/rpcs3/commit/b42e424bfda29b12c35a9f7f704d5a4edb304e01) from the ARM64 update. The default shader mode remains the asynchronous recompiler.

### Comparing builds on Xbox

Keep the game update, cache drive and graphics settings fixed. In LittleBigPlanet, replay the same section of a story level twice after visiting the Pod. Hold **View + Menu** during the same stretch of steady play on each run. Check the picture during pauses, scene transitions and after restarting the game. Compare Quick on .29 and .30 first, then repeat on .30 with Gameplay.

The pause menu shows the last completed window of about five seconds. Compare gaps over 50 ms and the longest gap alongside FPS. **GPU fence** and **Frame copy** show the readback wait and the copy into the shell for the frame ending that longest gap. They can overlap other work. They do not cover the whole rendering process. SPU jobs queued and pipelines completed cover the full window. The extra timings stay on the console. Hardware tests are needed to measure the effect on gameplay.

## Xbox beta 0.1.35.31

### Speech, music and frame pacing

**Settings > Audio buffer length** now defaults to 100 ms. On the first launch this replaces the old global 34 ms value when buffering is enabled, including a manually selected 34 ms. Other values, per-game overrides, disabled buffering and time stretching preferences are preserved. A larger reserve adds sound delay. Try 75 ms if you hear a delay or 150 ms if you still hear gaps and the pause menu shows a shortage. You can return to 34 ms. The mixer gives a silent port less time to hold back ready audio on other ports. The XAudio2 backend retains each submitted buffer until playback releases it and fades the edges of short callbacks.

**Settings > Xbox output** defaults to 720p in the XAML shell. This cuts the final BGRA transfer from 8,294,400 to 3,686,400 bytes per frame and uploads directly to the display buffer. The internal resolution setting stays the same. The image may look softer. Select 1080p and restart Nexia to use the previous path. The legacy shell stays at 1080p. The Xbox Vulkan renderer checks only outstanding primary command buffers for cleanup, and the background RSX sampler runs less often.

The host tests model an initially full audio reserve, a 48 kHz producer with 256-sample blocks and a 10 ms output callback. A simulated 121.2 ms interruption produced 92 ms of missing output at 34 ms and 26 ms at 100 ms. The command-buffer test compared 24,000 queue switches with variable completion delays and identical outstanding work. It visited 101,608 candidates versus 12,264,000 previously. These results cover isolated components. Xbox gameplay, multi-controller load and audio latency still need console measurements.

For a repeatable comparison, replay the same tutorial section with warm caches and the same players. Compare the number of gaps over 50 ms per minute, p95/p99 frame times and audio shortage per minute. The pause menu shows a five-second sample and the worst interval in it. A long submit gap points to work before delivery. RSX idle can include deliberate waiting. CPU and GPU timings can overlap. Audio short measures unfilled output time before fading. A decoded track can still be silent even when that counter is zero.

### Private reports

**Settings > Crash reports** shows Paired or Local only. Pairing is optional. Paired installations, including existing pairings, automatically send numeric summaries of all games to the owner's private inbox. Use Disconnect to stop and clear pending gameplay summaries. Unpaired installations have no gameplay uploads. The four supported game labels are visible in the private inbox. Raw logs, recordings, images, title text, serials, save data, usernames and paths are excluded. Reports contain a random per-report ID, build number and counters. The background monitor can queue four gameplay summaries separately from eight incident reports while offline.

The first window ends after 30 seconds of game frames. Additional windows end after five minutes of active frames, at a pause with 30 or more new seconds, or on normal stop with at least five new seconds. Pauses are excluded. A hard exit may lose an unfinished window. Format 7 contains one row of 30 unsigned integers and zero fault flags and GPU error.

| Zero-based fields | Meaning in order |
| --- | --- |
| 0–6 | Elapsed ms, frame intervals, gaps over 50 and 100 ms, p95 and p99 rounded up to ms (capped at 1000), longest interval in µs |
| 7–8 | Last sampled memory use and limit in MiB |
| 9–14 | Worst interval in µs for submit spacing, RSX idle, renderer fence waits, queue submissions, final frame fence and shell copy |
| 15–16 | Completed pipelines and queued SPU jobs |
| 17–20 | XAudio requested ms, unfilled µs, short callbacks and rejected requests |
| 21–23 | Mixed, untouched and partially untouched guest blocks. Untouched blocks can be intentional silence |
| 24–26 | Audio target ms (0 when disabled), time stretching flag and display height |
| 27–28 | Intervals over 50 ms with short callbacks and with pipeline completions. These indicate overlap only |
| 29 | Window ending at first 30 seconds (1), regular interval (2), pause (3) or stop (4) |

## Xbox beta 0.1.35.32

### Local PS3 profiles

Update in place and keep the same storage drive. In 0.1.35.34 and later, open **Settings > Profiles > Rename profile** and choose the original user (00000001) to change its name without moving any data. New names use 3–16 letters A–Z or a–z, digits, hyphens or underscores. To start with separate saves, pick **Player 1 > Create profile**. Each player has a real local PS3 user folder under `dev_hdd0/home`, including their savedata, trophies and licenses. Installing a license uses the selected Player 1. New accounts start empty. Assignments are stored beside dev_hdd0 in `nexia-players-v1`. If the selected owner becomes unavailable, check the drive and select the correct Player 1 before launching.

In any game in the Xbox XAML shell, press **View + Menu > Profiles**. Hold RT to identify each controller. Assign Players 2–4, or choose Guest to remove a binding. Assignments follow the controller slots across launches. A second player pressing Start can highlight their user for the next eight seconds if a game opens the native PS3 user list, offers that user and leaves focus unspecified. Confirm the choice in the game. A slot alone cannot make a game save for a second user.

Open **View + Menu → Saved Data Utility (PS3)** while playing. **Save game now (Save State)** captures the current game for the running profile. The game can advance briefly to reach a safe point and normally restarts from that snapshot. **Load a save state** appears when states exist. Choose a dated entry and confirm. Some games and videos cannot be captured reliably. Continue using in-game saves.

**Back up PS3 save data** makes a verified copy of a completed native save. It cannot force a checkpoint or capture unsaved progress. Folders for the current title ID appear first when they match. The folder ID identifies a save even when titles look identical. Backups live under `nexia-saves/<user>/<folder>/<number>` next to `dev_hdd0`, on the same drive. They protect against overwriting a save. Keep a separate copy for drive failure.

Quit to Games and open **Settings → Profiles → Saved Data Utility (PS3)** to manage any local profile. Select the profile, choose **Restore a backup**, then select and confirm the slot. Nexia moves an existing live save to a new numbered backup first. Completed backups stay available after restore. Only flat PS3 save directories with matching PARAM.SFO metadata and supported file names are listed. Dates show the game's saved file times in UTC.

Games decide when to save. The pause menu counts completed PS3 savedata writes this run. A game may store several saves in one folder or use its own filesystem. Player 1 changes during play apply only after quitting to Games and launching again. Restart keeps the current owner. New users have separate save state directories. The first user's old states stay in place.

The selected username supplies PS3 user lookups, the local nickname and the simulated online display name. A title may display a saved character name or an online ID. Renaming keeps the same numeric user, existing account IDs and real RPCN identity. Profile names, controller assignments and saves stay out of diagnostic reports.

### Audio and frame timing

**Settings > Audio recovery** defaults to the LittleBigPlanet platform trilogy. Choose All games to try other titles, or Off to compare the standard mixer. Recovery requires buffering of at least 75 ms and yields to manual time stretching. It gives a late block another chance after a quiet stream resumes. SoundTouch temporarily lowers tempo by up to 12% while preserving pitch when the queue runs low. After 8 ms of cumulative unfilled output, a shorter target rises to 150 ms for the session. Longer settings stay unchanged. This may add audible delay or tempo changes and cannot restore missing source audio. The pause menu shows the current target as Adaptive when active.

Detailed graphics thread sampling is opt-in with a LocalState/rsx_trace file. Normal pause counters and optional paired summaries remain available. For a repeatable comparison, press **View + Menu > 30-second test** at the same point in a level. Play for 30 active seconds and pause again to see the result. Do two warm runs with the same players and settings. Compare gaps over 50 ms and audio shortage alongside FPS. The same menu works during PS3 system menu testing. A paired console sends the completed test as format 7 with field 29 set to 5. Paused time is excluded. An incomplete run can still end as an ordinary stop report. No game title is transmitted. Compare runs of the same scene separately from startup and system menus.

## Xbox beta 0.1.35.33

### PS3 certificate loading

This hotfix addresses a loading crash reported as `Function aborted: cellSslCertificateLoader`. Update in place with the same drive. Keep the firmware, profiles and compiled caches. Launch the same game with the same settings. Check whether it reaches the title screen and the first interactive section. Only then use **View + Menu → 30-second test** to compare audio and frame pacing.

The PS3 certificate loader now counts requested firmware files without reading their contents during size queries. It preserves the normal certificate order, reads binary data into a bounded temporary bundle, checks the supplied capacity and uses the emulator's checked memory writes. A zero or short destination cannot trigger a large clear or partial copy. Empty selections need no copy. An unavailable set, incomplete read or unwritable destination returns a PS3 error. No replacement trust roots are supplied. Network certificate checks and the Xbox connection to the diagnostics service are unchanged.

Paired reports can now identify a certificate loader abort (4096) or a guest access violation (8192). The additional flags below are cumulative outcomes since boot. They can appear in ordinary gameplay reports as well as incidents. A title can make several calls. A rejected request can be followed by a successful copy. These flags do not include certificate bytes, addresses, paths or user information.

| Flag | Outcome |
| ---: | --- |
| 16384 | Size returned |
| 32768 | Bundle copied |
| 65536 | Empty selection |
| 131072 | None of the requested certificates were available |
| 262144 | Read failed or bundle exceeded the size limit |
| 524288 | Missing or zero-length output |
| 1048576 | Buffer too short |
| 2097152 | Guest destination unavailable |

The host tests cover size queries, certificate ordering, exact fits, missing files, empty requests, a file growing after the size query, short reads, invalid destinations and guard bytes around the output. They cannot determine which arguments a particular game passed on a console. Existing audio recovery and profile behavior are unchanged.

## Xbox beta 0.1.35.34

### Choose names and correct player mix-ups

Open **Settings > Profiles**, or hold **View + Menu** for a second during a game and select **Profiles**. Hold **RT** on a controller to see its player number.

| What you want to do | How it works |
| --- | --- |
| Give a friend their own profile | Choose their player number, then **Create profile**. Use 3–16 letters, digits, underscores or hyphens. |
| Change any name | Select **Rename profile** and pick the user, even if they have no controller assigned. You can also select an assigned player and choose **Rename**. |
| Remember who belongs in each slot | Choose a player and select **Use** for an available profile or **Swap profiles with** for another assigned player. The game drive remembers the assignments. **Guest** clears a secondary slot. |
| Fix who controls each character right now | Choose a player, **Swap controllers**, then the other controller. This exchanges the two connected pads for this session. Names, save folders and assignments stay in place. |

Renaming only updates the local username. New nickname and simulated display-name lookups see the change. Games that cache a name may need a rejoin or relaunch. RPCN identity and game-specific character names stay unchanged.

**Player 1 owns the current session's saves.** Changes to Player 1 take effect after quitting to Games and launching again. Restart keeps the current owner. In games that offer the PS3 user picker, press Start on a secondary pad and confirm the highlighted account. Each game decides whether additional players can save separately.

### If the game returns to Games after caching

Update in place with the same game drive. Launch LittleBigPlanet normally. If the app cannot read any PS3 certificate files, choose **Repair and play**. It checks a saved PS3 firmware 4.93 copy first when available. Otherwise it offers the official PlayStation download (about 197 MiB). Confirming replaces the installed firmware. Both paths verify the full package against the pinned SHA-256. The app checks for firmware and readable certificate files again before starting the game. To use your own PS3UPDAT.PUP, cancel and use **Install**.

If a game closes after requesting missing certificates without a successful size query or copy, **Repair firmware** checks the requested selection after installation. Relaunch from Games. Certificate selection stays in memory on the Xbox. The installer leaves saved games, local profiles and compiled caches in place.

To check on console, reach the first playable scene, hold RT on two controllers, swap them and verify that the characters respond to the intended pads. Rename a secondary profile and rejoin. Let the game save, quit to Games, relaunch and verify the same Player 1 progress. Host tests cover the profile files, controller slots and certificate selections. Actual game and multiplayer behavior still need Xbox testing.

## Xbox beta 0.1.35.35

### Measuring the 50 ms goal

In LittleBigPlanet 1–3, **Settings → LBP frame pacing** defaults to **Responsive**. The RSX thread checks for deferred work after an idle sleep. Pending reports can also request another check every 100 µs while the FIFO is idle. On supported CPUs the short wait for new commands can end when the producer updates PUT. The normal OS backoff resumes after 1 ms. Up to two short PPU sleeps can use hardware timing for deadlines from 501 through 1100 µs at the default margin. Explicit sleep tuning and guest deadlines remain in effect.

Use **Standard** to compare against the previous timing behavior. Stop the game and launch it again after changing the setting. Other games retain the previous timing behavior. Existing profiles, saves, audio options, and paired reporting settings carry forward.

1. Load a level and let the startup work finish. Pick the same scene, route and player count for both passes.
2. Pause, select **30-second test**, play for 30 seconds, then pause to read the result. This is a separate measurement from **First 30 s**.
3. Compare **Max**, gaps over 50 ms, gaps over 100 ms, FPS and missing audio. Repeat each mode to check for occasional spikes. A pass requires every measured game frame interval to be at most 50.000 ms. Repeated displays of the same image do not count as new game frames. The target is a test criterion. Hardware results will vary.

### Paired performance reports

Gameplay rows keep the existing 30 counters and append 12 numbers. The first seven record the pacing mode (1 for Responsive), FIFO idle, jump-to-self wait, semaphore wait, longest file read of 2 ms or more completed during the worst interval, extra RSX checks and how many had pending reports. The next four count over-50 ms intervals with at least half their time in FIFO or jump waits, at least half in semaphore waits, a completed read of 20 ms or more, or an untouched audio block. The last value sums the time beyond 50 ms across all late intervals. Durations here are in microseconds. These timings can overlap, and a concurrent read or quiet audio block does not establish a cause. No filenames, profile names, game titles, audio or save contents are added. Older queued reports are accepted.

## Xbox beta 0.1.35.36

### LittleBigPlanet synchronization

The previous timing experiment has been removed. Both modes now use the earlier PPU timer and idle FIFO behavior. **Settings → LBP frame pacing** offers **Low latency** by default for LittleBigPlanet 1–3. A saved **Standard** choice still selects the original behavior. Other titles keep the standard wait policy.

In Low latency mode the renderer checks the actual PS3 semaphore again after handling graphics work. If the label was updated during that call, the renderer can continue immediately. A display request, a Vulkan flush or a completed SPU transfer overlapping the watched label can wake a sleeping renderer. The wake is a request to recheck the signal. The renderer always checks the label again. Ordinary guest writes still have a timed fallback. Supported CPUs can monitor a guest-written label briefly after the first millisecond, with a shared budget for these extra checks. The app preserves the driver timeout, pause, stop and context shutdown checks.

For a comparison, stop the game after changing modes and launch the same level again. After caching, hold **View + Menu** and choose **30-second test**. Play the same route with the same player count, then pause. Compare **Max**, the counts over 50 and 100 ms, FPS and missing audio. The first 30 seconds of startup are separate. The target remains zero frame gaps over 50.000 ms. These changes need testing on Xbox.

**Sync max** is the largest total semaphore time in any measured frame. **Single** is the longest individual wait segment. The count over 30 ms uses the total for each frame. A frame at exactly 30.000 ms of sync meets the sync goal. No timeout is shortened to force a pass.

### Reading a paired report

The Xbox still sends only numbers and the existing report identifiers. The two retired FIFO check counters are zero. Pacing mode 1 now denotes Low latency. The 18 appended counters cover the following measurements.

- For the longest interval, the number of semaphore wait segments, longest segment, time waiting for the flip label, renderer service time, total timed sleep, number of timed sleeps and longest timed sleep.
- Counts of late intervals where at least half was spent in a single wait, a flip wait, a renderer callback or timed sleep. These categories overlap.
- Counts of sleeps that observed a renderer notification and waits that saw the required value after servicing the renderer, plus whether hardware monitoring was available during any wait.
- Maximum total semaphore time per frame, maximum individual segment, number of frames with over 30 ms of synchronization, and completed SPU writes that overlapped the watched label.

Durations are in microseconds. A renderer callback can itself submit an image. In that case the wait is split at submission so time already measured does not carry over to the following frame. No semaphore addresses, values, game data or filenames are sent. Older queued reports remain supported.

## Xbox beta 0.1.35.37

### LittleBigPlanet graphics and audio

**Settings → LBP frame pacing → Low latency** keeps the resolution, filtering, effects and game frame rate settings you selected. This mode is on by default in the three PS3 platformers. **Standard** switches off these graphics changes and the targeted wake-ups from .36. Stop and relaunch the game after switching.

- When the game already supplies a full-screen, single-sample BGRA image matching the output, the Xbox renderer can read it directly into the existing frame buffer. This removes an intermediate full-screen blit. Scaling, color correction, stereo, overlays, FSR and captures keep the original path. Both paths wait for the graphics fence before showing the frame.
- A readback wait above 30 ms lets the renderer send finished work to the GPU at a render target change while it prepares the next part of the frame. This lasts up to eight frames after a slow readback. Each early submission requires at least 96 draws and 4 ms of recording since the first draw in the pending batch. There are at most two per frame. Active queries keep their usual ordering.
- With **Audio recovery**, the mixer tracks which audio ports the game filled last period. When one goes missing and at least 50 ms of sound is queued, the mixer can check again until 2.5 periods have elapsed since the previous block (about 13.3 ms total at 48 kHz). A port that stays quiet loses that extra allowance. Audio callbacks never wait for the game.

### Test the same part of the level

After caching, hold **View + Menu** and choose **30-second test** just before the customization narration. Play through the same lines with the same number of players. Pause again to read the result. **Max** measures the worst gap between delivered game frames. The targets remain 50 ms or less per frame and 30 ms or less for **Sync max**. **Fence** is the longest readback wait in the test. **Late** counts gaps over 50 ms where that wait covered at least half the interval. **Direct** counts avoided blits and **Early** counts early submissions. Zero means that path did not trigger. Listen for missing words and music as well. A full Xbox audio queue can contain silence.

### Paired diagnostics

The existing opt-in gameplay report appends 18 numbers to the .36 layout. In order these measure internal scale percent, fence-heavy late frames, waits over 50 ms, maximum and total fence time in microseconds, peak sampled Vulkan allocation and budget in MiB, proactive texture cache trims and their total time in microseconds, peak sampled app usage in MiB and its sample count, direct transfers, early submissions, completed draw groups, blocks where a late port returned, blocks given extra time, very quiet mixed blocks and frames with early submissions. Peak samples can miss short spikes. The GPU allocation uses part of the app budget. Timing categories can overlap. The report includes no audio, images, profile names or game files.

## Xbox beta 0.1.35.38

### LittleBigPlanet tutorial timing

Update in place to keep your profiles, game data and report pairing. Keep **LBP frame pacing → Low latency** and **Audio recovery → LittleBigPlanet** selected. Leave manual time stretching off for adaptive recovery. Stop the game and relaunch after changing these settings.

- LittleBigPlanet 1–3 can now send completed graphics work to the GPU during a game synchronization wait. This requires 32 pending draws and 1 ms of waiting. It can happen once per frame and shares the existing limit of two early submissions. Active queries, conditional draws, flip waits and unfinished draws are excluded.
- The renderer watches for SPU writes from the beginning of the wait. It yields sooner on a repeated SPU label with the default sleep setting. A recent writer can briefly monitor a reservation before sleeping, up to 16 checks of 30 microseconds per 33 ms per worker. Required game values and graphics fences are still checked. **Standard** turns these changes off.
- The Xbox frame copier can use two of the existing three images during a slow GPU readback. The renderer can prepare the next frame while the worker checks the earlier fences in order. No image is reused before the copy finishes. A failed fence stops later copies until the swapchain is rebuilt. An extra frame in flight can increase input latency under load. **Standard** retains a single outstanding readback.
- A larger source image with padding can use the direct path when its visible rectangle matches the full output pixel for pixel. Both BGRA8 and RGBA8 UNORM are supported. The shell swaps the red and blue channels for RGBA during the existing copy. Calibration, overlays, stereo, scaling and capture still use the compositor. Resolution and effects settings stay unchanged.
- The ATRAC3+ decoder incorporates RPCS3’s [host state separation](https://github.com/RPCS3/rpcs3/commit/3514b821a71b1c92f11b722d09ce1d4e7cc6e697), [channel and frame bounds checks](https://github.com/RPCS3/rpcs3/commit/c2e7c03a2a6693c9350368b5908052929e93d1e0) and [decoder layout follow-up](https://github.com/RPCS3/rpcs3/commit/1808e241d7b1bfb1c521e392b4c51a7d5494e9ca). The Xbox reports do not identify the codec used by a given game.
- Xbox port volume now ramps in the requested direction. Adaptive audio checks fresh front-channel data, smooths tempo changes and keeps the mix close to its normal 256-sample period. A missing stream gets up to 1 ms past its normal deadline with 50 ms in reserve. A miss suspends these extra waits for 32 blocks. When all streams are untouched, up to three blocks may draw on buffered sound while keeping at least 50 ms queued. Explicit silence still mixes normally. The mixer cannot reconstruct speech the game never supplied.

After caching, start **View + Menu → 30-second test** just before the narrator explains customization. Repeat the same route with the same players for a comparison. Check FPS, gaps over 50 ms, Max, Sync max and how the speech and music sound. A zero audio shortfall means the Xbox output received samples. Those samples may still contain silence. The 50 ms frame and 30 ms synchronization goals are measured without clipping long waits.

### Optional performance reports

With reporting enabled, gameplay summaries append 18 numbers to the 78 fields from .37. Older queued reports are accepted.

- Waits with an observed SPU write, maximum time before and after the first overlapping write in microseconds, counts above 30 ms before and 1 ms after, reservation checks and changes seen. A write may overlap the label without satisfying it. Time after a write includes any further game work.
- Frames with a graphics submission during a wait, direct reads from padded sources and combined fallback flags (1 calibration or stereo, 2 format, 4 effects or capture, 8 rectangle, 16 multisampling, 32 no source).
- Empty periods covered by the reserve, volume fade requests, mixed periods with fresh front-only data and mixer intervals of at least 10 ms.
- Frames submitted with an earlier copy outstanding, maximum and total time in the handoff to the copier in microseconds, and direct RGBA copies. A queued frame can arrive close to the previous frame when a stall clears. Measurements reflect delivery to the shell, which can present only the most recent image at each refresh.

Reports contain counts and timings. No label addresses, profile names, voice recordings or game content are included.

## Xbox beta 0.1.35.39

### Tutorial speech and frame pacing

Update in place to keep profiles, saves and report pairing. In **Settings**, keep **LBP frame pacing → Low latency** and **Audio recovery → LittleBigPlanet**. Keep manual time stretching off to use adaptive recovery. Changes to these settings take effect at the next game launch.

- After a pause the Xbox primes the mixer to its learned playable depth, including the time SoundTouch needs before returning samples. A mixer interruption of at least 30 ms can now raise the target to 150 ms before the first dropout. A larger reserve can add audio delay. Larger manually configured buffers keep their target.
- The mixer spreads a late wake over subsequent periods while sound is available, retaining at most ten periods of missed time. It still advances and notifies the game once per block. A recently active stream keeps its ordinary deadline. Repeated unsuccessful extra waits back off. With enough reserve, up to six completely untouched blocks can draw on buffered sound. Deliberately written silence still plays. Missing dialogue cannot be reconstructed.
- In LittleBigPlanet 1–3, a small SPU memory transfer during a renderer wait can now wake SPUs waiting on the affected memory line. A recent signal writer can make further short hardware checks when its previous ones saw changes, up to 24 checks of 30 microseconds per 33 ms per worker. The renderer remembers up to eight recently observed labels for 250 ms, including alternating labels. A missed write clears that hint. Wakes always recheck guest data. **Standard** disables these pacing changes. Resolution, effects, frame limits and required graphics fences are unchanged.

After caching, use **View + Menu → 30-second test** just before the customization narration. Compare the same section with the same players. Check **Max** against 50 ms and **Sync max** against 30 ms. Listen for skipped words, music dropouts or sound trailing the picture. The output counter alone cannot distinguish every audible problem.

### Optional report fields

The gameplay summary appends eight values to the 96 fields from .38. In order, they count active mixer blocks with less than 30 ms queued, mixer intervals of at least 30 ms, total time beyond the nominal period for intervals of at least 10 ms (microseconds), mixes scheduled with catch-up, reservation wake notifications from SPU transfers, waits on recently learned labels, those waits with another observed write, and frame gaps over 50 ms sharing a delivery interval with a mixer interruption of at least 30 ms. Coincidence does not establish causation. The report contains no audio samples, guest addresses, profile names or game files. Older queued reports remain readable.

## Xbox beta 0.1.35.40

Install over the existing app on the same drive to retain saves, profiles and report pairing. For LittleBigPlanet 1–3, use **Settings → LBP frame pacing → Low latency** and **Audio recovery → LittleBigPlanet** with manual time stretching off. Relaunch the game after changing settings. Resolution, effects and frame limits are unchanged.

- The Xbox shell leaves detailed memory tracing off during normal use. This avoids shared counter updates on every C++ allocation and release, individual Direct3D object tracking and periodic address-space scans. Memory budgets, the memory trend log, crash reporting and heap corruption checks still run. For local debugging, create an empty `LocalState/detailed_memory` file and restart the app. Caller totals cover allocations made after the switch is read. A bounded lookup groups overflow under "other".
- In Low latency mode, a changed PPU conditional store can notify a waiting SPU immediately when its full cache line matches and the renderer is awaiting a game signal. The worker still checks guest data. A hidden message or cursor manager can now stay registered without forcing a second full-frame transfer. Visible and unknown overlays, captures, scaling and calibration retain the compositor. **Standard** disables both changes.
- With audio recovery enabled, the mixer can repay up to 18 late periods. Below three quarters of the target reserve, a completely written block can advance by up to an extra sixth of a period. This can temporarily increase mixer work after a stall. The buffer target and pitch limits are unchanged. Before clearing an apparently empty block, the mixer checks for samples between its normal markers. Audio the game never produces cannot be restored.

After caching, run **View + Menu → 30-second test** just before the customization narration with the same player count. Check the number of gaps over 50 ms, **Max**, **Sync max** and **Audio short**. Listen for skipped words and music breaks. Compare a repeat pass through the same section. The goals remain a 50 ms maximum gap and 30 ms maximum sync time.

### Optional .40 report fields

The 104 existing fields are followed by four counts, in order. They record PPU notifications brought forward, blocks with audio outside the normal markers that would have been discarded, complete blocks scheduled for faster refill and direct copies made with only hidden message or cursor overlays present. Older queued reports remain readable. These counters contain no audio, images, addresses or profile names.

## Xbox beta 0.1.35.41

Install the update over the existing app on the same drive to keep your profiles, saves, caches and report pairing. For LittleBigPlanet 1–3, keep **LBP frame pacing → Low latency** and **Audio recovery → LittleBigPlanet** selected with manual time stretching off. Restart the game after changing a setting.

### Narration and timing

- While the renderer waits for a game signal, the mixer can recheck a recently active stream for up to one extra block before clearing it. If another stream is playing, the extension is limited to half a block. This check requires a healthy reserve and has a 16-block cooldown. It never runs on the device callback.
- When the game leaves an entire block untouched, recovery can use up to 18 blocks of queued sound in one burst, about 96 ms at 48 kHz. It keeps at least 50 ms in reserve at the decision point. The guest read position and MIX events still advance. Silence written by the game is played normally. The mixer cannot recreate words that the game never supplies.
- Four consecutive covered blocks can raise the rolling target to 150 ms, as an interruption could in .40. This can add audio latency. Only longer gaps earn extra refill time and only complete blocks can use it. A full guest MIX event queue suspends accelerated scheduling for eight periods.
- While a non-flip signal is pending, a changed liblv2 store or SPURS workload update can wake a matching worker. A worker woken by a changed reservation can earn a short hardware check within the existing budget of 24 checks of up to 30 microseconds per worker per 33.3 ms. Workers still verify guest data and the renderer still waits for the actual signal. **Standard** disables these scheduling changes. Graphics quality and frame limits are unchanged.

After caching, choose **View + Menu → 30-second test** just before the customization narration. Keep the same player count. Listen for missing words, a music gap at the same instant and delayed sound after the line. Compare **Max**, gaps above 50 ms, gaps above 100 ms, **Sync max** and **Audio short** on the same route. The goals are a maximum frame gap of 50 ms and Sync max of 30 ms. Zero host shortfall can coexist with missing game audio.

### Optional .41 report fields

Paired reports append eight numeric measurements to the 108 existing fields. In order, they record silence blocks added after exhausting coverage, longest consecutive untouched run, longest consecutive very quiet mix, blocks given extra time during a signal wait, blocks where a waiting stream arrived, full MIX queue responses, SPURS workload notifications and worker probe credits. Runs count 256-sample blocks and may start before the window. A quiet mix can be intentional. These measurements contain no audio, profile names, memory addresses or game files. Older reports remain readable.

## Xbox beta 0.1.35.42

Install over .41 on the same drive to retain saves, profiles, caches and report pairing. For LittleBigPlanet 1–3 use **LBP frame pacing → Low latency**, **Audio recovery → LittleBigPlanet** and leave manual time stretching off. Restart the game after changing settings.

### Keeping late streams in order

- During a pending game signal, the mixer can keep the current slot open for a recently active stream. At 48 kHz the extra check window is about 21 ms if another stream is playing or 43 ms if all streams are late. Poll timing depends on the host scheduler. A signal release shortens the remaining window to half a block. This can delay the next MIX event, so the mixer limits the wait to one slot and keeps the 16-block cooldown.
- The mixer looks ahead at the audio markers without moving the read position. It lets playback proceed if the late channel already has another block ready, a writer is about to wrap around, or the event queue is full. It ends the extra wait as the playback reserve runs down. The most aggressive refill step normally requires a second slot ready on every port. A low output reserve can still trigger emergency refill.
- The existing maximum of 96 ms of reserve coverage for entirely untouched blocks is unchanged. There is no new mixing, recording or waiting on the XAudio callback. A missing word can be preserved only if the game supplies the samples in time.
- Low latency mode can try one more hardware monitor after two successful handoffs on the same SPU reservation line. Repeated misses shorten future checks. The limit remains 24 checks of up to 30 microseconds per worker per 33.3 ms. Guest synchronization, resolution, effects and frame limits remain in place.

After caching, start **View + Menu → 30-second test** just before the customization narration with the same player count. Listen for whether sentences finish, whether the music continues underneath and whether the voice lags behind the prompts. Check **Max** and **Sync max** against the 50 ms and 30 ms targets. Audio short measures what the device could not pull from the queue. It cannot tell whether the narrator was present in the mix.

### Optional .42 report fields

Eight numeric fields follow the existing 116. They count extended audio checks, late streams present after an extended check, checks bypassed because of data ahead or pressure, the longest observed recheck past the nominal deadline in microseconds, the longest run of partial blocks, very quiet partial mixes, second worker checks and second checks that observed a change. The longest run can start before the window. These counters cannot identify a speaker or prove that a particular word played. Older report formats are still accepted. No sound, names, file paths or memory addresses are sent.

## Xbox beta 0.1.35.43

Update .42 in place. Keep **App type → Game**, **LBP frame pacing → Low latency** and **Audio recovery → LittleBigPlanet**. Leave manual time stretching off and start with the default 100 ms buffer. Restart the game after changing these options. Xbox manages the app deployment drive. This update keeps the same package identity, PS3 data selection, saves, profiles and report pairing.

### Speech and music

- A missing block can delay the next MIX event that the game needs to produce audio. At 48 kHz the mixer initially allows about 2.7 ms of extra time for a late port during a pending signal, or 4 ms for a completely empty block. After a miss it backs off for 32 to 256 blocks, even if the signal is still pending. The actual wake time depends on the scheduler.
- If the same port returns during a check, the next check can allow up to 13.3 ms of extra time. Two successes can raise that to 21.3 ms. This requires another port playing and enough queued audio to complete the remaining check with at least 65 ms left. When a graphics signal clears, the mixer allows up to one more millisecond within the original deadline for a write that follows it. Credit expires after 384 blocks without a new success, about two seconds at 48 kHz. A miss, data already ahead or pressure can cut it short. Unpredictably late speech can still be lost. When every port leaves a block empty the mixer checks the actual playable reserve on each advance. It protects the last 50 ms and limits total coverage to 24 blocks at 48 kHz (128 ms), up from 18 blocks (96 ms). Once the reserve runs short, it waits for a fresh write before using it again.
- On CPUs with a timed hardware wait, the mixer can use up to 650 microseconds of it at the end of a scheduled sleep. The XAudio callback does no extra waiting.
- The mixer tracks how much playable audio drains between refills, how long it goes between mixes and how much sound the device runs short. It adds a 50 ms safety margin to the observed interruption and rounds up to whole milliseconds. The configured buffer is the floor. Automatic growth stops at 180 ms and larger manual settings stay in effect. A longer queue can add audible delay.
- When the queue stays at least three quarters full and clear of the safety margin for five seconds without a mixer delay of 10 ms or more, the target eases back by up to 4 ms per second. No samples are dropped to shrink it. Pause keeps the target, and a new game resets it. The pause menu shows the current target next to **Adaptive**.
- **Audio short** measures device shortages. A full device stream can still contain a gap in the voice track. Listen for complete sentences and whether background music also drops out.

### Frame pacing

- Low latency mode uses one short check of the SPU reservation followed by the normal validation. The limit stays at 24 checks of up to 30 microseconds per SPU per 33.3 ms. The check no longer needs the shared waiter registry. Blocking waits still register and recheck their data.
- After an SPU waits on a memory line during a graphics signal, the PPU can wake a registered waiter on a changed store to that same line for up to 75 ms. The limit is eight early notifications per PPU thread per 33.3 ms. Only the game can satisfy the signal. **Standard** disables these LBP optimizations. Graphics quality and frame limits are unchanged.

After caching, start **View + Menu → 30-second test** just before the same customization speech with the same player count. Compare **Max** with 50 ms and **Sync max** with 30 ms. Check the number of gaps over 50 and 100 ms, even when the average approaches 30 FPS.

### Optional .43 report fields

Eight numeric readings follow the existing 124. Five peaks in microseconds cover mixer intervals of at least 10 ms, wake lateness, processing before MIX notifications, notification time and port marker checks. The last three count wakes and notification batches at least 30 ms late or long, and early worker prompts. The retired second-check counts stay at zero. No voice recordings, user names, file paths or memory addresses are added.

## Xbox beta 0.1.35.44

Update in place from .42 or .43 with the same storage connected. Keep **App type → Game**, **Audio recovery → LittleBigPlanet**, a 100 ms starting buffer and manual time stretching off. Restart the game after changing settings. The .43 adaptive reserve and **LBP frame pacing → Low latency** remain enabled for supported games.

### Keeping a second audio stream playing

- A late port may need the next MIX notification to produce audio. The mixer keeps the short first check. If a single port that supplied both previous blocks stays empty while another port is playing, it can recheck the same port on up to three following blocks. Each block still advances normally and sends its scheduled notifications. An already long first check reduces the number of retries.
- A return during a recheck can earn earlier protection on the next gap for that port for about two seconds. A return already available at the next notification cannot earn this credit. The mixer backs off after a failed hold. Missing ports with data already ahead, a full event queue, a writer about to wrap or too little queued audio bypass the extra checks. An unmarked short or left-only sound is checked before treating the port as absent across notifications.
- Each new check is limited to 20 ms past the normal deadline and protects at least 65 ms of queued audio when scheduling the wait. If an interruption threatens half the current target, the new checks shorten to 13 ms for five seconds. Actual wake times depend on the scheduler. On a busy system this can still increase the time between mixer notifications. No speech is invented, duplicated or recorded.
- The existing numeric reports count extended checks and returns across these follow-up slots. The report format, graphics, CPU scheduling and controller profiles remain the same as .43.

### Listening test

Start **View + Menu → 30-second test** just before the customization tutorial after the caches have warmed. Use the same player count. Listen for the end of each sentence, music under the voice and whether the sound is delayed. Compare **Max** and **Sync max** to 50 ms and 30 ms. An **Audio short** reading of zero alone cannot establish that every word played.

## Xbox beta 0.1.35.45

### Original tempo and mixed audio

- Recognized LittleBigPlanet 1–3 titles now use **100% tempo** even with a saved time stretching setting or recovery off. Recovery also uses direct PCM when explicitly enabled for other games. Other titles with manual time stretching keep their own setting. The device consumes the original number of samples per supplied block. The emulator cannot reconstruct speech that the game never supplied.
- Start with **Audio recovery → LittleBigPlanet**, buffering on and **100 ms**. Restart the game after changing settings. Recovery needs a base of at least 75 ms. The mixer primes before playback starts and keeps real blocks that arrive before the first device callback. The target adapts to queue drain, repeated empty blocks and late mixer wakes. It can rise to 180 ms with the default settings, adding delay. It eases back toward the base after sustained healthy output. A higher user-selected base remains in effect.
- Only ready, complete blocks qualify for early refill. A second complete slot on every active port allows faster refill. Two successive fully empty blocks temporarily suspend extra waits so the game can get the next MIX event. A longer or recurring stall extends this backoff.
- When a previously active port disappears during a pending frame dependency after starvation, the mixer can draw on already buffered sound across an exactly zero partial mix. This is limited to nine partial slots within a run of 27 slots, with at least 65 ms queued, no queue pressure or imminent wrap, and no next block waiting on the missing port. Complete silent mixes and nonzero mixes are never removed by this rule. A genuine silent pause on a partly missing mix could be shortened. There is no looping or generated speech.

### Frame timing

**LBP frame pacing → Low latency** drops speculative early worker wakeups. Worker registration comes before the short probe again. The SPU can leave a repeated host wait to recheck a changed reservation generation, even with identical data. During an outstanding frame dependency, the scheduler varies which waiting workers it checks first. On supported devices a thread can use up to 2 ms per 33.333 ms for interruptible hardware waits on short guest sleeps. Normal deadlines and signal checks still apply. Rendering resolution, frame cap, saves and controller assignments are unchanged.

### Checking a run

Warm the caches, then start **View + Menu → 30-second test** just before the customization narration. Keep the same scene and player count. Listen for complete sentences, gaps in the music and any extra sound delay. Compare the count of gaps over 50 ms, **Max** and **Sync max** against the previous run. The goals are 30 FPS, at most 50 ms per frame and at most 30 ms for sync. **Audio short** measures device starvation. Missing game audio can still be audible when this reads zero.

If paired reports are enabled, gameplay fields 132–139 add counts of covered zero partial mixes, newly missing ports during backoff, direct blocks committed during playback, mean queued microseconds and its sample count, reservation rechecks, short hardware waits and short sleeps over 1 ms late. These are numeric summaries. They contain no sound recordings.

## Xbox beta 0.1.35.46

### Customization TV and other mixed audio

This update builds on .45. It keeps LittleBigPlanet 1–3 at **100% tempo** and leaves the rendering settings alone. Update the installed package in place. Keep the same storage connected and retain **App type → Game** in Dev Home.

- Keep **Audio recovery → LittleBigPlanet**, buffering on, and a **100 ms** base, then restart the game. The media changes need recovery and a base of at least 75 ms. Other games keep their normal guest mixer.
- Mono goes to both fronts. Stereo keeps its left and right gain. An eight-channel port going to stereo now includes the center in both speakers and the side and rear channels on their respective sides, even when the guest requested no downmix or Type B. This fallback preserves front gain and limits extra signal to available headroom. Explicit Type A still uses the PS3 stereo coefficients.
- 5.1 picks up the rear pair. Native 7.1 keeps side and rear separate. The bass effects channel stays separate on layouts that carry it and is excluded from ordinary stereo. The Xbox output now specifies multichannel speaker positions and corrects the 4.1 bass position. It retries the legacy format if necessary.
- A malformed sample is isolated to its own input. Before clearing a missing port, the media mixer also checks for samples between the ordinary write markers. Port mute and gain ramps still apply.

### Scheduling during playback

Multiple active ports or recent audio/video decoding select a clock based on 256 frames per guest block. At 48 kHz that means 5,625 advances in 30 seconds of uninterrupted playback. A low device buffer alone no longer makes the guest run through dialogue early. After a scheduling interruption, complete blocks can recover elapsed time. A consistently dormant port can also allow catch-up if every supplying port has its next block ready.

If every port stops supplying audio while a frame is waiting for a signal, the mixer can briefly use already queued sound to give the writer time. This needs more than 60 ms queued, ends on a return or signal release, keeps a three-callback margin, and stops after at most 60 ms. A failed attempt causes a two-second backoff. No other track has to wait for an absent voice. A genuinely absent block can still sound silent. Blank media slots occupy their time, so repeated source gaps can be more apparent than in .45.

**LBP frame pacing → Low latency** gives a recently productive worker one more check inside the existing probe budget. A thread with measured timer overruns can use more short, interruptible waits while a frame is pending. The video queue wakes a waiting decoder when it first has space. None of these paths bypass the game's synchronization signal.

### Checking a run

Start **View + Menu → 30-second test** just before the customization TV starts talking. Listen to the complete first sentence, the music underneath, and the next line. Check whether sound follows the picture. Compare the same scene with the same player count and warm caches. Check maximum frame time, gaps over 50 ms, and waits over 30 ms. A zero output shortage only means the device received enough samples. Those samples can include silence.

With reports enabled, fields 140–155 count media periods, multi-port periods, limited refills, center fallback blocks, signal on the first and other ports, later port writes and mutes, decoded audio available and read, errors and empty reads, video pictures decoded and output, and extra worker probes and hits. Active port order can change. A game can decode privately and bypass the decoder counters. The report contains no audio samples, recordings or speaker identities.

## Xbox beta 0.1.35.47

This audio test build keeps the .46 rendering settings and **100% tempo**. Install the update in place with the same storage connected and **App type → Game**. Keep **Audio recovery → LittleBigPlanet**, buffering on with the **100 ms** base, and **LBP frame pacing → Low latency**. Relaunch the game after changing settings. Automatic buffering can still reach 180 ms.

### Keeping late audio in the mix

The media mixer checks each active PS3 port independently. A recently audible writer can be late while the music continues. If enough audio is already queued, the mixer can keep the current guest slot open for the late write. It checks again every half millisecond without holding the port lock. The Xbox playback callback continues consuming the queue. An eligible writer can return even after a graphics wait ends. The maximum wait is 120 ms for an established writer or a stall, 32 ms for a less established writer and 6 ms for a qualifying whole-block gap with no recent sound. The actual limit depends on the remaining queue.

A low queue, a pending ring wrap, event pressure or a change in active ports ends the hold. A ready successor rules out waiting for its writer. Unsuccessful probes back off independently. A continuously absent port eventually lets other ports recover lost time. Written silence is respected. No samples are repeated to replace missing dialogue. A writer that never supplies a block can still leave a gap.

### Checking the customization TV

Start **View + Menu → 30-second test** just before the TV starts talking. Use the same number of players and warm cache. Listen for the end of the first sentence and the transition into the next line. Check whether the music or picture also breaks up.

During media playback the last test line shows the following readings.

- **Empty** counts guest periods when every active port was unwritten at mix time.
- **Partial** counts mixed blocks with at least one unwritten port. An unused port can raise this count even when dialogue is intact.
- **Recovered** counts blocks where at least one initially missing writer supplied signal during a hold. Multiple returning writers can share a block. Written zeros alone do not count.
- **Quiet** measures near-silence across every channel in accepted XAudio2 buffers, in roughly 1 ms slices. Music can mask missing speech. Intentional pauses can register as quiet. **Audio short** still measures how much output was unavailable.

For paired reports, fields 156–171 include the initial empty and partial counts, completed holds, returning sound, wait costs, reasons for skipping a hold, quiet output, and gaps under other sound. Fields 172–219 separate the eight physical port numbers into active, missing, audible, recovered, interrupted and longest interrupted run. A port can change roles. Fields 220–243 group empty, partial, recovered and quiet readings into six intervals by the start time of the display frame. The report contains counters only. Zero gaps cannot establish whether a particular line was present in the audio the game supplied.

## Xbox beta 0.1.35.48

The LittleBigPlanet customization TV can go quiet while XAudio2 continues to receive every requested sample. In the .47 test, the most active PS3 audio port repeatedly had no block ready. A second port was silent even when written. The counters cannot identify a narrator or prove what the game intended to play.

### Keeping the playback position moving

An audible writer gets its usual opportunity to supply a late block. If it fails, no other stream was audible on the previous period and there is no MIX subscriber, later eligible probes have a 1.5 ms budget after backoff. A successful rescue or 188 consecutive written periods restores the normal budget. Two simultaneous audible writers keep their independent recovery window. An always silent port no longer holds up all the read indices. The budget controls when to stop polling. Host scheduling can still deliver a poll late.

The mixer publishes the PS3 read indices before prompting a worker registered on the same memory line. If a recently audible port lacks a following block, the mixer also opens a 6 ms window for prompt worker notification, without waiting for a graphics stall. Low latency mode rechecks worker reservations after registration and before sleeping. On supported CPUs the extra hardware waits use at most 24 requests of 50 microseconds each per worker per 33.3 ms, with a cooldown after misses. Each worker still checks the guest data and reservation normally. The emulator never completes a graphics signal on the game's behalf.

### Checking a run

Update in place. Use **Game** mode, **Audio recovery → LittleBigPlanet**, buffering enabled at **100 ms** and **LBP frame pacing → Low latency**. Keep the existing cache and the same number of players. The adaptive reserve may rise during play. Output stays at 100% tempo. Resolution and rendering quality are unchanged.

Start **View + Menu → 30-second test** just before the customization TV speaks. Check the end of the first sentence and whether speech continues while the picture moves. Compare **Quiet**, **Empty**, **Partial**, gaps above 50 ms and the longest frame. A partial block can involve a silent port. The counters alone cannot certify intact speech.

Paired gameplay reports append the following totals. No audio samples, dialogue, addresses or profile names are sent.

| Fields, starting at zero | Counts in order |
| --- | --- |
| 244–247 | Periods without MIX listeners, calls for early producer help, short holds, read index notifications |
| 248–251 | Extra worker checks, changes found after a check, changes already present at registration, audio-only PPU prompts |
| 252–255 | Missing input with no audible port, those periods during a graphics wait, complete writes with no signal, periods with sound on a port missing in the preceding period |

## Xbox test package 0.1.35.49

This package targets missing speech at the beginning and end of clips on the LittleBigPlanet customization TV. With LittleBigPlanet audio recovery enabled, starting a port preserves samples the game queued in advance. The mixer publishes the new read position when it consumes the old block and checks for a late write before committing silence. Pausing retains queued audio. The game can still cancel a clip by stopping its port.

The host regression check uses synthetic samples and a simulated audio device. Run `bash uwp/app/test/audio_ports/run.sh` to check the working tree. Use `--baseline` with .48 in the local Git history to reproduce the original losses. These checks cannot establish which words the game supplies on a Series X.

Update .48 in place and keep the same settings and cache. Start **View + Menu → 30-second test** just before the customization TV speaks. Listen for the first and last words of each line, especially as the picture changes. The report contains counts only. Output remains at 100% tempo.

## Xbox test package 0.1.35.50

This prerelease targets missing words when the LittleBigPlanet tutorial TV speaks over background sound. If a stream previously carried sound and then supplied quiet blocks, the mixer can give its next missing block one extra chance to arrive. The wait depends on queued audio and ends on ring pressure. The existing recovery window for active streams is preserved. Playback stays at 100% tempo and graphics settings are unchanged.

Update .49 in place with the same drive connected. Keep **Audio recovery → LittleBigPlanet**, buffering enabled and **LBP frame pacing → Low latency**. Start **View + Menu → 30-second test** just before the customization TV speaks. Listen for complete sentences and check whether different words disappear on repeat plays.

When one previously audible port falls quiet while another plays, the test can now show the longest such interval and how much of it had no input. A quiet port can also reflect an intentional pause. This detail stays on the console and does not identify a particular voice.

Run `bash uwp/app/test/audio_ports/run.sh` to check the mixer and simulated output device with delayed samples. Run it with `--previous` and the .49 commit in local Git history to compare. The test exercises packet delays from 0.5 to 60 ms at the start, middle and end of a synthetic phrase. Gameplay results still need Xbox testing.

## Xbox test package 0.1.35.51

This build reduces redundant SPU startup work. Saved programs are sorted by descending size and then by their existing code comparison, with duplicate removal in the same pass sequence. Embedded-function preparation indexes the drained list of code sections once, then finds the correct section by binary search instead of scanning the list for each function. Workers still validate every saved program before compilation. The cold-start time budget, LLVM optimization modes, cache format, memory gate, runtime worker count, graphics quality and audio settings are unchanged.

Install over .50, keep the same cache drive and compare the **Game SPU cache** setup time and time from launch to the first interactive screen. Test LittleBigPlanet 1 first, then 2 and 3 if available. Compare repeated launches with the same settings; improvements may be more apparent on large caches or games containing many SPU sections. No FPS gain is assumed without console measurements. The host startup regression test checks equivalent ordering and duplicate removal, empty sections, and section-boundary lookups.

## Xbox test package 0.1.35.52

Includes .51's SPU startup improvements. In LittleBigPlanet media mode, a block whose tags are still changing at the mixer deadline now has a bounded opportunity to finish. If a scheduling stall has already consumed the old four-period deadline, an observed active writer gets up to two fresh guest periods (about 10.7 ms at 48 kHz), subject to actual queued audio. Keep the existing four-period grace when it is longer, cap the hold at 24 ms, and end it on ring pressure or when the playable reserve approaches 26 ms. A stopped hold cannot reopen for that block. While waiting, request the existing bounded producer wake hint. The separate missing-writer check now uses a fresh timestamp and queue depth after the tag scan. The ordinary paths for other games and explicit disable-sampling-skip retain their previous behavior.

Update in place from .50 or .51 with the same drive and settings. Keep **Audio recovery → LittleBigPlanet**, buffering on, **LBP frame pacing → Low latency**, and 100% tempo. Repeat the customization TV narration and the 30-second test, listening for random clipped words when a frame stalls. Compare audio shortage, maximum frame gap, sync wait, and quiet/partial blocks. The host regression test covers late writes, reserve exhaustion and queue pressure. It does not demonstrate that the game supplies every word or establish a console performance improvement.

## Xbox test package 0.1.35.53

Build .52 reduced the longest isolated quiet-port run in one LittleBigPlanet test, but the same trial still had substantial guest synchronization delays. This version enables the existing bounded SPU producer handoff and SPURS workload wake hints during an active audio deadline as well as an outstanding graphics dependency. Confirmed reservation changes and registered waiters remain required; no guest synchronization events are fabricated. The existing per-worker limits and opt-out via Standard frame pacing remain in place.

The cellAudio media clock also stops treating a protected, recently audible writer with a missing current slot as dormant for accelerated catch-up. Ordinary nominal-rate mixing, buffer limits, the .52 bounded partial-write guard, and resolution remain unchanged. Host tests cover expired and disabled audio hints and protected missing writers. Update in place and repeat the customization TV and 30-second gameplay test at the same settings. Check whether missing words coincide with stutters, and whether music is affected. Console validation is required; the changes cannot recover audio that the guest never supplied.

## Xbox test package 0.1.35.54

Includes the .51 cache, .52 audio partial-write, and .53 audio-driven producer improvements. This build adds three related scheduling changes for LittleBigPlanet low-latency mode. Background tier-2 SPU LLVM workers run at reduced native priority; a live graphics or audio dependency skips the extra compiler-relaxation sleep and proceeds through the usual guest reservation wait. The existing four-line reservation scan rotates during an audio deadline too. Foreground startup optimization levels, runtime worker count and memory limits are unchanged.

For a genuinely empty RSX FIFO, the puller can use a 100 us hardware monitor on the actual PUT value rather than an OS sleep. This is limited to 2 ms of requested monitor time per 33.333 ms, requires hardware support and the default 200 us backoff, and excludes watched self-jumps. The normal read and backoff paths are retained. During a non-flip semaphore wait, the Vulkan renderer may submit a nonempty small batch after 15 ms rather than requiring at least 32 pending draws. The existing safety checks, one overlap submission per frame and shared two-batch cap remain; no guest semaphore is bypassed or rewritten.

Regression tests cover the FIFO budget and fallback gates, audio deadline gating, and delayed small-batch submission. Install in place with the same cache drive and settings. Repeat the customization TV test and compare the average FPS, gaps over 50/100 ms, maximum sync wait, and dialogue continuity. No change to 720p or original playback tempo is required. The lower optimizer priority can trade background compilation throughput for guest latency; actual frame pacing and audio improvement require Xbox measurements.

## Xbox test package 0.1.35.55

This beta preserves .54's audio recovery policy. A proposed blanket MIX deadline was rejected after deterministic tests showed it would remove recovery opportunities for independently late audio writers. It remains a lab experiment only, not enabled in the mixer.

Large SPU DMA PUTs now check the six existing reservation registrations for overlaps during urgent frame or audio dependencies, instead of ignoring transfers larger than 128 bytes. Notifications are bounded, deduplicated, and require live matching waiters. Guest data, reservation stamps, and event semantics are unchanged. The host tests cover 1,024 generated transfer ranges, stale registrations, boundary cases, and duplicates.

The mixer now uses the actual host time for writer recovery bookkeeping rather than the earlier guest MIX timestamp. The 30-second test displays the maximum missing-writer hold and observed label first-write and post-write delays. These are independent maxima, not a decomposition of one frame. No new guest samples or personal data are transmitted.

The development lab's regression and ASan/UBSan tests passed on the source candidate before this documentation update. Xbox frame timing and dialogue continuity still require hardware validation. Install over .54 with the same settings and cache drive, then repeat the customization TV test. No reduction in graphics quality or playback speed is intended.

## Xbox test package 0.1.35.56

Goal: zero unintended empty or partial guest audio blocks, zero lost host blocks and output glitches, and stable 30 FPS in LittleBigPlanet 1–3. The .55 hardware report had more audio loss and slow frames than .54 in a single comparison, despite fast renderer notification after observed label writes.

Balanced (default) disables .55 bulk DMA wakeups and requests audio producer help for actually missing or actively written slots, instead of continually boosting assistance for an audible but ready port. Existing audio recovery deadlines are unchanged; late writers that are already being held still receive the assistance hint. Settings > LBP comparison profile exposes four launch-time combinations: Balanced, Legacy, Balanced + bulk, and Legacy + bulk. Legacy uses broad assistance without bulk wakes (.54-like), and Legacy + bulk approximates .55's assistance. These are controlled comparisons, not byte-identical old builds. Keep the same warm cache, scene, audio recovery, resolution, and tempo; restart the game after changing profiles. There is no need to reinstall between trials.

The mixer checks whether the entire next PCM block fits before consuming the guest slot. It waits briefly for output space (bounded to 20 ms per continuous full-ring episode), then retains the existing progress fallback if the device does not drain. A rejected ring commit is explicitly counted, never counted as a delivered block. Intentional silence remains valid PCM; empty and partial guest counters are not suppressed.

The same manual 30-second test now reports audio block loss overlapping slow frames, PCM decoder empty/error counts, ring losses/holds, engine-reported XAudio2 glitches and query count, callback mutex misses, and rejected device submissions. These distinguish guest starvation from host delivery failures; overlap is not causation, a lock miss can occur during a control transition, and zero engine polls means the glitch metric is unavailable. Engine counters are sampled outside the callback about every two seconds. The existing cloud telemetry wire format is unchanged; these added counts are local. ASan/UBSan and host checks exercise profile selection, deadlines, sample order and output rejection; actual Xbox improvement requires hardware measurement.

Start with Balanced and the same settings as .55. Repeat the customization TV test, then use Legacy if Balanced regresses. Compare the bulk profiles only if needed. Preserve all previous audio recovery and quality settings; no change to 100% tempo, rendering resolution, or SPU optimization levels is required.

## Xbox test package 0.1.35.57

The .56 Balanced hardware trial reported 26.8 FPS, 78 frame gaps above 50 ms (65 overlapping missing guest audio), 373 empty and 491 partial audio periods, and 146.8 ms maximum observed label-write latency. The output ring, PCM decoder and sampled XAudio2 device reported no failures. Individual trials are not controlled performance benchmarks. The new candidate targets guest execution rather than increasing audio buffering.

- Remove the manual LBP comparison profile and ignore the old profile marker. Use broad producer assistance without experimental bulk DMA wakeups automatically.
- On Xbox, run the background tier-two SPU optimizer below gameplay priority from worker creation. Remove the desktop compiler-relaxation sleeps from guest SPU waits, and leave stale reservation waits when the stamp changes (without changing guest event semantics).
- Expand the UWP reservation waiter registry from six to sixteen, avoid exclusive atomic operations on unrelated registrations, and rotate the bounded LV2 reservation scan regardless of immediate graphics/audio pressure.
- Re-arm a backed-off audio writer only after four consecutive complete audible periods with a supplied successor. Retain existing backoff for silent or interrupted writers and preserve the original PCM and playback tempo.
- Record wait completion counts, totals, peaks and over-30-ms counts for SPU reservation/GETLLAR, PPU event/park, guest timer lateness, mixer writer/partial/ring waits and registry misses. The existing manual test also samples actual PPU/SPU host CPU time and guest readiness at 100-ms intervals, tracks the host queue, and displays the percentage of complete guest audio periods.
- Export up to 4,096 frame-correlated records to LocalState/diagnostics/guest-trace.csv when the completed test is displayed. Waits are attributed by completion; CPU samples can span several frames, so their repeated values must not be summed. Zero CPU-valid count means unavailable timing, not zero CPU usage. No raw guest addresses, samples, names or credentials are included. The new trace remains local; the cloud schema is unchanged.

Install in place with the same writable cache and repeat the customization TV trial with the default game configuration. No profile switching, slower playback or reduced rendering quality is required. The goal is stable native 30 FPS and zero unintended missing guest audio periods; hardware validation remains necessary. Synthetic tests cover writer recovery across 256 modeled arrival delays, bounded trace recording, CSV field consistency, and reservation scan fairness. The changes are based on inspection of the current upstream RPCS3 synchronization paths, not an upgrade of the PS3 firmware.

## Xbox test package 0.1.35.58

The .57 console trial produced 855 frames over 30.03 seconds (28.5 FPS), with 39 frames exceeding 50 ms and 15 exceeding 100 ms. Its 280 empty/partial guest audio block counts were concentrated around stutters: 279 occurred within a slow-frame interval or the following 200 ms. No compiler or shader activity, PCM decoder failure, host-ring loss or device submission rejection was observed. The sampled CPU time increased on SPUs around slow frames, while PPU parks and guest timer lateness tracked frame delays much more closely than reservation waits. These observations support investigation of scheduling, not proof of an individual causal thread.

- Prioritize native PPU execution and brief LV2 timer worker activity one step above normal on Xbox. Do not modify the guest's priorities, runnable-thread limit, clock scale, or SPU compilation level.
- Register accurate 1–50 ms unity-clock guest sleeps in the existing LV2 deadline queue as a second wake path. Refresh guest time before checking expired deadlines; do not wake before a registered guest deadline. Sub-millisecond, long, non-unity-clock and ordinary low-accuracy sleeps retain their existing paths.
- Keep .57's audio mixer recovery logic unchanged. Report event-send-to-receipt latency, scheduler suspend-acknowledgment barrier duration, requested timer duration, and timer-dispatch lateness separately.
- Automatically export the completed 30-second trace on the main worker, outside the frame lock, even without opening the test result. The local CSV remains at `LocalState/diagnostics/guest-trace.csv`.
- When already paired to the private diagnostics inbox, queue at most three complete numeric traces separately from normal reports. The uploader requires a positive capability acknowledgment from the same authenticated origin before transmitting the CSV. Unsupported/unavailable servers leave files local and normal crash/gameplay reporting is unchanged. See GUEST_TRACE_API.md; the private server must implement that extension before cloud delivery can be verified.

The host tests exercise timer policy boundaries, wrap-safe event timing, scheduler barrier accounting, and the numeric trace wire format. Console gameplay and real private-server delivery still require validation. No graphics reduction, slower tempo, or game-specific profile selection is required. Keep .57 installed if the candidate regresses.

## Xbox test package 0.1.35.59

The .58 Series X hardware trial reached 29.9 FPS over 30 seconds and 30.0 FPS in the last five seconds, with zero empty or partial guest audio blocks and zero output shortage in the measured window. The owner progressed beyond the tutorial. Preserve the exact .58 package, tag and source at xbox/stable-03558 (commit 6c9b211fc397b675fa611636468b3726415d6527). This new beta does not alter the .58 CPU scheduler, audio recovery, compilation or graphics behavior.

- The Xbox shell now captures gamepad input before requesting the asynchronous emulator pause. Connected guest controllers receive neutral inputs while the shell owns input; each controller requires a neutral reading after resuming. View + Menu is reserved for the shell on eligible pads, including staggered release. Menu A/B, controller swaps and held Start cannot trigger unintended guest joins.
- Native PS3 profile selection only suggests a guest when exactly one recent Start press identifies an assigned, permitted user; simultaneous requests and explicit game-supplied focus are left to the actual user picker. Existing localusername and simulated PSN display-name hooks are retained. Real RPCN account identities are not replaced.
- Save ownership remains the explicit user requested by the game, or the pinned Player 1 for normal saves. The Profiles menu now reports actual native user selections, completed loads and committed saves per user. Host regression tests use separate mock costume and game-progress files, check assignment persistence and verify names can change without moving or overwriting data. This does not prove that LittleBigPlanet calls the per-user APIs for every local costume or progress operation.
- Pod glass: upstream RPCS3 issues #11818 and #17383 describe similar MSAA/transparency problems. The expensive forced hardware resolve or strict rendering workarounds are not enabled. The new startup diagnostic records MSAA configuration, alpha-to-one support, color writeback and scale so the visual issue can be isolated. No claimed graphics fix yet.

Hardware validation: install in place, use the same cache drive, pause in the Pod and start a 30-second test without sending A to the game; then join with a second controller using a distinct named profile, change each costume, complete a checkpoint and exit normally. Relaunch, verify both names and costumes and check which users the game actually loads/saves. Keep .58 available if any regression appears. The cloud trace endpoint remains a separate deployment requirement.

## Xbox beta 0.1.35.68

For the .67 Series X run, LittleBigPlanet 2 Special Edition (BCUS98372) reached the tutorial after LittleBigPlanet (BCUS98148) closed in the same process. The 589 recorded intervals averaged 51.0 ms and 30.56 ms elapsed before the first SPU write to the graphics label. These are baseline observations. The impact of .68 needs console testing.

- **LBP2 SPU wakeups** defaults to **Adaptive** for BCUS98372 in Low latency mode. One waiting SPU at a time can check other registered reservations while a graphics signal is pending. The shared budget allows up to 100 additional 50 µs hardware waits per 33.33 ms. After a successful unchanged conditional store advances the generation, the writer can notify a registered waiter. The usual guest checks still decide when to resume. **Classic** restores .67 scheduling on the next launch.
- **Game SPU cache** can use eight startup workers for large saved caches on eight or more logical CPUs when the memory probe shows adequate headroom. Gameplay and Quick retain their optimization levels. Older configurations stored both Automatic and six as 6. Choose **Use LLVM thread limit** to keep the previous ceiling. Startup logs report the worker decision and the phase timings separately.
- **LBP1 glass** defaults to **Classic**. At 100% scale on BCUS98148, **Experimental** uses adjacent horizontal samples for 720p two-sample targets on the single-sample backend. It separates masked lighting writes and approximates the sample locations. It can increase GPU cost and memory use. Interpreter modes and CPU buffer read/write options disable the experiment. See [RPCS3 issue 11818](https://github.com/RPCS3/rpcs3/issues/11818) for background.

To compare, update in place and keep the same drive, cache, 720p output and player count. Try Experimental before starting LBP1. Check the Pod windows, Popit and score bubbles. Quit to the game list, launch LBP2, skip the intro and run the 30-second test at the same tutorial sign. Compare frame time, gaps over 50 ms and audio shortfalls. The local game log includes the SPU assist totals at test completion and glass counters at renderer shutdown. Each setting can be reverted independently. The .67 release is preserved.

## Xbox beta 0.1.35.69

Settings now shows both choices for **LBP1 glass**, **LBP2 SPU wakeups**, **Game frame pacing** and **Xbox output**. In .68 the button caption could stay unchanged after a press had already saved the opposite choice. The new dropdowns open on the saved value. Selecting that value again leaves it alone.

To test the Pod, open **Settings → LBP1 glass**, choose **Experimental** and launch LBP1 at 100% scale. If Experimental is already selected, just launch the game. Choose **Classic** before the next launch to revert. The glass effect remains experimental. This update leaves game rendering, scheduling, caches and audio unchanged.

## Xbox beta 0.1.35.70

- **LBP1 glass → Normal** is the default. This keeps the paired lighting tested in .68 for BCUS98148 at 100% scale with the single-sample renderer. The interpreter and CPU buffer overrides still disable it. The previous settings saved only an Experimental opt-in, so both existing opt-ins and installations with no marker start on Normal. Select **Classic** once if you prefer the old appearance. The choice applies on the next launch.
- With automatic shader threads on the eight-thread console, paired draws can use two additional low-priority workers when both regular queues have at least two outstanding jobs. The game log now records dispatches and skipped draws at shutdown. Shader output, resolution and cache keys are unchanged.
- **LBP2 SPU wakeups → Adaptive** on BCUS98372 in Low latency lets independent reservations keep making progress when one backs off. The shared time budget and guest checks remain in place. A bounded retry can recover a lost waiter registration. The 30-second test writes the new counters to the local game log.
- If background SPU optimization waits for memory, Adaptive can request up to two collections of pipelines idle for at least 30 seconds. These use the renderer's deferred disposal path. A manual pipeline limit disables the extra collections. The compiler keeps its existing memory reserve and polls less often during contention. **Classic** disables these LBP2 changes.
- On eight-thread systems, Gameplay mode uses the normal LLVM startup worker count for these two discs. Increasing the default from six to eight did not improve either full cache replay in the comparison runs. Quick retains the previous adaptive behavior.

Update in place and keep the same cache drive. Compare the Pod and the first level on first and repeat visits. Check glass, bubble reflections, the score and the page controls during loading. Quit to the games list and start LBP2 in the same session. Compare the same 30-second scene, especially first-write delay, frames over 50 ms, empty or partial audio blocks and completed optimizations. The changes need console validation.

## Xbox beta 0.1.35.71

- **Game SPU cache → Gameplay** keeps the full LLVM optimization level. On BCUS98148 and BCUS98372, the first replay of a populated SPU cache saves relocatable LLVM objects for programs of at least 128 words. Later launches still analyze and verify the program and build fresh symbol mappings. A match on the optimized IR, app and core build, LLVM version, target CPU and features can skip native code generation. An invalid or changed entry falls back to compilation. Quick and Standard bypass this layer.
- A single checksum-protected file per game in private LocalState is capped at 24 MiB. Saving requires at least 256 MiB free. Treat these files as executable code and never import them. Close the app and add an empty `LocalState/no_spu_objects` file to bypass this cache. Existing game data and the SPU program and shader caches stay on their current drives. The game log reports hits, misses, skipped objects and save time. Unchanged driver snapshots can also skip repeat writes during play.
- During replay, validated SPU programs keep their original compact buffers. In **LBP2 SPU wakeups → Adaptive** with **Low latency**, the background compiler assigns work according to available memory. Extra pipeline reclamation requires stalled optimization and no running compiler. It can retire up to 48 cold entries per pass, twice. Waiting SPUs can check a new reservation generation within the existing time budget. Guest checks still decide whether a wait ends. Classic retains the earlier wake policy.
- **LBP1 glass → Normal** keeps paired lighting. With adequate app memory, the automatic pipeline limit can rise from 512 to 768 to keep preloaded graphics available through startup. A manual limit takes precedence. Small blended HUD draws refresh potentially stale vertex data. LBP2 applies read-only texture protections immediately to catch updates to the import prompt. These changes need console validation.

Update in place, keep the same output and cache drive, and compare the first and repeat launches. In LBP1 check the Pod glass, bubble reflections and multiplier in a new area. Switch directly to LBP2 and check the profile prompt if it appears. Run the 30-second test at the same tutorial location. Compare slow frames, first-write delays, audio blocks and SPU phase times. A new build or changed instructions can cause a cache miss.

## Xbox beta 0.1.35.72

- **Game frame pacing → Low latency** can wake an SPU waiting on a reservation when a peer or a yielding PPU observes a changed generation during a graphics wait. The PPU checks at most once every 50 microseconds across threads. The game still decides when each wait completes. Early successful checks can return unused time to the shared budget. **LBP2 SPU wakeups → Adaptive** starts this policy immediately on BCUS98372. Other games can activate it after four of five long waits before the first signal. Standard pacing and the LBP2 Classic switch bypass the new policy.
- The Xbox graphics command parser reuses cached words and checks for incoming work before sleeping. Automatic pipeline scheduling can borrow two spare compiler threads during a backlog across games, unless the SPU compiler is waiting for memory. With enough free app memory, the automatic limit can retain up to 768 pipelines. Every game keeps its own cache. Manual limits still take precedence.
- **Game SPU cache → Gameplay** compresses individual relocatable objects and gives matching entries priority when updating the private cache. The cache now accepts title IDs of four uppercase letters and five digits. Limits are 24 MiB per title, 256 MiB overall, and at least 256 MiB of free disk after staging a write. The first launch after updating rebuilds the private pack. Keep existing SPU programs and shaders. The background worker limit adapts to memory across titles in Low latency.
- The Xbox renderer now retains multiple constant writes per instance and uses the correct uniform buffer window for mid-draw updates. LBP1 keeps Normal glass. Its local game log includes aggregate counts of recent SPU reads overlapping small render targets or blits on exit. This diagnostic cannot see every compiled transfer. The effect on particle direction needs console confirmation.

For comparison, keep the same cache drive, scene and 720p output. Break a score bubble and a rope in LBP1, then quit to the games list and start LBP2. Run the 30-second test in the same spot after loading. Compare frame times, slow frames, label waits and audio. The local log includes SPU relay statistics. Compare loading again on the second launch.

## Xbox beta 0.1.35.73

- **LBP1 particles → Synced** is the default on BCUS98148. At 100% scale the renderer protects single-sample, tightly packed local A8R8G8B8 targets of 256×128 and 512×256 for on-demand readback. These dimensions match candidate inputs seen in the Xbox trace. Their role in the simulation still needs confirmation. This leaves the paired reflection surfaces, depth buffers and global writeback setting alone. Choose **Classic** and relaunch to compare with .72 while keeping **LBP1 glass → Normal**.
- **Low latency** can now monitor changes to the actual 128-byte SPU reservation, including ordinary writes that leave the generation unchanged. A single eligible worker checks alternating halves in 32 µs slices while a graphics signal is pending. It shares up to 12 ms of monitor time per 33.3 ms across workers and stops for audio pressure or a change of label. Guest validation still decides whether the wait completes. Repeated guest sleeps of 1–100 µs can also check pending reservations within the existing timer deadline and scan limit. BCUS98372 starts with this policy under **LBP2 SPU wakeups → Adaptive**. Other titles can activate it through the same sustained wait detector as .72.
- The shared Xbox SPU compiler uses register blends for masked variable integer lanes on AVX2 without AVX-512. Short fixed-size DMA reads can use unaligned 32-byte transfers with an exact final 16-byte transfer when needed. The normal MMIO, ordering, accurate DMA and write paths remain in place. The first launch after an update can rebuild the private SPU object pack. Keep existing program and shader caches.
- For a comparison on Series X, pop a score bubble and break a rope. Check the first frame of the burst and its direction, along with the Pod glass and HUD. Quit to Games, launch LBP2 without restarting Nexia, and run the 30-second test in the same scene at 720p. Compare the first label delay, frame gaps, audio and the second launch. In the local game log, the RSX input lines separate protected binds, read faults and queued downloads. The SPU translation counts describe emitted code sites. The manual test reports long reservation waits by starting phase, data-only resumes and short PPU sleep counts. Wait times overlap across threads.
- The optional Linux AVX2 check in `uwp/app/test/spu_insert_codegen.py` compares both IR forms with a scalar reference and examines generated Windows and Linux code. It requires a native LLVM shared library. The graphics and pacing tests cover selection, session changes, missing signals, deadlines and monitor budgets. Hardware testing remains necessary for visuals and frame rate.

## Xbox beta 0.1.35.74

- **LBP1 particles → Synced** now protects the two small 128×72 color buffers observed in mapped main memory on the US disc (BCUS98148) at 100% resolution. The larger local surfaces from .73 showed no direct guest read faults, so they return to normal GPU handling. The renderer can stage a download at a safe pass boundary when recent access predicts a read. **Classic** turns off this extra synchronization on the next launch. Keep **LBP1 glass → Normal** for reflections. The direction of the burst still needs a console test.
- The input log now distinguishes two buffers sharing one 64 KiB page and separates queued downloads, completed flushes, guest read faults, and RSX memory-to-memory copies. These counters are local and contain no captured texture data.
- **Low latency** extends SPU wake checks to guest heap allocations. One waiting worker monitors the VM notification and reservation generation, with a shorter time limit for unproductive attempts. It uses the existing time budget and stops on audio pressure. During rapid short PPU polls, time spent handing a sleep to the scheduler now counts toward the original deadline. Keep **LBP2 SPU wakeups → Adaptive** for the US Special Edition. Other games can use the same paths after recurring long graphics waits.
- The shared Xbox SPU compiler can fold address arithmetic into the AVX2 lane comparisons introduced in .73. Large texture conversions can submit earlier between draws in Low latency, using the normal per-frame submission limit. Output resolution, texture detail, audio settings and guest frame targets are unchanged.
- Update in place and keep your caches. The private SPU object pack can rebuild once per title after updating. Check a score bubble and a rope in LBP1, quit to Games, then start LBP2 in the same session. Check the first large scene transition and run the 30-second test in the same spot after loading. Quit the game to finish the log. Compare frame times, gaps over 50 ms and audio along with the new heap, poll and texture counters.

## Xbox beta 0.1.35.75

- **Settings → SPU MLAA → Fast** skips the CPU edge smoothing pass for the exact embedded SPU program observed in LittleBigPlanet 2 Special Edition 01.06. Fast is the beta default. It uses [Whatcookie's SPU_MLAA_09 recipe](https://github.com/DestinationHome/Destination-Home-Online/blob/801bceb6cb6bd1365ef3a0d9032a513cef37811c/RPCS3/Patches/patch.yml#L9172-L9181) on the loaded memory copy. The checks require the full program digest and matching segment layout. The game files, resolution, audio settings and shader caches stay unchanged. Edges may look sharper or more jagged at 720p.
- The pause screen reports **MLAA Fast** only after application. For a comparison, exit the game, select **Original**, relaunch and look for **MLAA Original**. Check the same warmed-up scene in each mode with the 30-second test. **External** means a manually enabled patch touched this program and takes priority in either mode. **Restored** and **Skipped** mean no automatic change. If there is no match, there is no MLAA badge. No patch download is required for this test.
- All games use the same SPU discovery path. Shared catalog entries appear in the title's Patches menu after its version has been launched in this Nexia session. The eight visible hash digits identify the program. Changes to these switches apply to all titles with that exact full program hash. Xbox warmup now receives the code after patching.
- The local game log groups the longest observed pre-write wait per frame by SPU worker index and last saved code offset during the 30-second test. A queued transfer can finish later than the recorded instruction. The report alone cannot identify all work on the critical path. No extra fields are uploaded.

## Xbox beta 0.1.35.76

Update in place to keep your profiles, saves and caches. The graphics and timing fixes tested in .75 now apply automatically.

### Profiles

- **Settings → Profiles → Create profile** saves a new local user without changing any controller assignment. Keep up to 16 profiles with four players active at once. Choose **Player 1–4 → Use [name]** to switch. Player 1 changes take effect when you quit to Games and launch again. Games control which guests can save.
- **Settings → Profiles → Delete data** lets you select a saved profile even when it has no controller. Quit the game first. Confirming permanently deletes that user's native saves across all games, including progress and costumes stored there. The profile, assignments, other players' saves, trophies, licenses, existing backups and emulator save states stay on the drive.
- Choose **Reset profile saves** to start fresh with a backup instead.

### Built-in fixes

- **LittleBigPlanet** on BCUS98148 keeps the paired reflections and synchronized particle buffers. The existing graphics compatibility checks still apply. Use 100% resolution scale for the tested path.
- **LittleBigPlanet 2 Special Edition** on BCUS98372 keeps adaptive SPU wakeups. The exact MLAA program tested on version 01.06 uses the built-in optimization before SPU warmup. The pause screen reports **MLAA Fast** when the optimization applies. This skips edge smoothing and can make edges appear more jagged.
- Both tested discs use low-latency pacing even if an earlier installation selected Standard. Other games retain the saved pacing preference.
- The four comparison switches have been removed. Old choices and duplicate manual patches cannot override the built-in fixes. Other SPU programs and save-state restores retain their original handling.

This remains an Xbox beta. LittleBigPlanet 3 and inFAMOUS still need console testing.

## Xbox beta 0.1.35.77

Update in place. Keep your game drive connected and leave the existing caches intact. This build retains the automatic graphics and timing defaults and the 16 saved profiles from .76.

### Loading busy scenes

- Graphics workers share a queue for missing draw pipelines. Repeated requests raise priority while a pipeline is waiting. Workers inspect up to 64 entries and always select the oldest on every fourth turn. Startup preloading and synchronous rendering keep their original paths.
- Automatic scheduling can bring in a third worker as soon as both main workers are occupied. If the background SPU compiler is waiting for memory, extra queues have a depth limit and require at least 960 MiB of available app memory for a third worker or 1,152 MiB for a fourth. Manual compiler limits and LLVM memory reserves are unchanged.
- A smaller hash speeds up the search for a live graphics pipeline. Full state comparison still decides every match. The disk shader keys are unchanged.
- On a game switch, the renderer discards any unfinished queue after the compiler threads stop. The driver cache now prefers LocalState/rpcs3/driver-cache, keyed by the existing game and executable cache path. Each private file is limited to 64 MiB. Staging and saved files share 256 MiB with at least 256 MiB of free space reserved. The original drive cache can still load and receive background updates. Game files and saves stay in place.

### Heavy effects

- Low latency can submit batches earlier after two consecutive busy frames, even if final readback is fast. It reuses safe render target changes, with at most two early batches per frame. Zero-duration PPU sleeps can also deliver an outstanding wake to a waiting SPU after a matching store. The original yield remains in place.
- The 30-second test appends graphics submission, wait, read, draw and missing-pipeline counters to the local guest-trace.csv. The existing paired report format and fields are unchanged.

For a console comparison, enter a busy area for the first time and watch when level pieces, outfits and characters appear. Repeat the same route with the cache warm. For timing, run the 30-second test during the same tutorial and effects. Quit to Games before copying the game log and trace. Changes in visibility, frame rate and loading times still need Xbox confirmation.

## Xbox beta 0.1.35.78

Install over .77 to keep profiles, saves and warm caches. These changes apply automatically to the Xbox renderer. No per-game setting is required.

- The automatic graphics queue looks for recently requested materials across up to 256 waiting jobs. One in four claims goes to the oldest job. Two spare workers can keep helping after requests stop arriving, with a fresh memory check before each job. One primary worker can run at normal priority for a repeatedly missed material during a sustained backlog.
- The resident pipeline budget counts completed objects. Requests still being compiled no longer displace ready graphics. Fragment output masks now match across lookup, creation and persistence. Saved variants distinguish target order and vertex jump tables. Existing cache entries can still load.
- Small graphics descriptor tables reserve less CPU storage. An exact match can reuse a binding within the same command recording and descriptor pool generation. The renderer keeps the existing output resolution, timing, audio, couch co-op and reflection paths.
- A growing driver cache skips redundant hashing. If a previous save is stuck at shutdown, a separate worker can try to save the latest bounded snapshot locally when the write lock is available. An unavailable drive or quota may still prevent a save.
- A previously paired console sends 30-second results and detailed frame traces automatically. Tests and normal game exits also send numeric diagnostics extracted from up to the last 4 MiB of the current session log. No raw text, images, usernames, paths or game files are uploaded. Pair before starting the game. To stop sharing or check delivery, open **Settings → Crash reports**.
- The private inbox keeps 100 reports and 48 detailed records. Traces and test log counters share a random ID. Offline consoles queue up to eight traces and sixteen log extracts and retry while running. A hard shutdown before collection or a full queue can prevent delivery. Use **Quit to Games** after playing for the end-of-session counters.

To compare versions, watch the same busy cutscene on first encounter and on replay. Open Popit twice and run the 30-second test during visible effects. The new queue statistics record actual helper claims, selections beyond the old 64-job search, and maximum time waiting for a worker. A long compilation on a worker differs from a long displayed frame. Compare both rendering completeness and frame times on the console.

## Xbox beta 0.1.35.79

- The renderer keeps recent requests visible to the next workers and rotates through the middle of long material queues. It still assigns every fourth claim to the oldest job. The previous graphics and pacing defaults are unchanged.
- On a paired console the next launch can recover filtered numeric log counters from a matching interrupted session. The local session marker and the rotated log must agree. No raw log, account file or backup is uploaded.
- Regression check on Xbox — play the LBP2 introduction through the Negativitron, then open Popit and try a new material. Check whether each model appears complete on first use. If the app exits, reopen it to deliver the interruption report. Follow with a return to LBP1 and verify the Pod and couch co-op.

## Xbox beta 0.1.35.80

Install over .79 to keep profiles, saves and existing shader caches. Graphics changes apply automatically to Xbox games.

- Select a game in **Games** and press **X** on a controller or **Delete** on a keyboard. Check the title and Xbox local or USB path, then confirm **Uninstall**. This permanently deletes the selected image or folder, including any updates or DLC inside that folder. Separate copies, saves, profiles, trophies and keys stay in place. Keep the drive connected. An unverified, busy or read-only copy can block removal. A disconnected drive during removal may leave a partial folder.
- The renderer can hold up to 1,152 ready pipelines when memory permits. With less room, it steps down to 1,024, 768 or 512. The existing manual limit takes priority. Normal retirement above 512 spreads across frames, while pressure can reclaim cold pipelines immediately.
- Two additional preload workers can help with large bursts when memory and audio allow. Repeatedly missing draws get priority earlier. Compatible render passes can share a pipeline when only attachment layouts differ. The actual render pass, image transitions, resolution, blending and output masks are unchanged.
- When there is enough memory, Nexia compares a driver snapshot with the previously loaded or saved bytes before replacing the cache. Background saves wait for frame progress and a break in compilation. Temporary files use 512 KiB writes. Incomplete writes leave the previous cache in place.
- A failed Vulkan submission triggers error handling without waiting for an unsignaled fence. A long untimed GPU wait switches from polling to short blocking waits. A wait timeout alone never indicates successful completion.
- Paired interruption reports can distinguish a live RSX event retry, busy GPU and display calls, driver cache phases and late monitoring polls. These are numeric observations. No raw logs, paths or game content are added.

For a console comparison, play the LBP2 introduction through the wooden claw handoff into the next playable scene. Compare the first appearance of characters, Popit and materials on the first visit and on replay. Check the LBP1 Pod, reflections and couch co-op. If the app closes, reopen it for automatic reporting. The exact cause of the scene interruption and the effect on Xbox load times still need console verification.

## Xbox beta 0.1.35.81

Install over .80 to keep your profiles, saves and caches. For a clean LBP2 comparison, play the introduction through the wooden claw transition **before installing any game updates**. If Xbox returns to the dashboard, reopen Nexia so paired reporting can finish. There is no need to repeat the LBP1 test.

- **PS3 game updates**. At startup Nexia checks PlayStation for recognized game IDs and versions after scanning Xbox and USB storage. A newer version appears in Games. Press **Menu → DLC & Updates** to review, retry or install. Firmware is required. Nexia checks the download size, SHA-1, game and version for each package. Completed updates stay installed if a later download stops. Community patch definitions also refresh at startup. Individual switches remain under **Patches** and can depend on the game version.
- **DLC**. Search or browse 397 US LittleBigPlanet and LittleBigPlanet 2 catalog entries, including Special Edition indicators. The list is partial. Catalog entries supply names and IDs only. To install, provide packages you own and any matching licenses. Nexia also matches exact game IDs outside the catalog. A recognized, single-file add-on in a dedicated DLC directory can be disabled and enabled again for all profiles.
- **Sources**. Use PKG and exdata on USB, or select packages in the new NexiaGameShare.py and connect from DLC & Updates. License sharing is optional. Only use it on a trusted private network. Review one add-on or all ready packages before installing. Refresh Games with Y after changing drives.
- **Phone links**. If the source returns HTTP 400 before any data arrives, Nexia retries once on a fresh connection. Partial files and license requests are excluded.
- **Renderer and reports**. The renderer rechecks late GPU signals before recovery and protects in-flight work from early reuse. Fixed a mismatched release in the optional multithreaded RSX path. Paired reports can distinguish a delayed monitor, the last display step, GPU waits and certain native exits. The LBP2 interruption still needs console verification. LBP1 graphics settings and cache limits are unchanged.

## Xbox beta 0.1.35.82

Install over .81. Keep your existing games, profiles and saves.

- **Automatic game updates are on by default.** Nexia checks recognized local and USB games, then downloads and installs their PS3 updates one game at a time while the menu is idle. Downloads may total several gigabytes. **B** pauses the queue after the current safe step. Installed updates remain in place and may change compatibility with community patches. Under **Games → Menu → DLC & Updates → Automatic game updates**, adjust the library or a single game. **Check for game updates** refreshes the list manually. If an update is still available at launch you can update and play or use the installed version.
- **Update connection.** Nexia handles the exact redundant Sony root certificate in the PS3 update service response. It still verifies server identity and trust. If the service is unavailable, 31 editions have built-in update lists. The backup index covers 4,220 serials with matching XML hashes from two archives. Other supported lists can be retrieved from fixed GitHub snapshots. Backup lists may lag Sony. Packages come from PlayStation and are checked for game, version, size and digest.
- **Disc startup.** Playable discs skip optional demo and extras folders on boot. Nexia now installs required built-in packages in order and reports which step failed. Try existing LBP3 and inFAMOUS copies before replacing any files.
- **Official DLC.** Use **Games → Menu → DLC & Updates → Download DLC**. The US LBP1 and LBP2 catalog has 397 official entries, with included items marked separately. Nexia requests the selected file from PlayStation using community-maintained metadata and checks its full digest, size and content ID. Availability of older files varies. Installing a package does not guarantee in-game access. Personal matching .rap files from USB or a private Nexia Game Share session can be paired during installation. No licenses are included.
- **Search.** Click the left stick or press F3 to search. Search DLC covers the complete list across pages. Search fields also filter Games, Install, Settings and long lists. Use B to clear a list filter or return.

The certificate replay, simulated installation and menu tests do not replace a live Xbox test. For LBP2 Special Edition, the backup list includes 26 packages from 1.06 to 1.33 totaling 3.31 GB.

## Xbox beta 0.1.35.83

Install over .81 or .82 to keep your data. This build includes .82's automatic PS3 game updates, manual checks, searchable DLC catalog and disc startup changes.

### LittleBigPlanet Online

Highlight a supported game in Games, press Menu and choose **LittleBigPlanet Online**. Offline play remains available.

1. Install game updates before patching. **Prepare Refresher on USB** downloads [Refresher 2.3.4](https://github.com/LittleBigRefresh/Refresher/releases/tag/v2.3.4) for Windows x64 to the RPCS3 folder on your existing drive. Nexia checks the archive's SHA-256 and leaves existing files intact. The download QR opens the upstream release page for other platforms.
2. Back up your game data and fully quit Nexia before moving the drive. Extract the archive on a computer. In Refresher choose **Patch LBP1/2/3 for RPCS3**, select the drive's RPCS3/dev_hdd0 folder, then select the right game and provider. [Beacon's setup guide](https://www.lbpunion.com/beacon/) covers its supported patcher. Nexia cannot run the desktop program on Xbox.
3. Return the drive to Xbox and choose **Check this game’s patch**. This checks the active game file and the shared Patchwork setup, including signs of a stale backup after a game update. A successful file check does not confirm live connectivity.
4. Create or check your RPCN account and enable RPCN for the selected game. For Beacon, use **Register with Beacon** on your phone. Use the exact RPCN name with a separate password, verify the email and follow Beacon's account prompts. The QR codes contain only public links.
5. Try connecting in the patched game. If the first attempt needs approval, open **Approve Beacon connection**, sign in, rescan if needed and approve only your own recent RPCS3 connection. Retry in the game.
6. **Enter friends’ join code** sets Patchwork's shared Join Key on compatible setups. Enter 1–15 letters, numbers, hyphens or underscores. This key is stored in plain text for patched games on the drive. Never use a password, email token or verification code.

### DLC

- **Games → Menu → DLC & Updates → Official level kits** groups the US LBP1 and LBP2 kits. Pick one, or review the remaining PlayStation downloads together. The batch excludes installed kits, items included with your edition and user-supplied packages. Downloads, compatibility and in-game access can vary.
- For an LBP1 or LBP2 DLC collection on USB or Game Share, choose **Ready to install**. Nexia reviews the region and number of EDAT files before extraction. It rejects conflicting files in the shared DLC directory. Keep a backup in case a failed install leaves partial files. **Installed** reports individual detected items. A collection can still appear under **Ready to install** while its source is connected.
- No DLC archives or license keys are included in this public release. A protected item may require a separate license. Console testing is still needed for live downloads, in-game access and community matchmaking.

## Xbox beta 0.1.35.84

Install over your current beta. Includes .82 and .83 changes.

- Startup game updates run in the background by default while you browse Nexia. The footer shows the game, package and download percentage. Press **Y** or **F5** to see details. Select **Run in background** to return to the library. With progress open, **B** pauses automatic updates.
- Select a game and choose **Pause and play** to interrupt the queue. The current download can stop. An installation already writing files must finish before the game starts. Updates resume after returning to Nexia. Completed packages are kept. An interrupted download restarts from the beginning of that package.
- Under **Games → Menu → DLC & Updates → Automatic game updates**, toggle **Run startup updates in background**. The library and per-game switches still control automatic installs. **Resume automatic updates** restarts the queue after a manual pause.
- Keep Nexia open and the USB drive connected. Other installation and drive-management operations wait for the active job. Manual installs and **Update and play** keep their progress screen. The app does not perform installs during gameplay or while suspended by the Xbox dashboard.

## Xbox beta 0.1.35.85

Install this update over your current Nexia beta on the same drive. Keep your games, profiles and saves in place.

- Fixes an issue introduced in .82 where pressing **A** played the click sound and animation without launching the game or opening an Install entry. Nexia now accepts a click on the row or its content and ignores clicks on rows removed by a search or scan.
- **Menu → Start game** is a second way to launch the highlighted copy. A game update check or USB scan can refresh the list without dropping controller focus from the selected entry.
- Includes background startup game updates, enabled by default while browsing Nexia. Press **Y** to view progress, **A** to return to browsing or **B** to pause. Select a game and choose **Pause and play** to resume updates after gameplay. An active extraction finishes first. Interrupted downloads restart just the current package.
- Change this under **Menu → DLC & Updates → Automatic game updates → Run startup updates in background**. Keep Nexia open and the drive connected. Installs pause during gameplay. Xbox suspension stops background work.

The first console check is to launch an existing game with A, then try Menu → Start game. Also try a filtered result once the automatic update check finishes.

## Xbox beta 0.1.35.86

Install over the current beta on the same drive. Leave your saves and caches in place.

- **Games → Menu → LittleBigPlanet Online → Fully offline** disconnects Network and PSN for just that title. If LBP1 blocks LittleBigStore, try this before launching, then check **My Content**. An installed pack still needs the matching game region, version and any required license. Some packs only add costumes. Community play requires an online connection.
- **Online via RPCN** reconnects the selected game. There is also a switch under **Network**. For a first setup, update the game, choose **Prepare Refresher on USB**, follow the Windows steps, reconnect the drive and choose **Check this game’s patch**. Complete account approval and review the server terms yourself.
- Compatible Patchwork setups can select **Beacon**, **Bonsai (Refresh)** or **Infinite** with the controller. The server and friends’ join code are shared by all patched games on the drive. Switching servers requires confirmation. These independent services use HTTP in game. Refresher advises caution with Infinite. Use a separate password and clear the join code before switching if you want to keep it private.
- Startup checks continue. Automatic installs pause for that title when Nexia detects an executable backup, a potentially modified executable, an unreadable installation or an enabled matching community patch. Review the update under **DLC & Updates**. An approved update can still replace the active executable and require repatching. Keep backups and check the game version before reusing an old original.
- Additional checks screen DLC package contents before installation. The installer rejects entries named EBOOT.BIN.ORIG. No game files or licenses are bundled.
- LBP1 (BCUS98148) can borrow another graphics worker during large backlogs when memory and audio allow, prioritizes repeated HUD requests and adjusts long waits in the pod. Resolution and effects stay the same. After a game update, new code may still need a first compile. PPU startup now schedules branch-heavy jobs earlier and records cache hits and phase timings in the local log.

For a console comparison, revisit the pod after the first load, then quit the game normally and launch it again. Compare the second load and one minute standing still in the pod.

## Xbox beta 0.1.35.87

- USB disc downloads default to **E:/PS3ISO/**. Games on D: are labeled **Xbox internal D:**. If E: is missing, selecting USB will never send downloads to D:.
- If you moved your games, connect the USB drive before opening Nexia. Keep **RPCS3/dev_hdd0** and **PS3ISO** at the root of E:. Nexia recognizes an existing profile with installed game data or saves on E: and follows it when the previous D: library is gone or empty. No file edits are needed.
- When both libraries contain game data, Nexia keeps the previously selected library and leaves the other copy intact. Reconnect a missing saved drive and restart Nexia before playing. Confirm your player profile and game version before saving.
- In **Games → Menu → LittleBigPlanet Online → How to patch on PC**, verify the active PS3 folder. Back up the data and fully quit Nexia before moving the drive. Select the USB's **RPCS3/dev_hdd0** folder in Refresher on Windows. Reconnect the drive and choose **Check this game’s patch**.

## Xbox beta 0.1.35.88

- LittleBigPlanet 2 (BCUS98372) gives the game more CPU time during heavy SPU compilation and spaces out display timing retries when the event queue is full. Skipping the narrated intro still works through the game's own controls. The dashboard exit needs a Series X retest.
- A background writer saves shader data so compiler workers can handle new graphics while disk writes finish. If the queue fills, a shader can stay usable in memory without being saved for next launch.
- Nexia can reuse compatible local Vulkan caches after moving a game library between internal storage and USB. It checks the game executable and driver identity and ignores empty snapshots. The renderer also checks fragment constant bounds before copying data.
- Install over .87 in Game mode with the same drive connected. Keep the existing caches, online patch and graphics settings for the first comparison. Skip the narrated LBP2 movie once and check whether the game reaches playable movement.

## Xbox beta 0.1.35.89

- Already paired under **Settings → Crash reports**? Nexia now sends SPU startup timings and automatic snapshots when guest frames stop for about 3, 10 and 30 seconds. It also records when frames resume. The monitor ignores normal pauses, suspend transitions and time before the first game frame. A slow load can trigger a snapshot.
- Snapshots include numeric wait categories, graphics and SPU activity, video progress and memory usage. A random ID groups each launch. No player names, game files, raw logs, URLs or guest addresses are included. Delivery retries in the background. Disconnect in Crash reports to turn uploads off.
- Gameplay SPU mode can read previously saved code while preparing the interpreter when memory allows. Startup also avoids unnecessary debug output and extra buffer copies. The first run after updating may have to rebuild some objects.
- During heavy LittleBigPlanet 2 compilation on automatic settings, some spare graphics workers can briefly yield when several driver calls run long and frames stop advancing. This is a targeted change for the intro transition. A fix for the freeze is still unconfirmed.
- Update over .88 in Game mode. Keep your existing caches, USB library, graphics settings and online patch. No manual test or log upload is required.

## Xbox beta 0.1.35.90

- Graphics that stay missing across frames get priority in the automatic compiler queue. Equally urgent jobs can favor a different shader pair when workers are already translating the same pair. Older requests keep reserved turns.
- If the exact pipeline becomes available during the existing thread yield, Nexia can draw the object immediately. Some new effects and scenery may still appear late on first use.
- A clean game exit can save translated shaders privately on the Xbox. The next launch can reuse matching translations on this build. A mismatch or damaged cache triggers normal compilation. The cache is capped at 8 MiB per game and 96 MiB overall. An empty LocalState/no_spirv_cache file turns this extra cache off.
- LittleBigPlanet 2 can wake a waiting SPU sooner when repeated late signals hold up the renderer. Gameplay mode also reuses SPU analysis memory and prioritizes recently active code during large compilation bursts.
- Paired diagnostics now measure frames with skipped draws, consecutive affected frames, pipeline preparation time and cache reuse. They contain counters and timings only. Missing graphics can still have other causes.
- Update over .89 in **Game** mode. Keep the same caches, library, online patch, audio and graphics settings. The first run on a new build may recompile some code. Exit the game through Nexia to save the new cache. The goal is smoother 30 FPS gameplay with fewer missing objects. Xbox results are still being evaluated.

## Xbox beta 0.1.35.91

- Update over .90 in **Game** mode. Keep the existing app, game library, saves, online patches and caches. Quit running games through Nexia before updating so it can save new shader translations.
- Nexia automatically reuses compatible .90 shader translations and Gameplay SPU objects on the same Xbox. Future package version changes alone no longer invalidate those private caches. The two compilers have separate compatibility checks. New effects, changed game code, different compiler inputs or damaged files can still require work. Startup still analyzes SPU programs and links native objects.
- LittleBigPlanet 1 (BCUS98148) keeps the previous glass and particle buffer fixes. Nexia now renews protection after a read and prepares new shaders for those small buffers before using them. Ordinary scenery still compiles in the background. Preparing a new input shader can briefly delay a frame. The direction of bubble and rope particles still needs confirmation on Xbox.
- Automatic reports retain SPU cache hits and startup times, shader reuse, missed draws and frame timing. The extra per-buffer counts are local. For a useful comparison, pop a few score bubbles in a level, exit through Nexia and revisit it. No cache reset is needed.

## Xbox beta 0.1.35.92

- Install over .91 in **Game** mode. Keep your saves, game updates, online patch and caches. No new pairing, USB changes or cache reset are needed.
- **LittleBigPlanet (BCUS98148)** keeps the .74 two-buffer synchronization and paired glass. The renderer now tracks color writes to those inputs throughout the pass, including writes between a read and the next lock. This works with **Write color buffers** on or off. It also recognizes relocated 128 × 72 inputs when both ends map back to the same guest memory. These changes target the recurring upper-left bursts from bubbles, ropes and explosions.
- **LittleBigPlanet 2 Special Edition (BCUS98372)** uses the game's registered main-memory tiles by default, even with a custom online configuration. An explicit per-game setting still wins. You can change **Game Settings → Advanced → RSX memory tiling** and relaunch. When the spacing between rows changes, the Xbox renderer now rebinds color and depth buffers. The LBP2 display path also rejects incompatible cached row layouts and respects the first pixel offset when copying a linear image.
- LBP2 can reuse a recent SPU wake opportunity during repeated late frames. The fast MLAA path also recognizes two additional exact programs on this edition, using [Whatcookie's existing recipes](https://github.com/DestinationHome/Destination-Home-Online/blob/801bceb6cb6bd1365ef3a0d9032a513cef37811c/RPCS3/Patches/patch.yml#L9161-L9192). It checks the loaded image and leaves game files untouched. As with the original optimization, edges may look sharper when active.
- **SPU startup** can fill spare cache space with short blocks previously compiled each time. Larger blocks have priority. The first launch populates new entries for subsequent launches. The reviewed .90 and .91 objects and shader translations remain eligible.
- **Paired diagnostics** now flag inactive buffer transfers, track skipped input draws, display sources and MLAA status, and distinguish synchronization from presentation delays on frames over 34 through 50 ms. The last gameplay interval goes into the local queue before a clean exit. Only numeric measurements are sent. No screenshots or raw logs are collected.
- Automated checks cover the data paths. Correct particle direction, the tutorial image and sustained 30 FPS still need Xbox confirmation.

## Xbox beta 0.1.35.93

- **LittleBigPlanet and LittleBigPlanet 2 Special Edition** (BCUS98148 and BCUS98372) can put spare graphics workers to use sooner when several new materials appear together. Automatic mode counts graphics jobs already running as well as those waiting. It keeps the existing worker limits, memory checks, audio handoffs and LBP2 stall protection.
- Menu-like draws receive priority on their first request, including in LBP2. The renderer recognizes a common draw pattern that can also occur outside Popit. A pipeline still missing across consecutive frames can receive a temporary priority boost even at the end of a short queue. LBP1 keeps its vertex refresh, glass and particle fixes.
- On Xbox, when another worker is preparing a shared vertex shader, a worker can start its own fragment shader first. The renderer still requires the matching shaders and render state. Resolution, effects, audio settings and existing cache formats are unchanged.
- Update over .92 in **Game** mode and keep your caches. Check the first Popit open and a new area, then revisit both. Some effects can still appear late while the driver compiles them for the first time. Console timing is unverified.

## Xbox beta 0.1.35.94

- In LittleBigPlanet 2 Special Edition (BCUS98372) and the original inFamous, automatic graphics compilation favors materials the current scene still requests. During large bursts, every eighth claim goes to the oldest job. The renderer yields less often on repeated misses and still checks for a matching completed pipeline. It can still take time for new scenery to appear.
- In LittleBigPlanet (BCUS98148), large bursts of completed graphics copies can go to the GPU earlier. LBP2 can group small texture conversions toward the same 16 MiB threshold and submit at an existing safe pass boundary. The resolution, glass, particle synchronization and audio settings are unchanged.
- inFamous now shares CPU time between SPU optimization and new graphics. An empty SPU cache learns blocks from gameplay instead of guessing them at boot. Previously saved blocks still load. The logo crash and performance in busy areas need a console retest.
- The automatic optimizer counts jobs still running when its memory budget shrinks. Compatible .92 and .93 caches remain eligible. Manual compiler limits still apply.
- Paired private crash reports now cover the restart loading path, link a fatal incident with numeric log counters from that launch and identify a SPURS kernel or zero STOP with a zero opcode. No raw logs, messages or thread names are uploaded.
- Update over .93 in Game mode. Keep existing caches and settings. The main comparisons are LBP2's first Popit open and end of the tutorial, LBP1's level entry, and the first busy area in inFamous.

## Xbox beta 0.1.35.95

- Automatic graphics compilation can borrow up to eight existing workers in deep queues. The extra two need 16 and 32 waiting jobs respectively, adequate app memory and spare guest CPU time. Real draws take precedence over predictions. The first visible burst can get a priority boost without waiting for another frame. Manual thread limits stay in effect.
- With automatic graphics and the disk cache enabled, Nexia learns the order in which each executable first uses its pipelines. It saves at most 4,096 numeric hints in a small local file on clean exit. After two nearby matches on a later run, it favors the next 64 likely pipelines when trimming the cache and can rebuild one previously evicted pipeline in the background. Only exact validated pipeline keys can be used for drawing. A new scene still needs to compile any never-seen programs.
- Heavy scenes can spread two early GPU submissions farther apart. Low-latency games can submit accumulated uploads earlier. Repeated blend constants and stencil references on the same pipeline can skip redundant commands within a render pass. The rendering resolution, edge smoothing, frame limits and synchronization checks are unchanged.
- Direct updates to small mask textures and rewritten single-level color textures can invalidate stale graphics sooner. This targets missing text such as story credits. The existing LittleBigPlanet 2 protection stays enabled.
- Update over .94 in Game mode and keep your caches. Compare the first visit to a new scene with a repeat visit after a normal exit. Check story credits and level entry in LittleBigPlanet, the first Popit and end of the tutorial in LittleBigPlanet 2, and the title screen and opening sequence in inFamous. The local log reports how many predicted pipelines were ready before use.

## Xbox beta 0.1.35.96

- Busy scenes do less work per draw. The renderer updates changed descriptor slots, reuses up to 16 recent resource sets per eligible table and can bind just the changed vertex or fragment set. A cache hit requires the same command recording, pool generation and full resource identity. Timing, viewport, texture and render pass checks also avoid redundant work.
- When a visible overlay is the only reason an exact BGRA8 frame needs an intermediate image, the renderer can copy that image before drawing the overlay. Scaling, calibration, capture and multisample paths keep their existing behavior.
- Automatic pipeline management now uses the learned scene order when choosing what to discard under memory pressure. It can favor up to 256 upcoming states, use existing cache timestamps to fill gaps in the order and revisit previously evicted states. Actual rendering still requires an exact pipeline match. The local log separates repeat misses from new states and new shader work.
- Mounted read-only ISO files can read ahead up to 64 KiB for adjacent small reads. Contended or unsuccessful speculative reads fall back to normal reads. A full dedicated VBlank queue backs off on repeated retries while mixed events stay urgent.
- Update over .95 in Game mode and keep the caches. Graphics quality, timing defaults and per-game settings are unchanged. For comparisons, check the inFamous title screen and first sequence after Start, LittleBigPlanet level entry, and LittleBigPlanet 2 tutorial videos and the first Negativatron appearance. Let the game exit normally to save its learned order.

## Xbox beta 0.1.35.97

- During sustained heavy drawing, the Xbox renderer can send up to two extra batches to the GPU at safe boundaries. Groups of ordinary texture uploads can also reach the GPU earlier. Consecutive compatible draws reuse an index buffer binding, and the shell defers refreshing an old image during readback for up to five seconds.
- Scene prediction resists switching back to an earlier scene on a single material match. Visible work can supersede queued predictions. With sufficient memory and disk budget, a second shader pack can hold up to 8 MiB of additional translated shaders. Existing packs remain usable.
- Paired automatic reports now associate the longest final GPU wait in each sample with its draw counts, geometry, uploads and preceding frame. They also separate texture transfer waits from cleanup waits and record why shader entries could not be saved. The longest gap between displayed frames can occur on a different frame.
- Update over .96 in **Game** mode and keep existing caches. The changes leave image quality, frame limits and game settings unchanged. Compare the first sequence after Start in inFamous, level entry in LittleBigPlanet and the transition from the wooden machine to the planet in LittleBigPlanet 2. A repeat visit after a normal exit helps measure what the caches saved.

## Xbox beta 0.1.35.98

- Paired consoles wake the incident monitor on a fatal error. A dedicated sender handles fatal and interrupted runs ahead of routine gameplay uploads. The report identifies the first recognized error and source using numeric codes. If the app closes before sending, the next launch checks the saved incident and matching log for evidence. A sudden exit can still leave no fatal signal. Raw messages, paths and addresses stay on the console.
- Reports preserve the last observation before a monitor delay and the highest sampled memory reading when timestamps allow. The audio report now counts eight-channel blocks, surround and bass activity, bass-only blocks and audio suppressed by gain. It never records sound.
- Games using a single audio port can get up to 10 ms to supply a late block when the output buffer has enough sound. In scenes with heavy drawing, a burst of texture uploads can reach the GPU earlier using an existing submission slot. The shader compiler rejects invalid modules before linking and preserves cached code on memory or device errors.
- Update over .97 in **Game** mode and keep your caches and pairing. Graphics quality, frame limits and channel routing are unchanged. Check the inFamous opening for impact sounds alongside voices, the LittleBigPlanet 2 wooden-machine cutscene and LittleBigPlanet level entry. If a game returns to the dashboard, reopening Nexia lets it send queued reports.

## Xbox beta 0.1.35.99

- The Xbox mixer retains the actual guest times of the last 32 committed blocks per port. Looking up a recent playback tag after a stall or catch-up now uses the original time. Opening a port or reconfiguring the backend clears its transient history. The mix and channel routing are unchanged.
- The renderer can submit completed uploads at a closed pass after a draw group or before the first draw at a framebuffer change. Large uploads still use the original two early submission slots. Ordinary target changes reserve the second slot during bursts. No new quality or frame limit setting is required.
- The translation cache can use a third 8 MiB pack when sufficient memory is available beyond the compiler reserve. The original two files remain compatible. New entries persist after a clean exit, subject to the existing disk quota.
- Paired reporting keeps short end and recovery windows that can otherwise disappear after a full minute rolls over. A delayed monitor poll preserves activity across the gap, including audio requests, graphics completions and display events. Guest observations continue at a lower frequency after 31 seconds on one frame. Reports remain numeric. No samples, audio signatures, file paths or guest addresses are sent.
- New gameplay rows have 402 fields. Indexes 365–374 cover historical timestamps, repeated mixes and output health. Indexes 375–379 record submission causes, with bits 1, 2, 4, 8 and 16 for target change, mixed upload, large upload, post-clause upload and label wait on the peak fence. Indexes 380–386 track excess time above 34 ms in intervals through 50 ms, sound after supplied quiet and overlap with long frames, short reads and adjacent repeated blocks. Indexes 387–396 describe the longest observed monitor gap of at least two seconds including a stale heartbeat mask for frames, main, overlay, presentation and shell. Indexes 397–401 cover front and center activity, left/right differences, matching sequences and their maximum period in blocks. A repeated phrase can be deliberate. Counters alone do not identify dialogue. A 365-field fallback keeps the 4 KiB transport limit.
- Compare the same scenes at default settings. Check a LittleBigPlanet level entrance and speech, the LittleBigPlanet 2 online connection and end of the tutorial, and the first inFamous sequence after Start. A console retest is still needed for timing, audio and stability.

## Xbox beta 1.4.0.0

- This is the first 1.4 release of Nexia RPCS3 for Xbox. Update over .99 in Game mode and keep your pairing, saves, caches and settings. The app identity, resolution, antialiasing, frame limits and audio routing stay the same.
- During repeated video-sized uploads, a late frame can now trigger an earlier transfer at a safe pass boundary. A sustained heavy scene can start its first geometry batch sooner. Both paths share the existing submission limits. They apply by workload across games.
- When several polling audio ports go empty together and two long waits fail to recover anything, the mixer can shorten subsequent retries to 12 ms. This resets on recovery or a port restart. Partial writes and the first waits keep their previous protection.
- On Quit, the renderer still captures the final pipeline cache while the device is alive. A bounded worker can now finish local file checks and replacement after the renderer returns. An immediate restart can use the last complete cache while a write is pending.
- Paired reports separate the longest gap between graphics submissions from the longest display wait. They include render-stage timings, repeated audio on individual ports, and the last shutdown step during a long gap. No audio samples, signatures or filenames are sent. A match can be an intentional loop.
- Console timing and stability still need a retest. Check speech during a LittleBigPlanet level, the scoreboard video and cutscene in LittleBigPlanet 2, and the opening sequence in inFamous. If a game stops responding, reopening Nexia lets it send any queued reports.

## Xbox beta 1.4.0.1

- Update over 1.4.0.0. Graphics quality, game timing, save data, profiles, pairing and controls keep their previous defaults.
- On paired consoles a separate local record preserves the first fatal classification and SPU context if the reporting worker loses its chance to run. Recovery checks the launch ID. It distinguishes C++ termination, allocation failure, heap guard faults and native exceptions. An interruption without positive evidence remains unconfirmed.
- Gameplay reports now summarize the last 16 frames, the last renderer milestone, Vulkan presentation errors, memory headroom and audio progress. During a long watchdog gap the milestone is sampled when the monitor wakes. Busy or memory-heavy sessions checkpoint more often. No game assets, addresses, sound or raw logs are sent.
- Dense scenes reuse recently matched descriptor sets and spread the existing two early submissions over more of the frame. Background pipeline saves defer during recent upload bursts or stalled frame delivery. Final saves are unchanged.
- When every polled audio writer is missing and a graphics signal is pending, the first hold is limited to 24 ms. Existing shorter limits still win. Partial refills retain their usual protection.
- Retest speech and level entrances in LittleBigPlanet, the scoreboard video and post-tutorial cutscene in LittleBigPlanet 2, and the intro through the first playable streets in inFamous. The GPU overlay estimates RSX thread activity. Physical GPU headroom and console frame rates still require measurement.

## Xbox beta 1.4.0.2

- Paired incident reports include the last instrumented operation and its source line across eight parts of the emulator, alongside the previous poll. Use the matching release tag to interpret line numbers. These are observations before calls, not stack traces. An interrupted session alone cannot prove a fatal error.
- Quit now wakes the watchdog and retains recovery data when leaving the pause menu. Checkpoints distinguish shutdown stages and the current worker join number. A normal pause or suspension still suppresses freeze detection. Background pipeline snapshots stop starting once Quit is confirmed.
- An initial mixed scene can submit 8 MiB of fresh uploads after 256 draws at an eligible boundary. Small useful batches can start earlier while the guest waits for a signal. The signal is still required.
- Large, already late scenes can submit a third geometry batch under the existing safety checks. The inbox counts these submissions and samples graphics binding and program setup costs. No title checks, resolution changes or frame cap changes.
- Test level entrances and speech in LittleBigPlanet, the post-tutorial transition in LittleBigPlanet 2, and the first streets and Quit in inFamous. If Xbox returns to the dashboard, relaunch once to recover any pending reports.

## Xbox beta 1.4.0.3

- Install over 1.4.0.2. Keep your profiles, pairing, caches and default graphics settings.
- Correct index counts for native triangle fans with several ranges. Close each separate line loop inside the uploaded buffer and keep polygon boundaries intact when a restart marker splits a range.
- Let background pipeline cache saves yield to game reads between chunks. The requested delay is capped at one second per snapshot and stops on Quit. Final saves skip this delay.
- In dense scenes, allow a safe geometry submission while a pending upload waits for the render pass to close. Space out small follow-up submissions when there is no fresh upload.
- Paired reports now split the time above 50 ms per frame by the dominant wait, record the workload on the longest frame and check whether file reads overlap cache writes. Source checkpoints distinguish index binding, individual draw paths and the display copy. Restore delayed Quit reports and separate recovered errors by launch.
- Test decorations and a longer level in LittleBigPlanet, the wooden ride through the tutorial transition in LittleBigPlanet 2, then the first streets and Quit in inFamous. If the Xbox returns to the dashboard, reopen Nexia once to send the recovered report.

## Xbox beta 1.4.0.4

Paired gameplay and incident reports identify LittleBigPlanet (1), LittleBigPlanet 2 (2), LittleBigPlanet 3 (3) and inFamous (4). The final number in the 524-field gameplay row or 60-field incident row is the game code. Zero means unknown. Older and shortened reports without a code carry no direct identification. The Xbox uses locally available game metadata and sends only a fixed category.

- Count only complete quads, keep restart boundaries separate and expand triangle fans into triangle lists before submission. This limits the rewrite to the indices used by the draw. Preserve winding, flat shading and line loop separators.
- Reuse a working set of 64 primary command buffers once their work retires. All 512 remain available during bursts. Space out early submissions in very dense scenes and start large uploads sooner when leaving a light scene.
- For large, fully indexed shader caches, prioritize previously used combinations, the opening sequence and each shader stage. Keep remaining recipes available for prediction and first use. Existing disk caches and rendering settings are preserved.
- Paired reports can now distinguish a single unreturned draw from repeated calls at the same source line. They include its age, primitive, topology, index format, ranges, descriptor changes and upload volume. Frame summaries also separate slow intervals without game geometry and report pipeline binding reuse. These counters identify where to investigate. They cannot establish a crash cause on their own.
- With defaults, try the LittleBigPlanet intro and the same 3D decoration, the LittleBigPlanet 2 tutorial transition, a repeatable area in LittleBigPlanet 3, then street gameplay and Quit in inFamous. Reopen Nexia after a dashboard exit so it can deliver the recovery report.

## Xbox beta 1.4.0.5

- Indexed triangle strips with restart enabled now process the guest separator before the draw. This avoids the driver's index-width-specific restart path and preserves triangle order across separate runs. Check the same LittleBigPlanet 3D decoration and LittleBigPlanet 2 transition for a repeat interruption and visible geometry differences.
- A short draw sequence with repeated large uploads and expensive texture work can use the first existing early submission slot at a render target change. There is no new wait or increase in the submission budget. Dense draws can bypass descriptor commit routines for unchanged tables and use a cheaper geometry progress update.
- Gameplay reports keep the game code at column 523 (zero-based). The 568-field format adds strip use, workload timing, skipped draws during uploads, outstanding pipeline work and descriptor changes. The four groups are exclusive, in order of priority. A frame goes to uploads of at least 3 MiB, otherwise at least 4,096 geometry ranges, otherwise lighter geometry, otherwise no geometry. Compare the pod and a repeatable level separately, then the same street in inFamous. These groups do not identify locations.
- The 66-field incident tail keeps the game code at column 59. It adds draw state, descriptor changes, separator count, allocated vertices, pipeline binds and color targets. Optional numeric driver summaries cover pipeline creation and loading, command list close/reset and allocator reset. A limited driver log or an abrupt exit can leave this evidence missing. Raw driver text stays local.

## Xbox beta 1.4.0.6

- The Vulkan renderer now prepares each draw pipeline for the actual render target. It omits depth and stencil state for absent attachments and ignores blending on targets with no writable channels. Old fan and strip recipes are matched to the current Xbox geometry path during preload. No new pipeline retry or render-quality fallback was added.
- Visible materials that have waited over half a second get an earlier turn in a long queue. Background driver-cache snapshots wait through the first two minutes and defer while compilers are busy or memory is tight. Quit still saves the cache. Small graphics descriptor tables that require immediate updates can be written directly.
- Gameplay startup reuses the validated PPU object when linking the same buffer. The private SPU cache can now hold 6,144 entries within the existing byte limit. SPU replay skips store analysis when no store can move or be removed.
- Paired incident reports preserve the first Vulkan failure and the failed pipeline settings when available. The report can include a recognized Direct3D error from this launch. Driver text, shader data and addresses stay local. An earlier failure may be unrelated to a later fatal error.
- Install over the existing beta. Keep the same settings, drive and caches. Try the same LittleBigPlanet decoration, the LittleBigPlanet 2 tutorial transition and video, a level entrance in LittleBigPlanet 3 and the same street in inFamous. Please compare the first and second visits. These changes still need console testing.

## Xbox beta 1.4.0.7

- Emergency startup fix for LittleBigPlanet and LittleBigPlanet 2. Both reports showed a rejected Direct3D pipeline during shader preload. The Xbox driver surfaced the failure as a Vulkan host memory error.
- Nexia keeps both shaders from old restart strips and waits for an actual draw to select the right geometry. For triangle strips, both shader identities now participate in driver cache lookup. The first launch may take longer while the driver prepares these pairs. Existing save data, settings and caches stay in place.
- If the driver still rejects a strip and its current diagnostics confirm an invalid pixel stage combination, Nexia isolates that exact pipeline for the renderer session. The affected effect may be missing. The app makes no second pipeline attempt. Other Vulkan failures keep their usual handling.
- Update in place in Game mode. Check that both games reach their intro, then try a decoration in LittleBigPlanet and the tutorial transition in LittleBigPlanet 2.

## Xbox beta 1.4.0.8

- The audio mixer uses short hardware waits when the device queue is low or Windows recently woke it late. A single polling stream keeps the last ready block at normal cadence when the device has enough sound. An unfinished write gets a bounded check. Event-driven audio sheds catch-up debt after queue pressure while the host has sufficient reserve. Output sample rate and playback speed stay unchanged.
- Background Vulkan cache saves wait for a quiet window. Renewed game reads or audio pressure can postpone a write between chunks. If the pause budget runs out, Nexia discards the unfinished snapshot and preserves the previous cache. A busy title may save less frequently.
- Repeated stalls with heavy texture work can start the next upload earlier at a closed render pass. This uses the existing submission budget. The 1.4.0.7 shader pairing and pipeline failure handling are unchanged.
- Compare the LBP1 startup, decorations and tutorial, LBP2 dialogue into the pod, an LBP3 level and cutscene, and inFamous street audio. The new scheduling needs console testing.

### Paired gameplay measurements in 1.4.0.8

The 568-column row keeps its zero-based game code at 523. The following additions use inactive trace fields only. Check the client version and column 288 before decoding them. No sample data, event payloads, guest identifiers or sound signatures are included.

- When bit 0 of 288 is clear, 289–291 describe VBlank and 292–294 describe audio MIX. Each triple counts full-queue episodes, first PPU removals after a full queue, and peak elapsed microseconds to that removal. Episodes can span windows. Discarding a queue does not count as delivery. Columns 295–297 count startup observations, those with file or save waits and those with network waits. The startup probe samples once a second while frames move for the first five minutes. A wait can be unrelated to the visible scene. Column 298 counts matching audio blocks in repeated eight-block phrases across an input gap.
- When both low bits are clear, 300–305 give separate peak per-frame microseconds for sampled sampler work, framebuffer setup, query handling, swap waits, cleanup and blits. These intervals can overlap the older stage timers. Columns 307–314 give mixer waits late by at least 2 ms, those late by at least 10 ms, total microseconds late for the first group, protected waits, blocks under MIX pressure, blocks with catch-up limited by consumer pacing, partial write checks and supplied blocks without a ready successor on any written port.
- With bit 1 set and bit 0 clear, 300–305 carry the first six audio measures instead. With bit 0 set and bit 1 clear, 307–309 carry the VBlank triple, 310–312 carry startup observations, and 313–315 carry phrase matches across gaps and both late wake counts. When both bits are set the original graphics fields are retained.

## Xbox beta 1.4.0.9

- **LittleBigPlanet audio.** Short gaps across multiple polling ports can use audio already queued for playback. The mixer preserves written silence, live samples and movie timing, and leaves a minimum reserve. After a long scheduling delay, it limits how long it waits for a missing event-driven stream.
- **inFamous.** Corrects cubemap directions that could distort the sky. Repeated draws in the same render pass can skip a redundant lookup. When the mixer repeatedly wakes late, a temporary priority change helps it return from sleep on time.
- **LittleBigPlanet 3.** Checks every required piece of a visibility query before collecting a result. Expensive query waits can trigger an earlier submission at a safe render boundary. Forced reads preserve actual visibility results.
- **Quit Game.** Idle Vulkan workers recheck shutdown on a timer. Cache saving receives the stop request before the compiler joins. Diagnostics identify the cleanup step and worker during slow exits.
- **Paired reports.** Adds source, mixer, Xbox output, loading, cubemap and visibility timings. Detailed interval logs stay on the console. Loading observations continue beyond the first five minutes.
- Update in place and keep existing settings, saves and caches. Console testing is needed to confirm the impact on audio, level loading, sky rendering and exit time.

## Xbox beta 1.4.0.10

- **Audio.** A game that repeatedly writes a sound block late can get a little more time to finish it when there is enough buffered sound. The mixer also spaces out refills when a single stream is struggling. Audio reports now measure nonquiet output directly.
- **Loading.** A full display event queue can wake its waiting producer as soon as the game frees space. Free-space checks skip an unused directory scan. SPU startup can retain more compiled objects per game within the existing overall cache limit.
- **Graphics.** Heavy visibility queries have an earlier opportunity to reach the GPU. Dense scenes spend less CPU work preparing repeated texture and descriptor updates. Vulkan pipeline creation still uses one attempt.
- **Quit Game.** Nexia releases idle command buffers in batches and lets pending shader writes finish alongside renderer cleanup. It waits for the writer before exiting.
- **Paired reports.** Added details for stalled calls, error categories, audio recovery, cubemap layouts, GPU waits, SPU cache misses and slow shutdown steps. Raw logs stay on the console.
- Update in place with your existing settings, caches and saves. Xbox testing is still needed to confirm audio, loading, frame times and sky rendering.

## Xbox beta 1.4.0.11

- **inFamous and distant scenery.** Corrected depth handling for distant geometry and flat far planes. Cubemap uploads now account for alignment between faces, and the texture cache rejects mismatched face layouts. Sky rendering still needs console verification.
- **Audio.** A single stream that repeatedly supplies late audio can use a short, bounded hold after an early refill. The mixer reacts sooner to severe scheduling delays when its buffer is low.
- **LittleBigPlanet 3.** After an expensive visibility check, the renderer can submit preceding geometry sooner. It still waits for the actual GPU result and keeps the existing submission limit.
- **Startup.** SPU timer blocks can be reused across launches at different memory addresses. The shader cache can use a fourth 8 MiB file when memory permits, with the same overall disk cap. This targets repeated compilation in LittleBigPlanet 2.
- **Quit Game.** Primary command buffers are allocated in a smaller initial group and reused more closely. All 512 remain available for heavy scenes.
- **Paired reports.** Added measurements for sky rendering, GPU queries, audio recovery, compiler time and resource cleanup. Long sessions keep the worst sampled stall visible in later reports.
- Update in place and keep existing settings, caches and saves. The first launch may rebuild affected timer blocks and vertex shaders. Compare the second launch for warm startup time.

## Xbox beta 1.4.0.12

- **Audio.** The mixer can request a priority boost during a long sleep when an audible multiport stream or a struggling polling stream is low on queued sound. It restores priority before the final timing check. Playback speed and the audio buffer target stay the same.
- **Loading.** LBP2, LBP3 and inFamous spend less time waiting on an existing backlog of trophy notifications. The emulator keeps all callbacks and the minimum pacing. Sustained sequential ISO reads can use more of the existing 64 KiB buffer.
- **SPU startup.** Warm launches can skip two redundant compiler passes on fully live, straight-line functions. The full verifier and cache compatibility checks stay enabled.
- **Rendering.** Repeated draws avoid rebuilding unchanged texture and vertex descriptors. After a long GPU wait on a short visibility query, the renderer can submit earlier geometry before the next query. It keeps the original submission budget, resolution and actual query results.
- **Quit Game.** New shader translations can share a smaller cache file when this reduces writes. Existing entries stay in place.
- **Diagnostics.** Paired reports now distinguish mixer wake delays, trophy phases, slow file reads, texture binding, visibility waits and cache writes. The local log also records compiler verification and shader preload time.
- Update in place and keep existing saves, settings and caches. Console testing is still needed for loading time, audio continuity and the inFamous sky.

## Xbox beta 1.4.0.13

- **Loading.** Nexia compares extracted trophy data with the selected language and current pack before installing. An exact match skips rewriting the entire directory. A changed pack still installs with the unlock database preserved. Recreatable PNG files no longer force a separate disk flush per icon.
- **File reads.** Independent read-only files on the emulated hard drive can load together. Sequential reads on the same handle keep their position protected.
- **Audio.** The mixer limits waits when a graphics event may depend on the next audio notification. It can gradually refill the output queue after the game resumes supplying complete blocks. Polling streams keep a reserve through late slot refills.
- **Quit Game.** With enough free memory, smaller shader cache files can hold new entries without rewriting a large existing file. The overall disk quota and Vulkan pipeline creation behavior are unchanged.
- **Controllers.** The stock Xbox layout supports six controllers and six concurrent profile slots. For a custom layout, select **Settings → Controllers → Enable unused player slots** and relaunch. LittleBigPlanet 1–3 retain their four-player limit.
- **Verification.** Update in place and keep the existing settings and caches. Compare the same startup and level twice. Check trophy history, audio during gameplay, time to return to Games, and the inFamous sky. Paired numeric summaries distinguish these steps without uploading names, files, audio or screenshots.

## Xbox beta 1.4.0.14

- **Audio.** When an established event-driven group stops providing sound during a graphics or MIX queue stall, the mixer can cover up to four missing blocks using queued audio. It keeps issuing notifications and waits for the queue to recover before borrowing again. A single polling writer gets more time to finish its last ready slot. The mixer softens abrupt transitions into and out of missing audio with a 1 ms fade.
- **LittleBigPlanet 3.** Recognized releases now default to handling registered RSX tiles in main memory. An explicit game setting still takes precedence. Tile conversion may increase rendering work. Local display memory and resolution stay unchanged.
- **inFamous.** Repeated indexed draws can reuse an exact vertex array layout. The renderer still resolves live addresses and fetches current vertex and index data for each draw.
- **Diagnostics.** Paired reports distinguish newly blocked PPU threads from recurring waits, record tile conversions and layout reuse, and identify audio recovery and reported HTTPS handshake errors. The network flags alone cannot establish why a game stopped producing frames.
- **Console checks.** Keep the existing saves and caches. Check speech and music in LBP2, the bottom edge of the pod and the previously frozen transition in LBP3, and compare the same busy route in inFamous. Check for missing geometry and audio on the move.

## Xbox beta 1.4.0.15

- **LittleBigPlanet audio.** After a loading stall, groups of writers that supply one block at a time can gradually restore queued audio once they deliver two complete rings. The mixer only restores time already borrowed. A new counter helps distinguish repeating sound from gaps without muting repeated music.
- **LittleBigPlanet 3 graphics.** Before reusing a temporary 2D texture, the renderer checks that the same surfaces cover the same areas. For eligible large textures it copies just the background pixels that remain visible. Complex layouts and tight upload space keep the full copy path. Resolution stays unchanged.
- **Rendering speed.** Busy scenes such as inFamous can reuse vertex layouts when buffers move and skip redundant work when the graphics bindings are still current. Triangle uploads and restarted strips use shorter processing paths. The previous skybox fix remains in place.
- **Diagnostics.** Automatic reports measure audio recovery, repeated phrases, texture traffic saved, rejected texture matches and renderer reuse. These counters help check which changes apply on the console.
- **Console checks.** Keep your settings, saves and caches. Load the same LittleBigPlanet level twice and listen through both transitions. Check LBP3 for flickering or stale images and compare the same busy inFamous route with the sky visible.

## Xbox beta 1.4.0.16

- **Saved Data Utility (PS3).** Press View + Menu to save the current game state, load a dated state or back up a completed PS3 save. Nexia explains when a video, an active game save or an SPU prevents a snapshot. Save states can be incompatible with some games.
- **Native backups.** Quit to Games and open Settings → Profiles → Saved Data Utility to restore a backup. Nexia verifies the copy and preserves any existing save in another slot before restoring. The game controls when progress reaches the native save.
- **Audio.** Shorter group waits leave more queued sound available during LittleBigPlanet loading stalls. A single late writer, as seen in inFamous, gets another chance to deliver audio when enough time has already been saved. Default buffer sizes and playback rate are unchanged.
- **LittleBigPlanet 3.** Eligible large color textures can be converted during upload. Simpler temporary images avoid extra CPU allocation. The renderer also reuses compatible vertex layouts and can start work earlier on sustained slow frames.
- **inFamous.** The renderer can submit fresh graphics work earlier in busy scenes. The earlier skybox fix and image resolution are preserved.
- **Console checks.** Compare the same LBP3 level and an inFamous route with new scenery. Listen through consecutive level changes in LBP1 and LBP2. Automatic reports count late audio recoveries, transfer paths and early submissions. Stable 30 FPS remains a console test target.

## Xbox beta 1.4.0.17

- **In-game saves.** Games that request the PS3 save list can now show their slots in the controller overlay. Pick an existing slot or New Saved Data when offered, then confirm. Declining brings you back to the same row. Each game decides when it can save. External storage import and export remain separate.
- **Save State and backups.** View + Menu still opens Saved Data Utility. You can capture a supported running game or back up a PS3 save already written to disk. To restore a backup, quit to Games and open Settings → Profiles → Saved Data Utility.
- **LittleBigPlanet 2.** The US Special Edition can keep more preloaded graphics pipelines when both memory budgets allow. Compatible large textures can now be converted during upload. Manual limits, resolution and speculative startup work are unchanged.
- **LittleBigPlanet 3.** Compatible temporary images can reuse released storage within a command buffer. Each copy still reads fresh pixels. Simple color snapshots group layout transitions into fewer Vulkan commands.
- **inFamous and LBP3.** Busy scenes can start GPU work earlier. Compiled draws can upload transform data directly and spend less CPU time preparing vertex inputs. The skybox path is unchanged.
- **Audio.** inFamous eases the refill rate after a late audio delivery to give subsequent blocks more time to arrive. LBP audio pacing stays unchanged in this build.
- **Console checks.** Try creating a new save and loading it after a restart. Compare the same LBP2 level entrance, a busy LBP3 scene and a fast inFamous traversal. Automatic reports now distinguish slot choices from completed writes and record the new graphics and audio paths. Stable 30 FPS remains a console test target.

## Xbox beta 1.4.0.18

- **PS3 saves and autosaves.** Open View + Menu → Saved Data Utility (PS3) → PS3 saves and autosaves. Each completed slot shows the game's title, available subtitle, save time and size. Choose a slot to back it up. After quitting the game, open Settings → Profiles → Saved Data Utility to browse another profile or restore a backup.
- **In-game lists.** Recognizable autosaves are labeled in the slots a game offers. Games still decide what you may load or overwrite. Slots with no automatic label in the PS3 metadata or folder can be recognized after a successful automatic write during this app session. Save states remain separate.
- **LittleBigPlanet 2.** Automatic scheduling spaces out startup pipelines that share shaders. An overdue visible job can get priority even when the compile queue is short. Audio gradually restores lost reserve when the game is supplying complete blocks.
- **LittleBigPlanet 3.** Compatible texture transfers use direct staging with less padding work. The renderer can group transitions for a matching single-piece atlas. New timing measurements distinguish texture lookup, lock waits and copying.
- **inFamous and LBP3.** The renderer reduces repeated vertex and sampler setup in dense scenes. inFamous also protects more timed audio waits against late wakeups. Resolution and the existing skybox path are unchanged.
- **Storage and diagnostics.** Large checked reads on eligible read-only HDD handles can use larger batches. Automatic reports distinguish disk waits, graphics work, audio gaps, save activity and error categories.
- **Console checks.** Compare a repeated level entrance, fast travel through new scenery and audio after a loading stall. For saves, let an autosave finish and reopen the utility. Stable 30 FPS remains a console test target.

## Xbox beta 1.4.0.19

- **LittleBigPlanet.** Automatic settings can keep up to 1,664 prepared graphics pipelines in the US release while both app and video memory have room. The aim is to avoid rebuilding effects during level changes.
- **LittleBigPlanet 2.** The US Special Edition can use queued sound when the same eight-block interruption recurs. Startup updates the shader count and progress bar in one frame.
- **LittleBigPlanet 3.** Compatible texture regions can share a Vulkan copy command. Copies that require conversion or scaling keep their existing path.
- **inFamous.** During short audio refills, the mixer can give a late writer a little more time. Dense scenes in inFamous and LBP3 also use less repeated vertex setup. Resolution and the skybox path are unchanged.
- **Diagnostics.** Automatic reports now separate startup driver time, texture copy methods, pipeline retention and audio recovery. Compare level transitions, repeated audio gaps and fast traversal on Xbox. A stable 30 FPS remains a test target.

## Xbox beta 1.4.0.20

- **LittleBigPlanet 3 text.** Small blended overlays can refresh their vertex data when the game rewrites it. Reused textures refresh their views when the channel mapping changes. Additional mask textures receive write tracking.
- **LittleBigPlanet 3 performance.** Compatible color conversions share temporary storage and GPU commands. The renderer also processes some restart strips in parallel.
- **inFamous scenery.** Repeated material lookups can find the matching texture sooner. Compatible compressed textures upload their detail levels together. Dense scenes use a shorter path for native triangle lists.
- **inFamous audio.** The mixer can spend previously earned time waiting for a late writer. It can use queued audio to cover a final gap when the next block is already marked ready and enough reserve remains.
- **Testing.** Compare small text and the same busy LBP3 level, then move quickly past buildings in inFamous. New reports distinguish texture preparation, upload and conversion costs, and count audio recoveries. LBP1 and LBP2 keep their previous audio and pipeline settings. Xbox frame rates and playback still need console validation.

## Xbox beta 1.4.0.21

- **Mortal Kombat (2011) and Komplete Edition.** Safe SPU blocks now apply by default on six supported releases to help fights load. Existing per-game choices still take priority. Keep the LLVM decoder enabled.
- **MK9 picture.** Direct 720p frames get a light sharpening pass before the Xbox scales the picture for the TV. This changes edge contrast and preserves the original pixel count. To compare, choose **Settings → MK9 picture → Original**. The filter skips 1080p output, FSR and other games.
- **Fight graphics.** As the compiler queue drains, overdue effects that are still visible get an earlier turn. The renderer can reuse matching vertex layouts and skip redundant texture checks. Resolution, frame limits and the number of Vulkan pipeline attempts are unchanged.
- **Crash reports.** Paired reports distinguish a vibration request from the Xbox response and retain more information about rendering and compilation during an interrupted fight. The cause of the first-hit dashboard exit is still under investigation.
- **Xbox test.** Keep your caches, fighters and arena the same. Let the arena appear, then land one normal hit. If Nexia closes, open it again to send the recovery report. If the fight continues, compare a rematch for missing effects and stutter.

## MK9 compatibility and interrupted fights

The Xbox SPU block size defaults to **Safe** only for the six full-game releases in `uwp_spu::mk9_edition`. The game menu and boot path use the same default before loading custom keys. An explicit per-game Mega or Giga choice still wins. The decoder is unchanged. Safe addresses a failure when loading a fight. A later exit during a fight needs separate evidence.

For a controlled test, keep the same fighters and arena. Wait briefly with neither character attacking, then land one normal hit. If the Xbox exits to the dashboard, open Nexia again to recover the interrupted run. Vibration is only an observable timing clue. Menus and unrelated events can also cause it, and a hit might produce none.

Paired MK9 sessions keep a fixed, best-effort 40-byte record in LocalState/diagnostics/impact.bin. It contains the existing random launch ID, one numeric word and its complement. The Xbox can stop before the final update reaches storage. The ordinary monitor remains active when mapping fails. Recovery requires the same launch and edition, a complete checked word and a running checkpoint. An immediate restart in the same process can use the last in-memory update for the matching launch. Clean exits and unpairing remove the record. No serial, controller identity, buttons, motor strengths, error text or addresses are added to reports.

- The legacy codes at gameplay index 523 and incident index 59 stay in the original 0–4 range. For a packed automatic window with the detail18 bit (0x80000) set in column 220, read bits 4–7 of column 127. Codes 5 and 6 indicate MK9 and MK9 Komplete Edition. If the optional layout is unavailable, leave the game unknown.
- During normal operation, a 66-value incident can use the idle join index at column 44. Require `(row[43] >> 4) == 0` and `(row[44] & 0xf8000000) == 0x48000000`. Quit and join reports keep their original meanings.
- Bits 0–1 identify the original (1) or Komplete (2) release. Bits 2–3 give the effective SPU block size (1 Safe, 2 Mega, 3 Giga). Bits 4–5 give the decoder (1 LLVM, 2 ASMJIT, 3 other). Zero means unknown.
- Bits 6–8 give the last motor transition (0 idle, 1 requesting, 2 applied, 3 rejected, 4 stopping, 5 stopped, 6 stop failed, 7 guest nonzero request). Bits 9–12 count delivered frames since the last nonzero request, capped at 15. Routine zero writes do not create events.
- Bits 13–17 give the last error category. Zero means none. Codes 1–16 are the uwp_error_classes families plus one. Codes 17–24 refine other errors in order from no_channel through unknown. Codes 25–31 group controller, compiler, display, audio, unsupported cell or sce modules and other TODO messages, respectively. Bits 18–20 count delivered frames since that error, capped at seven. Bits 21, 22 and 23 indicate pending SPU work, active optimization and pipeline work at the last sampled frame. Bits 24–26 give the last observed shell_phase. Progress and error updates may skip contention. These observations can be newer than the periodic frame counts.
- Fatal signatures for SPURS and SPU sources 1 and 2 distinguish compilation failure (reason 14) from STOP 0x1730 (reason 15). Shader creation uses graphics source 4. A monitor pause, a pending motor call or a busy compiler alone does not identify a fault.

### Automatic pipeline timings in 1.4.0.21

When the detail18 flag is present and bits 20–21 of column 220 are 3, columns 175, 177, 179 and 181 describe a single completed automatic pipeline request in microseconds. They hold total request-to-publication time, time before queue submission, time queued and time inside Vulkan pipeline creation. Other work, including shader preparation and callback scheduling, can account for the remainder. The driver uses a separate monotonic clock. The longest sampled request wins. A checkpoint reads the same sample without consuming it. No sample is guaranteed for a pending or rejected request. Selectors 1 and 2 retain the cache and tile data.

## Xbox beta 1.4.0.22

- **Mortal Kombat (2011) and Komplete Edition.** After audio or SPU work eases, overdue graphics can regain priority sooner. The shader queue now measures the time a job actually spends waiting. No extra Vulkan attempts are issued.
- **MK9 picture and crash reports.** Paired reports can show the source picture size and how many frames received the Clarity filter. A crash early in a launch can retain the last MK9 event even before the first full checkpoint. This build keeps the Safe SPU default and the same sharpening strength. The first-hit crash still needs console testing.
- **LittleBigPlanet 3.** Selected single-region color conversions can use aligned temporary rows. The visible pixels and dimensions stay the same. Reports count eligible transfers and time the slowest conversion.
- **inFamous.** Sustained busy scenes with little texture traffic can spread the same two GPU submissions more evenly. Resolution, frame limits and the skybox path are unchanged.
- **Xbox test.** Update in place and keep your caches. Try the same MK9 arena and fighters, then land a normal hit. If the dashboard appears, reopen Nexia so it can recover the interrupted run. If the fight continues, compare a rematch and try Settings → MK9 picture → Original. For LBP3 and inFamous, compare the same busy level or route.

## Reading the optional 1.4.0.22 measurements

Use zero-based columns on automatic gameplay windows. Require the detail18 flag (bit 19 of column 220), selector 2 or 3 in bits 20–21, and bit 14 **clear**. When present, columns 104 and 114 hold their original values in the low halves and the original values of 105 and 115 in the high halves. If a pair would overflow or the layout is unavailable, the original columns are preserved and there is no extension.

- **Selector 2, LBP3.** Column 105 counts padded and already aligned eligible single conversions in its low and high halves. Column 115 is peak CPU time in microseconds for one single-region conversion, including fallback paths. All three values are cumulative per launch.
- **Selector 3, MK9.** Require a title code of 5 or 6 in bits 4–7 of column 127. Column 105 gives the last nonempty source width and height in its low and high halves before output scaling. This measures the final source rectangle. Individual effects may use smaller intermediate surfaces. Column 115 gives completed filter passes in bits 0–15, frames selected for Clarity in bits 16–29, a change in source size in bit 30 and the latest Original preference in bit 31. Counts saturate. Display and delivery run on separate threads, so a pass can finish in the following window. No pixel data is collected.
- **Selector 3, inFamous.** Column 105 counts frames that reached the second adjusted submission in its low half and how many of those had a delivery interval over 50 ms in its high half. Column 115 sums their display fence times in microseconds. These measurements are per window. Comparing different scenes cannot establish a speedup.

## Xbox beta 1.4.0.23

- **Couch co-op.** A recognized controller can return to its original player slot during the same game. A guest with a linked local profile gets up to 30 seconds of neutral input during a battery change. When the game asks for a user on reconnect, Nexia can select the returning guest's local profile if the match is unique and the game still offers it. Some games require Start to rejoin. The normal picker handles uncertain matches. Player 1 keeps the active game profile.
- **LittleBigPlanet 3.** Six full-game releases now default to Safe SPU blocks to address a SPURS kernel failure. Explicit block-size overrides still take priority. The first launch can take longer to prepare the Safe cache. Graphics settings and texture optimizations are unchanged.
- **Mortal Kombat (2011) and Komplete Edition.** During bursts of new effects, automatic compilation gives frequently used SPU blocks priority and limits competing background work. The display can keep the last picture during compilation without repeatedly uploading identical frames. New incident measurements cover stalls with no active draw. Vulkan pipelines still get one attempt.
- **inFamous audio.** When a busy scene leaves only a short run of sound available, the mixer can give the game more time to supply the next block. A low device buffer still triggers the usual refill. Playback speed and buffer targets are unchanged.
- **Xbox test.** Update in place and keep your caches. Try reconnecting a guest controller, replay the LBP3 area that stopped, throw Johnny Cage's forceball in MK9, and revisit a noisy inFamous fight. Reopen Nexia after a dashboard exit to recover the report. Console results are still needed.

## Reconnection and incident details in 1.4.0.23

The shell matches controllers in memory using the ID supplied by Windows.Gaming.Input. Reconnection does not sign in an Xbox account. Session links end when the game closes. A changed or unavailable controller ID, two simultaneous requests, a conflicting selection, or a user missing from the game's list can require manual selection. A game can handle leaving and joining independently of the PS3 user picker.

On paired LBP3 and MK9 runs, a 66-column incident can carry a workload sample when no active draw or teardown occupies the fields. Require `(row[50] & 0xfffffff0) == 0x574b2300`. Bits 0–1 are the SPU block size (1 Safe, 2 Mega, 3 Giga), with decoder in bits 2–3 (1 LLVM, 2 ASMJIT, 3 other). Zero means unavailable. Columns 51 and 56 pair pending and active SPU work and queued and active graphics calls, respectively, in low and high 16-bit halves. Column 55 is the age of the oldest active graphics call in ms, and 57 is the maximum completed call duration in ms. Column 58 carries the render phase in its low four bits and age in ms above them. Column 62 pairs pending readbacks and active RSX event retries. Columns 63 and 64 record graphics deferrals and SPU deferrals during stalls. Display operation 85 means a refresh of an old picture, while 81 means a new picture. The observations are independent and can race with completion.

## Xbox beta 1.4.0.24

- **LittleBigPlanet 1–3.** Pick the guest's local profile once in the game. A recognized pad can use the same profile when it rejoins, including after a long disconnect or another Start press. A disconnect reaches the game immediately. The choice expires when the game closes. The normal picker remains available if the user is missing or the controller match is uncertain.
- **Player 1.** A replacement controller can take an empty first slot. A lone guest controller left over from another game moves to Player 1 on launch. A held trigger or drifting stick no longer blocks new button presses after connecting or resuming.
- **Mortal Kombat (2011) and Komplete Edition.** During automatic compilation, any of the first three workers can prioritize an overdue effect that the game is still requesting. Only one can do so at a time. The Clarity filter can process eight pixels at once with the same output. Graphics settings and the single attempt per Vulkan pipeline are unchanged.
- **Console checks.** Update in place, keeping existing caches. Try the same MK9 fighters and arena twice, including Johnny Cage's forceball. Reconnect a guest in LittleBigPlanet, then launch inFamous with one controller and try starting and moving. Hardware performance and controller behavior need console verification.

## Automatic measurements in 1.4.0.24

For automatic reports with bits 19 and 23 set and selector 3 in bits 20–21 of column 220, use the title code in bits 4–7 of column 127. Only the following titles reuse the two columns reserved for the first LittleBigPlanet's pipeline budget. Checkpoints read these flags without clearing them.

- **MK9, codes 5 and 6.** Column 133 holds the count of persistent requests claimed in the low 16 bits and the subset promoted to normal priority in the high 16 bits. Both saturate at 65,535. Column 137 is the longest queue wait among these persistent requests in microseconds. The peak in columns 175–181 can include a request no longer on screen.
- **inFamous, code 4.** Columns 133 and 137 each contain four masks, one per byte from low to high. Bit zero indicates P1 and bit five indicates P6. The masks in 133 show a controller present in the device list, a successful input read, activity before filtering and activity passed to the XInput handler. The masks in 137 indicate a missing pad, a failed read, menu capture and a held or reserved control fully suppressed. Each mask reports whether this happened at least once. These observations do not establish that the game consumed the input. They contain no controller IDs, button values or player identities.

## Xbox beta 1.4.0.25

- **LittleBigPlanet 1–3.** Choose a guest's local PS3 profile once. When LBP asks for the same numbered wireless controller again, Nexia returns the confirmed choice before displaying the profile menu. The choice is recorded when you press confirm, even if the controller disconnects during the closing fade. Quitting the game clears it.
- **Wireless reconnects.** Exact controller matches take priority. When one guest leaves and a single controller returns with a changed or missing ID, the numbered prompt can reuse the vacant slot's profile. A different controller filling that slot can also inherit it. Multiple unidentified arrivals, unavailable users and conflicting assignments can still require a choice. Player 1 keeps the active save profile.
- **Console check.** Update over .24 and keep existing caches. Join with Controller 2, choose a profile, then turn that controller off and on several times. LBP should see the disconnect. After the game requests the player again, check that the guest returns without another profile menu. Quit the game and relaunch to verify that the first choice appears again.

## Reading the 1.4.0.25 guest selection counters

On paired LBP1–3 automatic reports, require bits 19 and 23 in column 220 and a title code of 1–3 in bits 4–7 of column 127. If column 111 has high byte 0xA5, it contains a guest picker summary. The existing inFamous audio word takes priority when present. Four saturating 4-bit counts from bit 0 give recognized numbered requests, manual confirmations, automatic matches and automatic vacant-slot matches. Bits 16–23 indicate an unnumbered request, missing ID, unavailable guest, stale callback, Controller 2, uncertain port, missing local profile file and changed ID. These are per-window observations. No prompt text, controller identifiers or user names are sent.

## Xbox beta 1.4.0.26

- **Mortal Kombat (2011) and Komplete Edition.** With automatic compilation, a seventh worker can help when six workers are busy and an independent effect keeps getting requested for at least 100 ms. The six regular workers can share one priority boost for overdue effects. The memory, audio and frame progress checks stay in place. Vulkan still gets one attempt per pipeline.
- **MK9 picture.** Clarity adds contrast to soft edges on direct 720p frames and leaves one-level variations alone. The eight-level limit, Original option and render resolution are unchanged. New measurements distinguish small render passes from the final display image.
- **inFamous audio.** When a stream has recently returned after eight empty slots, the mixer can wait up to one audio block past the next expected arrival if the output queue has enough sound. Playback speed and the output buffer target are unchanged.
- **inFamous controller.** Diagnostics can now tell whether the emulated PS3 requested Player 1 data, received movement or button activity, or encountered an input block. This is a diagnostic change. The LittleBigPlanet guest handling from .25 remains in place.
- **Console check.** Update in place and keep your caches. Try the same MK9 fighters and arena twice, including Johnny Cage's forceball. In inFamous, try Start and movement before a busy fight, then listen for interruptions.

## Automatic measurements in 1.4.0.26

Require bits 19 and 23 set and selector 3 in bits 20–21 of column 220. The title code is bits 4–7 of column 127. These per-window observations contain no button values, coordinates or controller IDs.

- **MK9, codes 5 and 6.** When the high nibble of column 111 is 0xD, bits 0–13 and 14–27 count frames dominated by smaller and full-size guest clip rectangles respectively. Each count saturates at 16,383. Count draws at least 640 by 360 with aspect ratio between 1.5 and 2. Full size requires both dimensions at least 1280 by 720. Skip tied frames and frames with fewer than 64 qualifying draws. A smaller pass can be an effect. These counts alone cannot establish scene resolution or texture quality. Existing mixer data takes priority.
- **inFamous, code 4.** The low six bits of each byte in columns 133 and 137 retain the .24 Xbox observations. In bit order 6, 7, 14, 15, 22, 23, 30, 31, column 133 reports P1 listed, absent, requested, no change, payload, activity, digital activity and stick movement. Column 137 reports uninitialized, invalid request, fake pad, missing from reported status, disconnected handler, interception, ignored input and disallowed input. Each flag means at least once during the window. Flags can refer to separate reads and cannot establish what the game did with an input.

## Xbox beta 1.4.0.27

- **LittleBigPlanet 1–3 co-op** passes a real unplug through to the game when a guest controller turns off. The Sackperson can despawn on the Moon. Choose the profile once in the game. When that controller returns, Nexia looks for the same in-game picker, follows the recognized rows and confirms the last choice. Each launch starts fresh.
- **How a rejoin looks** — The TV briefly keeps the last gameplay frame while the game processes the selection. The game continues to run. If the controller, menu or highlighted name cannot be matched, choose the profile manually. The first Xbox check should use the same controller and the same level.
- **LBP3 graphics** gives workers a chance to finish repeatedly missing effects sooner. Automatic mode can keep up to 1,472 linked pipelines when memory permits. New diagnostics count brief picture changes alongside skipped draws and look for a picture that barely changes during a long load.
- **Mortal Kombat (2011) and Komplete Edition** give more turns to visible effects that have waited at least a second when 16 or more jobs are queued. Resolution and the Clarity setting stay the same.
- **inFamous** eases the mixer's catch-up speed near the end of a short audio batch when enough sound remains buffered. Emergency refill stays available.
- **Console check** — Update in place and keep your caches. Pick a P2 profile on the Moon, turn the controller off and wait for the Sackperson to disappear. Turn it back on and check the returning costume, spawn timing and whether the picker was visible. Try the pod transition again, the same MK9 arena and a busy inFamous fight. These changes still need Xbox gameplay testing.

## Automatic measurements in 1.4.0.27

The PS3 status and data replies still show the physical unplug. The game owns the pictured list. For its 16:9 layout, Nexia recognizes the thin purple rule, centered heading and green highlighted row on the local video frame. It learns the row shapes on a manual Cross selection followed by dismissal. The controller number in the heading and the selected label have to match. A returned guest can use a remembered path through previously seen rows. Nexia sends one direction at a time and verifies the new row before continuing. An unreadable, ambiguous or unexpected list falls back to manual choice. A timeout limits the total time spent holding the last displayed frame to 2.5 seconds. A partially drawn menu can still appear during transitions. Identical visible labels cannot be distinguished.

This assist uses local memory only. No changes are made to save ownership, saved profile bindings or player data. A different known ID or a manual pad swap clears the affected route. When a hardware ID is missing, one returning controller can use the sole vacant guest slot while P1 is present. A different unidentified controller can inherit that slot. Exiting the game discards the learned rows. The native PS3 picker keeps its separate handling.

For paired gameplay windows, require a recognized automatic layout with bit 19 set in column 220. Read the title code from bits 4–7 of column 127. The optional fields below preserve the original mixer counters when present. All counts saturate. An absent extension leaves the measurement unknown.

- **Column 109** requires bit 23 in column 220. For LBP codes 1–3, high byte 0xB7 marks event flags. Bits 0–3 report user list, guest stat, guest load and guest save. Bits 4–7 report physical attach, detach, and PS3 guest disconnect and return. Bits 8–11 report an exact device match, a single vacancy match, a recognized game menu and guest Start. Bits 12–15 report guest activity, a PS3 guest read, a failed read and a real P2 sample. Bits 16–19 report a stable selection, manual Cross, a learned row and a matched return. Bits 20–23 report navigation, automatic Cross, manual fallback and timeout. These observations can come from different guests. Column 111 still reports native picker activity.
- **Column 109 for MK9** uses high byte 0xB9 with bit 23 set and title 5 or 6. Low to high bytes count claims from queues of at least 16, persistent effects waiting at least one second, and those claimed on the extra turns. **inFamous** uses high byte 0xC7 with bit 23 set and title 4. Bits 0–11 count paced commits and bits 12–23 count gap onsets within the next two commits.
- **LBP3 column 159** requires bit 15 of column 220 and high byte 0xBA. Low to high bytes count unchanged, localized and broad changes on a 24 by 14 grid sampled about once a second. Luminance must change by more than 12 at 34 or more points for a broad change. A stationary menu can look like a loading loop.
- **LBP3 columns 266 and 268** require bit 23 set and bit 16 clear in column 220. In 266, high nibble 0xB marks persistent jobs claimed, promoted claims and peak wait rounded up in 10 ms units in bits 0–7, 8–15 and 16–27. In 268, high nibble 0xA marks three-frame comparisons in bits 0–11 and reversals without and with skipped draws on the middle frame in bits 12–19 and 20–27. At least four of 96 points must change by 40 or more, then return within 12 of the first value. Comparisons reset after a gap over 125 ms. Intentional flashes and camera movement can also trigger these counts. The report contains no picture samples, profile names or hardware IDs.

## Xbox beta 1.4.0.28

- **Mortal Kombat and Komplete Edition fight loading** now combine large, checked read-only disc transfers. Mounted ISO files can read ahead up to 512 KiB after consecutive requests. Random seeks and failed speculative reads use the ordinary read path. There is no need to clear caches.
- **MK9 graphics** gives repeatedly missing effects priority sooner, including while short queues drain. Automatic mode limits normal gameplay compilation to six workers. A second worker can temporarily receive higher priority for a separate, overdue effect. Resolution, Clarity and the Safe SPU default stay unchanged.
- **MK9 GPU errors** on the direct 720p display path can now recover from a device removal or reset once per launch. If Vulkan also failed, the emulator must finish its existing renderer replacement and produce four fresh frames before the Xbox display reconnects. The picture may pause during recovery. A failed replacement or repeated loss still reports the error.
- **LittleBigPlanet couch co-op** follows guest controllers through a real disconnect even when the game stops reporting the pad. Choose a profile normally the first time. If the same controller returns, Nexia looks for the previously confirmed name under the same heading and handles the choice while the last gameplay frame stays visible. Recognition covers more layouts, blue-tinted text and fast scrolling. Uncertain matches leave the menu available. Closing the game clears the selections.
- **Console checks** include timing a first fight and rematch, using projectile effects, then testing a guest on the Moon. Wait for the guest to despawn before turning the same pad back on. Check the costume and name after the return. Actual load times, recovery and gameplay still need Xbox testing.

## Automatic measurements in 1.4.0.28

- **MK9 disc reads** use optional columns 266 and 268 when the .20 extension is present and the audio fields are free. In 266, high nibble 0xD marks eligible ISO requests in bits 0–13 and buffered hits in bits 14–27. In 268, 0xE marks batched guest disc reads and aggregate disc service time in 10 ms units in the same two fields. Counts saturate at 16,383. Overlapping requests can contribute to the total. These measurements do not identify a level or measure elapsed fight loading time.
- **MK9 GPU incidents** keep the original HRESULT. When column 41 records operation 212, its low 16 bits identify the first reported Vulkan device loss site. This revision separates command submit (85), command fence reset (183), frame fence reset (193), frame submit (207), readback wait (60) and readback status (64). Display operations 86, 87 and 88 mark a recovery check, the panel handoff and a terminal failure. An otherwise unused column 40 can record a secondary driver result under operation 222. Values 1–6 identify invalid argument, allocation failure, removal, hang, reset and invalid call. Order alone does not establish a cause.
- **LittleBigPlanet** keeps the existing 0xB7 event flags in column 109. Column 111 uses 0xBC when the audio and native picker fields are free. Bits 0–9 mark stock assignment, configured assignment, conflict, physical attach, physical detach, guest connected, guest disconnected, stale status, menu scan and incomplete label. Bits 10–19 mark stable label, replacement, heading mismatch, unknown label, unsettled confirmation, ambiguous owner, return armed, Cross delivered, scrolling and a skipped intermediate. Events can concern different guests. Reports contain no names, images or device IDs.

## Xbox beta 1.4.0.29

- **LittleBigPlanet guest controllers** now use an independent way to recognize the in-game profile list from the highlighted card, heading and name. The purple divider can be missing and the card can change color. Choose a profile once, turn the guest controller off and let the guest despawn. When that controller returns, Nexia keeps the last gameplay frame on the TV while it handles a recognized selection. Gameplay continues throughout the rejoin. The association lasts until the game closes.
- **Profile selection** waits for a stable match with the original heading and selected name. If the opening animation ignores the first confirmation, the same uninterrupted selection can receive one more press after release. Any ambiguity leaves the choice to the player. This is assistance for the game's own picker. It does not modify game saves or keep a disconnected pad online.
- **Mortal Kombat and Komplete Edition** give a worker finishing a long graphics job a chance to take another overdue visible effect without increasing the worker limit. Fast consecutive ISO reads can now grow to 1 MiB. After a long storage stall the next two misses use exact reads. Resolution, Safe SPU and image settings are unchanged.
- **inFamous** checks again for late guest audio before inserting silence during recurring interruptions. During sustained CPU-heavy scenes, the renderer also adjusts when it submits graphics work in the 7,168–8,191 draw range. The number of submission slots stays the same.
- **Console checks** include choosing a nondefault guest profile on the Moon, letting the guest despawn and reconnecting the same controller. Check the returning name and costume. Try an MK9 first fight and rematch, then a busy street encounter in inFamous. These changes still need Xbox gameplay validation. Update in place to keep caches and saves.

## Automatic measurements in 1.4.0.29

- The optional LittleBigPlanet 0xBC field in column 111 retains its previous bits. Bits 20–23 mark a candidate card span, a recognized heading, a readable highlighted label and disappearance of the picker following an automatic confirmation. Disappearance is not proof of a successful spawn. These are window-wide observations. No player names, controller identifiers, pictures or text patterns are included.
- The MK9 disc and graphics counters and inFamous audio reports retain their previous layouts. The disc-service counter can overlap with other work and does not measure the duration of a fight load.

## Xbox beta 1.4.0.30

- **LittleBigPlanet 2 story mode** can reuse more translated shaders on BCUS98372 and keep more linked programs while both memory budgets allow. The existing workers prioritize repeatedly requested scenery during level changes. The private SPIR-V directory can now use up to 128 MiB including temporary writes. This title can use up to 48 MiB in nine files. Other titles retain the seven-file, 40 MiB limit. Writes still require 256 MiB of free space beyond staging. The three-bit exit count saturates at seven files.
- **LBP2 cache reads** on separate file handles can proceed while the temporary HDD1 volume flushes a regular file. Writes, handle release and descriptor removal still take the exclusive volume lock. Saves on HDD0 keep their previous behavior.
- **LBP2 narration** gets a bounded opportunity for a late writer to catch up after a full MIX queue and a measured eight-block gap. A successful hold spends this opportunity. The mixer also slows bursts of catch-up notifications when the guest consumer stalls. The game still controls sample generation.
- **LittleBigPlanet guest rejoin** can search from an unfamiliar highlight on the same profile screen. It checks the saved choice on two readings, releases each button and can reverse once at a list boundary. An ambiguous or slow search returns control to the player. The search is limited to 36 moves and 3.8 seconds. The game still sees the controller disconnect. The choice lasts only until the game closes.
- **LittleBigPlanet 3** uses a faster conversion for short triangle strips and can redirect an existing wait check to a recently productive SPU writer. **inFamous** checks the layout, pitch and mip levels of compressed materials before reuse and adjusts audio pacing on return from a gap. **Mortal Kombat** gives overdue visible effects an extra scheduling opportunity while a fight queue drains. These changes keep the existing resolution and worker limits.
- **RPCS3 graphics** includes the upstream fixes for [surface inheritance order](https://github.com/RPCS3/rpcs3/commit/5a56107830e2331ec1907661adea9be0ec016ac5) and [programmable blending on unwritable color targets](https://github.com/RPCS3/rpcs3/commit/184fdd638beba14ec756b97aefb59c4990508e4f).
- **Xbox checks** are still needed. Update in place and keep existing caches. On the Moon, choose a nondefault guest, turn the guest pad off until the character despawns, then turn it back on and release the controls. Check whether the picker appears and the same costume returns. Play a narrated story transition twice with a clean quit between launches. Compare the same LBP3 level, inFamous street and MK9 arena on repeat visits.

## Automatic measurements in 1.4.0.30

With the .20 extension, these optional fields occupy unused slots only. A missing field does not establish that an event never occurred.

- **LBP1 and LBP2** can report 0xBD in the high byte of column 266. Bits 0–7 indicate an unfamiliar row, movement, a stall, another navigation press, a reversal, both ends exhausted, wraparound and movement limit. Bits 8–15 indicate a target match, second reading saved, second reading matched, user intervention, timeout, confirmation, picker dismissal and lost recognition. Dismissal alone cannot prove a respawn. The report excludes imagery, profile names and controller IDs.
- **LBP2** can report 0xBE in the high byte of column 274. The three low bytes count shared flushes, read-only HDD1 reads overlapping a flush and non-atomic lock upgrades, each capped at 255. Column 276 with high nibble 0xF counts rejected MIX sends during guest reads in bits 0–13 and during shared HDD1 flushes in bits 14–27. Each count saturates at 16,383. The same send can contribute to both. Overlap alone cannot establish the cause of an audio gap.

## Xbox beta 1.4.0.31

- **LittleBigPlanet 2 story mode** gives repeatedly requested scenery an earlier turn when the shader queue is draining and several workers are busy. Every eighth turn still takes the oldest request. On BCUS98372, the mixer can gradually rebuild its audio reserve as the game’s sound buffer wraps. This requires 16 steady updates, data ready on all active ports and time owed from an earlier interruption.
- **LittleBigPlanet 3 and inFamous** use faster CPU instructions to process short triangle strips and check moving vertex data. The renderer still checks each active input’s displacement and memory region. The previous conversion path remains available on CPUs without AVX2.
- **Mortal Kombat (2011)** can give an isolated first draw normal priority while background SPU optimization is running. This uses an existing worker after a quiet interval and respects the audio, memory and guest wait limits. It adds no pipeline retries.
- **LittleBigPlanet 1 and 2** now measure slow file writes, syncs and closes separately from reads. This will help distinguish waiting for a lock from time spent inside the operation when loading pauses. File locking and save behavior stay the same.
- **Xbox checks** are still needed. Update in place and keep your existing caches. Listen through a narrated LBP2 story transition, then revisit it. Compare a busy LBP3 level, a fast street crossing in inFamous and a first fight and rematch in MK9. Check whether LBP1 still pauses during loading. Resolution and worker limits are unchanged.

## Automatic measurements in 1.4.0.31

For LBP1 and LBP2 automatic reports with the .20 extension and no tile data, column 280 can have high byte 0xBF. Column 282 then gives the duration in microseconds of the longest completed write, sync or close lasting at least 20 ms. It saturates at UINT32_MAX. The low three bits of 280 give the mount class (other, disc, HDD0, HDD1, USB). Bits 3–5 identify write, offset write, fsync, fdatasync, close or close with sync, numbered 1–6. Bit 6 marks a shared flush and bit 7 marks a non-atomic upgrade. Bits 8–23 give the initial lock wait in whole milliseconds, capped at 65,535. A second lock acquisition during close is part of the remaining time. A long operation in the same reporting window cannot establish causation. No file paths or contents are included.

## Xbox beta 1.4.0.32

- **LittleBigPlanet guest profiles** can be chosen with any of six connected controllers when a single guest is joining. The game still sees a real disconnect. Once the returning guest’s list has been recognized, an ignored input can use the remaining attempt on the other idle controller, either the host or the returning guest. The two controllers never confirm together. Manual intervention or an ambiguous choice stops automation.
- **LittleBigPlanet 2 Special Edition (BCUS98372)** keeps the beginning of the saved graphics sequence and the first use of each shader stage ready. Large caches can now defer combinations from older levels. During play the renderer can prepare one upcoming combination at a time within its existing memory allowance. Overdue background objects get an extra scheduling opportunity on a busy queue. A slow HDD1 close gives active readers a brief chance to finish before it would have to release the lock and sync again. Save data and explicit syncs retain their protections.
- **LittleBigPlanet 3** checks the display pitch, image offset, volume textures and mip levels before reuse. It uses faster copies for eligible large linear textures. Under a specific pair of stalled graphics events, the emulator can give a late semaphore more time to complete. A recently cleared pair gets a short allowance. Only an ongoing blockage can extend the wait to six seconds total. Stop Game and custom timeouts remain available.
- **inFamous audio** checks how many consecutive sound blocks the game has prepared before speeding up playback to refill the buffer. This helps avoid spending the last available blocks too early. **LBP2 and LBP3** can rebuild a shallow buffer more quickly when every active port has supplied the next block. Repeated sounds are preserved because matching patterns can be intentional.
- **Mortal Kombat (2011)** spreads related shaders across the startup queue, lets a rested worker prioritize the first effect in a new fight and can submit work earlier at an existing framebuffer change after consecutive late frames. Resolution, worker counts and pipeline error handling stay the same.
- **Xbox testing** is still needed. Update in place and keep caches. Try a guest profile using P2 or another joined controller, return to the same multiplayer level, revisit Stitchem Manor, and compare an inFamous street encounter and an MK9 fight on a second visit.

## Automatic measurements in 1.4.0.32

These are optional numeric summaries. No player names, controller IDs, addresses, payloads, images or audio samples are added. Per-window observations can coincide without sharing a cause. A port can carry multiple tracks.

### Decoding the automatic report

Decode this extension first. The tag in column 351 is 0x4E320000 OR the title code 1–6. The tag only appears when all ten source pairs fit without loss and at least one new field is present. This works with active upper controller ports. Save the new fields below, then restore each original pair from the low and high 16-bit halves of its first column, in order.

| Original pair | New value in the second column |
| --- | --- |
| 350, 351 | Extension tag and title |
| 352, 353 | Low and high half counts of supply-aware pacing or accelerated ring recovery, then losses within two commits |
| 358, 359 | Low-to-high bytes count one audible port missing while another sounds, four quiet writes with another audible port, four quiet writes with no other audible port, and a previously audible port stopping |
| 360, 361 | Byte counts at loss onset when MIX is under pressure, near wrap, with a successor ready or with less than 40 ms of output. Categories overlap. |
| 362, 363 | LBP1/2 controller routing, LBP3 synchronization, or MK9 graphics dispatch |
| 397, 398 | LBP2 graphics dispatch, LBP3 texture evidence, or MK9 worker times |
| 399, 400 | LBP received and sent KiB, rounded up separately, or MK9 preload read and link time in 10 ms units |
| 410, 411 | LBP peak receive and send ms, or MK9 candidates and distinct stage pairs |
| 418, 419 | LBP peak connect and blocking poll/select ms, or MK9 nearby pair overlaps before and after scheduling |
| 354, 364 | LBP network outcomes or MK9 nearby shared stages before and after scheduling |

Network timings include guest scheduling delays. They measure completed connect, recvfrom and sendto paths and blocking poll/select completions. The four outcome bytes count expired waits, operations other than waits lasting at least 100 ms, would-block or in-progress results and other negative results. Idle timeouts are common. These counters alone cannot measure server response time.

Controller routing has high nibble 0xC. Bits 0–5 flag manual operators P1–6, 6–10 learned guest owners P2–6, 11–16 automatic confirm operators, 17–21 dismissed guest lists, 22–26 operator switches and 27 a timeout. A closed list does not prove respawn. The .20 extension can mirror this in column 311. LBP2 column 313 can hold the normal and background worker peak ms in halves. MK9 carries the equivalent in 398. Worker times include compilation and callback work. Dispatch bytes count completed jobs, normal priority jobs, jobs claimed under guest pressure and jobs claimed during optimizer pressure. For LBP2 the fourth byte instead counts successful lock upgrades after a slow shared close allowed readers to drain.

LBP3 column 363 has high byte 0xC3. The low four nibbles count non-flip semaphore deadlines, paired event pressure at the deadline or within the previous 1.5 seconds, extra waits granted and labels actually observed matching after an extension. Bits 16–23 give the longest extension in rounded-up 25 ms units. Column 398 counts streamed linear uploads in bits 0–15 and tiled render target loads in bits 16–27. The high four bits flag rejected display pitch, invalid display layout, rejected volume or mip reuse and a nonzero display offset. These LBP3 counters are cumulative for one launch. Narrow counters saturate.

## Xbox beta 1.4.0.33

- **LittleBigPlanet 2 Special Edition** prioritizes graphics combinations from the opening sequence before older combinations that share the same shaders. The mixer remembers a rejected MIX notification even if the next few blocks are already available. With a healthy reserve, it can cover a later gap of up to one ring. A missing audible source with a silent companion qualifies only if the mix contains exactly zero samples throughout.
- **LittleBigPlanet 1 and 2** keep more of a large preloaded set when both memory budgets permit. The limits for these launches are 2,112 and 2,688 respectively. A custom limit or memory pressure takes priority. Prior caches remain usable.
- **LittleBigPlanet 3** can briefly help a waiting SPU during a silent loading loop that continues to draw frames. A changed store must match a registered waiter on the same memory line. Each attempt lasts at most half a second and allows at most 64 matched requests. This does not skip the cutscene or force the game to advance.
- **inFamous** can briefly wait for the current audio block when a recent run of good data ends with a thin buffer. It checks the original deadline and remaining output on every poll, reserving at least 30 ms plus a block before waiting. There is no new wait under an active graphics signal or a recent large scheduling delay.
- **Mortal Kombat (2011)** can reuse unchanged buffer bindings within the same descriptor pool generation. In sustained late fight frames it can also send a second batch of work at a framebuffer change. The two-batch limit and image quality stay the same.
- **Shader startup** updates the progress display less often when updating it is expensive. The first and final updates and the existing skip checks remain in place.
- **Console checks** are still needed. Update in place and keep caches. Try the same LBP3 transition, a busy inFamous street with the performance overlay visible, a narrated LBP2 level and a rematch in MK9. A slow connection or file sync can still delay a level.

## Automatic measurements in 1.4.0.33

The .32 fields remain available. For inFamous, columns 400, 411 and 419 give counts of commits after audible audio on a continuing port in their low halves and whole-mix losses at those commits in their high halves. The three groups correspond to an overlay reading below 99%, at least 99%, and an absent or stale reading (over 2.5 seconds). The displayed figure is RPCS3's estimate of RSX activity. It cannot establish physical GPU saturation or causation. Column 364 counts thin-buffer checks and returns with data in the low and high halves.

Bit 8 of the .32 marker in column 351 indicates three more pairs. Keep the low four bits as the title. Unpack the original values in columns 407, 432 and 383 into the original low and high halves (407, 412), (432, 438) and (383, 374) respectively. If any original value exceeds 16 bits this extension is omitted.

- Column 412 records the longest completed LBP connection taking at least 100 ms. The high half gives elapsed milliseconds. Bit 15 indicates that the guest waited for completion, bit 14 a negative result, and bits 0–13 the magnitude of that status. No addresses or payloads are collected. Scheduling delays are included.
- For LBP2, column 438 counts gaps covered after MIX pressure in the low half and blocks covered in the high half. Column 374 mirrors deferred startup links and those needed before prediction completed, in that order.
- For LBP3, the bytes of column 438 from low to high count stable silent intervals, assistance windows, matched wake decisions and returns to audible mixing after an attempt. A return does not establish that a wake caused it. Narrow fields saturate.

## Xbox beta 1.4.0.34

Update in place and keep your existing caches. This build keeps the same resolution, game speed, audio content and controller settings. All changes below still need console testing.

- **Mortal Kombat (2011)** can prioritize a second visible material at the start of a burst and service overdue effects during short fight-loading stalls. It can start rendering earlier after two late, setup-heavy frames. For consecutive 128 KiB ISO reads, a moderately slow 1 MiB fill backs off to four blocks when the previous smaller read was fast. Seeks still cancel read-ahead.
- **MK9 device loss** now has a separate recovery path for a missing adapter. If the initial non-pipeline loss has already triggered renderer replacement and discovery is empty, the renderer can release that instance and check once more after 500 ms. An allocation error stops this check. Shader linking can renew the 30-second stall watchdog up to a 150-second total limit. Four new frames are still required before replacing the display. This does not retry a failed pipeline or establish why the device was removed.
- **inFamous** reduces repeated setup work in dense scenes. A texture table that churned through a full set of entries can remember more recent materials on its next reset. Unchanged buffer bindings can reuse a descriptor within the same pool generation. Some secondary submissions can collect more draws in a sustained busy scene, with the same 12 ms deadline.
- **LittleBigPlanet 2** retires fewer preloaded graphics programs after a small memory dip. A previously admitted story set can step down to 2,560 or 2,432 while both memory reserves hold. Memory waiters and custom limits still take priority. After a full audio event queue accepts a new MIX, a previously audible writer can get up to 2 ms to finish the current block when at least 65 ms is buffered. There is no extra MIX, sample replay or dialogue filter.
- **LittleBigPlanet 3** checks the end of a copied command buffer for jumps, calls and returns before telling the game how much space it can reuse. This addresses an early read-pointer update during a possible handoff. The exact cause of the silent next-level stall remains open. The graphics settings and normal level sequence are unchanged.

For a comparison, try the same MK9 arena twice, drive the same camera route in a busy inFamous street, replay the dense narration in LBP2 and complete the preceding LBP3 level into the next one. The inFamous timing comparison works with the overlay off.

## Automatic measurements in 1.4.0.34

Column numbers are zero-based. Read the following only with bit 8 of the .32 marker in column 351. The original pairs still unpack as described for .33. An absent extension means no added data is available.

- **MK9** uses 412 for adapter discovery status. Values 1–4 indicate an empty first discovery, a new instance requested, an adapter found, or failed rediscovery. Columns 438 and 374 carry first and final VkResult values as 32-bit words. A final 0x80000000 means instance creation failed. Only interpret the final result for stages 3 and 4. Failure before a fresh frame can leave only the local error and crash report.
- **inFamous** uses 412 for delivery intervals up to 34 ms, 438 for longer intervals and 374 for the overlapping subset with at least 99% estimated RSX thread activity. Each low half counts intervals and each high half counts whole-mix losses during them. Exclude invalid clocks and intervals over 500 ms from the activity subset. The .33 overlay counters remain separate. Neither measures physical GPU utilization.
- **LBP2** uses 374 for checks after a successful MIX in the low half and returns with audible data in the high half. The two deferred shader counters remain at 566 and 567. Column 438 retains its .33 meaning.
- **LBP3** uses 374 to count shortened command ranges. The low half counts partial final lines. The next byte counts branches at a line boundary and the top byte counts forced-copy tails. Column 438 retains its .33 meaning.

## Xbox beta 1.4.0.35

Update in place and keep your saves and caches. Resolution, game speed, audio settings and controller settings stay the same. Xbox gameplay validation is still needed.

- **LittleBigPlanet 3 graphics** refreshes transparency when a reused color surface changes alpha format. Short dynamic vertex batches can now refresh even when the first bytes look unchanged. The Xbox renderer keeps vertex streams from different memory banks separate and looks up the range actually uploaded for repeated attributes. These changes target missing score text, the end-of-level board and stretched triangles.
- **LittleBigPlanet 3 loading** lets a worker notify another waiting worker after a successful SPURS workload change or a small DMA write during a sustained silent transition. These checks share the existing three brief windows and require a matching registered waiter. The game still controls the cutscene and level change. The cause of the hang remains unconfirmed.
- **LittleBigPlanet 2 Special Edition** can cover a shorter interruption while the mixer is still recovering from earlier queue pressure. It checks the available reserve on each block, keeps the 48 ms recovery limit and continues sending MIX events. Supplied audio stays intact.
- **Mortal Kombat (2011) and LittleBigPlanet 2** can prioritize a repeatedly requested effect on a short queue before its first frame ends. LBP2 can also start an isolated effect during background SPU optimization. The number of workers and the single attempt per pipeline stay the same.
- **inFamous** can expand the material lookup table during a busy command list once enough entries have been displaced. It retains the existing memory cap and checks all bindings before reusing a set.

First check the score counter and scoreboard, then play through the Newton crash into the next level. For a comparison, replay a crowded LBP2 story scene, an MK9 fight and rematch, and a busy street in inFamous.

## Automatic measurements in 1.4.0.35

LBP3 keeps the .34 format. With column 351 equal to 0x4e320303, column 412 carries a transition summary in place of an empty slow-connection field. A recorded slow connection takes precedence and retains the .34 marker. Bits 16–23 and 24–31 count successful worker and small DMA notifications through the extra checks, capped at 255 each. Column 438 counts matched decisions across all three producer paths, including attempts that lost the VM claim. A notification alone cannot establish level progress.

Bits 12–15 count eligible observations in a stable silent transition, capped at 15. Bits 0–11 mark new PPU sleeps that persisted through at least three adjacent observations. In order these categories are file or game data, network or NP, event queue, event flag, mutex, condition, semaphore, SPU, PPU thread, RSX, media and other (including timers). Previously sleeping threads and repeated calls with changing sleep timestamps are excluded. No thread IDs, memory locations, function names or guest data are added to the report.

## Xbox beta 1.4.0.36

This build focuses on **Mortal Kombat (2011)** and **Komplete Edition**.

- **Fight FPS**. When consecutive late frames spend at least 3 ms waiting for the picture, the renderer can start a batch of completed draws at an earlier render pass boundary. It keeps the normal synchronization checks, resolution and effects.
- **Missing or late effects**. Automatic settings can retain 1,536 linked pipelines, or up to 2,048 after larger launches with more memory available. Memory pressure and explicit user limits still take priority. A draw can use an exact matching preload already in progress without compiling it twice.
- **Fighter and arena textures**. Repeated compressed materials get a faster lookup. Eligible texture mip levels are staged together, with protection for the full chain. Recycled images refresh stale channel mappings. Unchanged sampler settings can be reused on direct color textures.
- **Loading**. With enough matching fight history, up to 192 unobserved variants can move from launch to spare time. First launches retain the full preload. Sequential 128 KiB disc reads can overlap guest processing using the existing 1 MiB buffer.
- **Automatic diagnostics**. Paired reports can now separate frame timing near 60 FPS, skipped draws, shader queue delays, texture binding, audio gaps and disc waits. No new pairing step is needed.

Update in place and keep your caches. For the most useful comparison, play a fight with effects-heavy moves, rematch with the same fighters and arena, then change arenas. Console FPS, visual quality and loading gains still need testing.

## Automatic measurements in 1.4.0.36

Run `python3 uwp/bench/mk9_report.py export.json` on a local Gameplay export. It also accepts a numeric CSV row or queued report on stdin. It emits one JSON object per recognized MK9 row. A null detail means the extension was absent. Use `--base` before passing these rows to an older column decoder.

The marker in column 351 gains bit 10 on MK9 only. Columns 216–219 then contain four 32-bit masks, low bit first. Bits 0–107 identify columns 108–215 and bits 108–127 identify columns 221–240. In increasing bit order exactly 40 marked cells hold the new words. They were all zero before packing. Clear the marked cells, masks and bit 10 to recover the prior layout. Never apply the masks to an untagged record. A busy row, occupied shutdown fields or the 4 KiB size limit can prevent packing. An explicit manual test keeps the existing layout. A checkpoint only reads pending measurements.

The decoder names all 63 fields. Pairs are low and high unsigned halves, capped independently at 65,535. All timings are in microseconds unless marked ms.

| Words | Interpretation |
| --- | --- |
| 0–5 | Frames with geometry or skipped draws, counts exceeding 16,667, 18,000, 20,000, 25,000, 33,333 and 50,000 µs, peak skips in one frame, total duration and excess above 16,667 µs. Thresholds are cumulative. A draw frame may be a menu or transition. |
| 6–10 | For draw frames over 18 ms, overlapping counts for skips, missing or interrupted audio, a fence of at least 3 ms, setup, FIFO plus jump or semaphore time of at least 4 ms, new or queued pipeline work, queued or active SPU jobs, a read of at least 4 ms and at least 256 KiB uploaded. Coincidence alone cannot identify the bottleneck. |
| 11–19 | Early batch hints and sends, all draw-frame fence time, fence and frame time on sends, sends over 18 ms, geometry draws on the slowest frame, its duration, total setup and texture time, total vertex and draw ms. Sent frames are selected by prior load. Compare similar scenes. |
| 20–27 | Latest retention and idle limits, scheduled and postponed links, late requests and adopted jobs, restored and observed history sizes. Window counts of completed demand jobs and driver calls at least 1 s, total driver ms, queue waits at least 250 ms and at least 1 s, total queue ms. Adopted jobs are separate. Work can run concurrently. |
| 28–35 | Cumulative per renderer. Fragment references, checks skipped, upload calls, invalid resolutions, direct color resolutions, sampler reuses, deferred bindings and null bindings. Compare deltas within a session. A null binding can be intentional. |
| 36–39 | Prefetches queued and used, ready count plus 8-bit discarded and failed counts, total and peak demand wait ms, peak background and synchronous fill ms. A read issued near a window boundary can complete in the next window. |

## Xbox beta 1.4.0.37

This beta targets repeated rendering work and loading stalls across games, with additional changes for **Mortal Kombat (2011)** and **Komplete Edition**.

- **Frame time**. The Xbox renderer can reuse identical shader settings and texture parameters within a command buffer. It also reuses more texture bindings in LittleBigPlanet 1–3, inFamous and MK9. Changing the resource or its layout invalidates the match. LBP1 and LBP2 also use the faster transform upload path.
- **Loading and new effects**. Startup workers can build independent shaders together sooner. Requests for effects already needed on screen take priority. The pipeline cache ignores blend settings only where they cannot affect the output.
- **MK9 fights**. Repeated demand for independent graphics work can engage another compiler sooner. During sustained slow frames the renderer can send a second batch of completed draws early when synchronization permits. Resolution, effects and frame limits are unchanged.
- **Audio**. After repeated late mixer wakeups, the app briefly adjusts sleep timing while enough audio remains buffered. This keeps the existing audio speed and buffer size.
- **Diagnostics**. Paired reports measure how often shader settings were reused. MK9 also counts early batches and samples with clusters of vivid colors near the arena floor. These counters can help investigate the colored patches, but ordinary effects can also trigger them. No screenshots are stored or sent by this check.

Update in place and keep your caches and defaults. Compare a first fight and a rematch on the same stage, then switch stages. Other useful comparisons include a busy LBP2 story scene, the LBP3 level transition and entering a new area in inFamous. Console performance and the appearance of the arena floor still need verification.

## Automatic measurements in 1.4.0.37

Run `python3 uwp/bench/mk9_report.py export.json` for MK9 or other titles with the new counters. Use `--base` to restore legacy CSV fields. Bit 11 (0x800) of column 351 marks the extra data on an existing title tag. Without this bit the previous layouts apply.

For title codes 1–4, columns 216–219 record fragment context requests, context reuses, texture parameter requests and parameter reuses. The extension is omitted when those columns are occupied or the report would exceed the size limit. Clear the four columns and bit 11 to restore the prior row.

For MK9 the .36 masks instead select 47 previously empty cells. Words 40–43 hold the same four metrics in the same order. Words 44–46 each hold two unsigned 16-bit counts, low half first. They cover second batches and those on frames over 18 ms, sampled pictures and pictures with at least three qualifying tiles, then qualifying pictures with skipped draws and the peak qualifying tile count. If space is tight the writer tries the 40-word .36 layout before omitting the optional extension.

The picture check runs at most twice per second on an existing 720p or 1080p BGRA display copy before filtering. A tile needs six or more bright saturated samples. A row needs at least three such tiles spanning at least three hue categories in total. Only aggregate counts leave the check. No coordinates or pixels are included.

## Xbox beta 1.4.0.38

This update targets LittleBigPlanet crashes, level transitions and rendering stalls. Several changes apply across games.

- **LittleBigPlanet** starts with stricter checks on the default RSX command queue. Recovery now preserves the first command after a reset and avoids saving a recovery point inside a packet. Other games using Atomic mode switch to stricter reads after a fault.
- **LittleBigPlanet 2** can retain more graphics programs prepared at startup when both system and graphics memory have room. Memory pressure still releases cold programs, and manual limits still apply.
- **Level loading** uses larger blocks for eligible read-only disc transfers in all three LittleBigPlanet games. LBP3 can read an independent temporary file while another flushes. Saves, writes and file closure retain their exclusive locks.
- **Shared rendering and startup** reuse matching shader settings and alternating texture parameters within a command buffer. Small additions to a warm SPU cache can be saved separately, preserving the original archive.
- **Automatic reports** can identify the type of a terminal command queue fault. LBP2 and LBP3 record internal draw sizes and anti-aliasing. LBP3 also tracks whether a thread waiting during a quiet transition was picked to wake up and whether it resumed.

Keep the existing caches and defaults. Console checks should cover the LBP1 crash location, a busy LBP2 story level and the LBP3 transition after the cutscene. Frame limits and resolution settings are unchanged. Recovery, picture quality and sustained frame rates still need confirmation on Xbox.

## Automatic measurements in 1.4.0.38

Run `python3 uwp/bench/mk9_report.py export.json` on local reports. The decoder supports tagged FIFO incidents as well as gameplay exports. The `--base` option restores the earlier gameplay columns. All indexes below start at zero. Existing gap details and live driver records take precedence.

A terminal FIFO failure may add the marker `0x46333801` to column 50 of a 66-word incident sample. Column 51 carries the first and most recent recovery categories in the low two nibbles. Values 1–7 identify a method fault, unavailable header mapping, malformed control, first argument, later argument, nested call or unmatched return. Bits 8–14 record all categories seen, bits 16–23 count recoveries up to 255, and bits 24–26 indicate ordered reads, remaining arguments and the restore position. Bit 31 indicates termination. No command words or addresses are included.

For LBP2 and LBP3, bit 13 of column 351 marks the optional view data. Columns 388 and 389 each store width and height in successive 12-bit fields. The first is the latest logical display source. Its upper byte indicates gamma adjustment, limited RGB, stereo, automatic AA, guest multisampling, host multisampling, a guest multisample pass using a single host sample, and a change of source size. The second is the strongest exact majority among the first two distinct eligible color viewports tracked per busy frame. Bits 24–30 give the percentage of qualifying frames dominated by smaller widescreen draws, with 127 for unknown. Ties are excluded. Bit 31 flags changes in majority size. These measurements cannot by themselves determine final picture quality.

For LBP3, bit 12 of column 351 marks transition data. The four bytes of column 390, low first, count newly watched long semaphore waits, selections by a post, timeouts and successful returns. The low byte of column 391 flags untimed and timed waits, FIFO and priority scheduling, primary thread involvement, a post selecting another waiter, a selected thread still parked, and uncertain observations. The other bytes count observations, observations with a competing post and observations still parked after selection. The same wait can span several windows. No wakeups are forced. In the storage timing layout, bit 30 of the peak read detail in column 121 indicates a read acquired during a shared temporary-volume flush.

## Xbox beta 1.4.0.39

- **LittleBigPlanet couch co-op** hands the picker back to you after a failed automatic choice. A brief fade or pause can no longer restart that timed-out choice. Switching a controller's assigned profile clears its previous automatic selection.
- **Choose again on rejoin** is available under a secondary player in the in-game Profiles menu. This clears the remembered choice without changing the current character or any save. Leave and rejoin in LBP, then choose the intended name.
- **LBP profile activity** is now visible in the pause menu. Profiles shows live progress and content file activity for each local name, including names used inside LBP without a controller assignment. Changes count successful progress-file writes and renames during this run. One save can involve several changes. File activity alone cannot confirm a particular sticker.
- **PS3 users and game data** respect the game's allowed list when the native picker is unavailable. Valid user IDs above 16 can be looked up in Save Data. Game Data creation flushes open writers under the temporary folder before moving it into place and reports a failed move to the game.
- **Graphics** keeps more expensive startup programs available across small memory dips in games using automatic retention. Memory pressure, user limits and background prediction limits still take precedence.

Update in place and keep your caches. To check LBP2, assign two named profiles and confirm the same names inside the game. Collect a new sticker together, return to the pod and wait for the save indicator to clear. Compare the profile activity, then relaunch and check the second player's Popit. Existing files are never copied between players. Gameplay and sustained FPS still need console testing.

## Automatic measurements in 1.4.0.39

Run `python3 uwp/bench/mk9_report.py export.json` to decode the new LBP fields. Bit 14 of column 351 marks two optional words when no gap detail occupies the space. Clear that bit and zero columns 392 and 393 to recover the previous layout. Indexes start at zero.

Column 392 carries separate 16-bit flags for the host and all other local accounts, low half first. The low half of column 393 repeats the same flags for events matching the configured second account. They include Game Data checks and creation, file opens, progress and content transfers, sync calls, renames and errors. The upper half of 393 distinguishes account configuration, path matching, staged sync, native picker results and ordinary Save Data operations. A secondary account in the game can differ from the shell assignment. Events are aggregated, so several users or operations can contribute within a single window.

The per-name activity counter stays on the console and resets at launch. The new report fields contain no profile names, user numbers, controller IDs, filenames or save contents.

## Xbox beta 1.4.0.40

- **LittleBigPlanet 2 Special Edition (BCUS98372)** now defaults to Safe SPU blocks as a stability precaution. An explicit per-game block size still wins. The first launch with Safe can take longer while a separate cache warms up.
- **Game Data** can reuse an existing LBP2 Special Edition folder when it has a USRDIR and the staging folder contains only an empty USRDIR. The game gets usable paths instead of an error on that collision. Existing metadata stays in place. New metadata uses a no-replace commit for reused folders. A staging folder with new user content cannot take this shortcut.
- **Crash reporting** can distinguish a repeat of the LBP2 main-thread read fault from other low-address reads. Paired reports include the effective SPU mode, Game Data results and counts of profiles with activity. No names, file contents or addresses are sent.

Update over the existing installation. Keep saves and caches. The specific cause of the PPU fault is unconfirmed. For console validation, repeat the same local co-op sequence and check that both players can return to the Pod, load another level and retain progress after restarting.

## Automatic measurements in 1.4.0.40

On an eligible live 66-word LBP2 incident, column 50 contains 0x50343001. Column 51 classifies unmapped PPU main-thread reads below 4 KiB. Code 3 means the reported site and offset, 2 means the same site with another low offset, and 1 means another site. Other evidence, including live draws and shutdown, takes precedence. A missing tag is inconclusive.

Column 55 uses the existing SPU block size and decoder codes (two bits each, block size first). Column 56 records three session counts in its low three bytes, respectively guest accounts with progress-file activity, guest accounts with a sync after a write and accounts with a directory, open or transfer error. The upper byte flags reuse, publication failure and successful new Game Data publication in bits 0, 1 and 2. These are session observations and can precede the crash by several minutes.

## Xbox beta 1.4.0.41

- **LittleBigPlanet 2 Special Edition** returns to Mega SPU blocks by default. During large bursts of new code after gameplay starts, at most two background optimizers can claim new work. If both the game and interface stop updating, that limit falls to one. Explicit block settings still take precedence.
- **LittleBigPlanet audio** preserves the actual queued sound on resume and lets excess silence drain while ports are idle. LBP1 can shorten a single wait after repeated missed audio slots show a full eight- or sixteen-block gap. The sample rate stays fixed.
- **Mortal Kombat 9 and Komplete Edition** can submit a second group of draws earlier in medium-sized fights when setup and display waits repeatedly run long. Compatible 2D textures can reuse sampler settings. A visible effect still waiting after a second can use an idle priority slot even at the end of a queue.
- **Shared graphics and compiler changes** let repeated requests for a visible shader use an available priority slot during larger bursts. The compiler now prevents overlapping memory commits by parallel workers. A missing LLVM result leaves the fast entry intact.
- **Game Data** avoids rewriting unchanged metadata during read-only checks. Failed metadata writes return an access error to the game.

Update in place over .40 and keep your saves and caches. The first launch can warm the Mega cache if it is missing. The level-entry failure and audio delay still need console verification. Try successive pod-to-level transitions in LBP2, pause and resume during a longer LBP1 level, and play back-to-back MK9 fights with different arenas.

## Automatic measurements in 1.4.0.41

Run `python3 uwp/bench/mk9_report.py export.json` to decode the optional measurements. On tagged LBP1 gameplay rows with bit 8 set in column 351, column 438 carries the mean contiguous lead in 1/256 blocks and the group count in the upper half. Column 374 holds four bytes from low to high for empty groups near wrap, learned handoffs, shortened probes and audible returns.

An idle LBP2 incident can carry the existing 0x574b2300 work marker plus the low four SPU configuration bits in column 50. The record includes pending and active work, render stage and age, driver delays, readbacks, retries and deferred work. Column 60 counts memory waiters up to 255. Live draw, FIFO and PPU fault data take precedence. Missing fields are inconclusive.

## Xbox beta 1.4.0.42

- **LittleBigPlanet 2 startup** changes the handoff after the last SPU module. Xbox checks each worker for completion before reading its result and builds the dispatch table on the coordinating thread. Shared gaps in SPU programs no longer trigger repeated sorts. The progress screen names the final step instead of counting down at 100%.
- **Cached shaders** can reuse a local index on subsequent launches. The first pass builds the index from the existing files. Changed entries and cache misses use the ordinary reader. The index shares the private driver cache budget. Parallel readers can open unrelated programs in the same bucket concurrently.
- **Pipeline linking** uses validated shader states and skips duplicate scheduling hints across games. On large LBP1 and LBP2 caches with matching history, the loader can postpone secondary variants beyond the first 1,792 matching entries. It still links each distinct shader stage. Idle prediction and real draws can share a pending link when the full pipeline key matches. Graphics settings stay unchanged.
- **LittleBigPlanet audio** can ease an elevated recovery target back to the default after stable playback in the original game. A shallow queue, fresh loss or repeated interruptions keep the extra protection. Playback stays at the original sample rate.
- **Manual save states** use faster compression with the existing snapshot format. The overlay shows the current phase, elapsed time and compressed MiB written. A short frame write prevents replacement of the previous save. Snapshots may be larger.

Update in place over .41 and keep your caches. Compare the first and second launches of the same game. Check LBP2 through the pod and into a level, then try a longer LBP1 session with a manual save and restore. Startup times, the final SPU handoff and audio synchronization need console verification.

## Automatic measurements in 1.4.0.42

During startup, when there is no higher-priority stall or shutdown record, zero-based column 212 can contain 0x53500000 plus a phase number. Columns 213 and 214 hold the completed and total worker count for phase 1, linked and total prefixes for phase 2, zeroes during packing (3), zero and planned KiB for writing (4), and zeroes during publication (5). During graphics linking, phase 6 gives descriptor index hits and listed files. Missing tags are inconclusive. Completed launches retain the existing boot measurements.

For manual saves, system operations 52 through 60 in the quit lane identify opening, header, game cache, installed data, memory, system objects, compression finalization, file commit and cleanup, respectively. No filenames or guest data are added to the reports.

## Xbox beta 1.4.0.43

- **LittleBigPlanet 2 audio** targets repeated or missing sound during level changes. If the game fills its MIX queue repeatedly, background graphics work gives it a short break. After a late wake, the mixer can rebuild its buffer gradually when the game has supplied all active ports across a ring wrap. Repeatedly unsuccessful waits for an empty group can end earlier so the game gets its next notification. Sample rate and samples per block stay unchanged.
- **Level streaming** lets a small read continue during a profile flush when Xbox can verify a separate read-only file on the same volume. The original save still finishes before close. Shared files, uncertain identities and changes to the filesystem retain the usual lock.
- **Graphics loading** lets a large LBP2 shader cache prepare up to 192 postponed pipelines during idle time when memory permits. Existing expensive pipelines can survive a brief dip in available memory. Visible materials waiting in a long queue can use a second existing worker at normal priority while frames are advancing. Memory pressure and audio take priority. No resolution or texture quality changes.

Update in place over .42 and keep your caches. The SPU startup path is unchanged. For a direct comparison, enter a level where sound repeated, return to the pod and enter it again. Listen for music or speech repeating when loading finishes and check how quickly the background appears. These changes have host test coverage. Actual load times, graphics and playback need console verification.

## Automatic measurements in 1.4.0.43

In tagged cache windows with type 1, title 2 and free first-game fields, columns 133 and 137 contain cumulative postponed/late links and scheduled/adopted predictions respectively (low/high 16 bits, saturated). These counts cover the whole prediction plan. For HDD0 the peak read detail uses bit 31 for a profile-sync overlap. Bit 6 of the peak mutation descriptor on an HDD0 sync marks an admitted read. File names, file identifiers and profile contents stay local. An absent marker on a peak does not rule out other overlaps.
