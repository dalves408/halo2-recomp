# Halo 2 static recompilation (Xbox to native Windows, Linux and Android)

<a href="https://recomplauncher.com/game/halo2-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
[![Install With Decomp Buddy](https://decompbuddy.com/install-button.svg)](https://decompbuddy.com/games/halo-2-halo-2-recomp-xbox?install)
[![Join the Discord](https://img.shields.io/badge/Discord-Join%20the%20community-5865F2?logo=discord&logoColor=white)](https://discord.gg/3PEbG27wYU)

A static recompilation of the original Xbox Halo 2 into native programs for Windows x64,
Linux (including the Steam Deck) and Android, built on the xboxrecomp toolkit. The x86 game
code is lifted to C, and a reimplemented Xbox kernel, NV2A GPU (Direct3D 11 on Windows, Vulkan
on Linux and Android), APU and USB stack run it.

**Version 1.2.9** is out, from
[Releases](https://github.com/dalves408/halo2-recomp/releases/latest):

| Platform | Download |
| --- | --- |
| Windows | `Halo2-Recomp-Setup-1.2.9.exe` (installer) or `Halo2-Recomp-v1.2.9-Windows-x64.zip` (unpack and play), or RecompLauncher / Decomp Buddy (badges above) |
| Linux, Steam Deck | `Halo2-Recomp-1.2.9-x86_64.AppImage` ([below](#linux-and-steam-deck)) |
| Android | `Halo2-Recomp-1.2.9-Android-arm64.apk` ([below](#android)) |
| Dedicated server | Windows: `h2server.exe` in the game; Linux and Raspberry Pi AppImages, Docker and Unraid ([below](#dedicated-server)) |

The optional
[hi-res texture pack 4.1](https://github.com/dalves408/halo2-recomp/releases/tag/textures-4.1) is a
separate download (below).

**No game content is in this repository.** You need your own retail Halo 2 disc. The
recompiled C (`src/recomp/gen/`) is generated from your copy of `default.xbe` and is not
committed.

## Installing

Three ways, all from the same release. All you need is your Halo 2 disc (below).

- **ZIP:** unpack `Halo2-Recomp-v<version>-Windows-x64.zip` into a folder you can write to (not
  Program Files) and start `halo2_recomp.exe`. The first time (from 1.1.9), it asks for the disc
  image, or `default.xbe` in a folder of the disc's files, and sets up the game files with a
  progress window, as Setup does. Decomp Buddy installs this ZIP.
- **RecompLauncher:** asks for the disc on its setup screen (see below).
- **Setup:** an installer with Start menu shortcuts, described here.

Download `Halo2-Recomp-Setup-<version>.exe` from the latest release and run it. All you need
is **your Halo 2 disc** (USA, Europe; Spain; Germany): a disc image (`.iso`/`.xiso`, a full Redump image or a
trimmed XISO) or a folder with its files.

**The Spanish and German discs work too.** The campaign then speaks that disc's language: its 16 campaign files go to
`Voices\Spanish` or `Voices\German`, and the game starts in that language. The English voices are not on those discs; to
get them, add the USA/Europe disc under Voice packs in the settings (GAMEPLAY).

**Title update 1.5 is included** (1.0.3 and newer): the disc's own `default.xbe` and
`downloader.xbe` are patched with the included title update patch, and each result must match
the real 1.5 file byte for byte. A folder that already has the update applied works too.

Setup copies the 79 files the game uses (about 4.7 GB) and checks each one against its
pinned size and SHA-256. It fails with a clear message (wrong disc, damaged dump, folder not
writable). No game files (maps, sounds, videos, the disc's
executables) are in the Setup or the release ZIP; the title update patch holds only the
difference between the disc's executables and the update's.

- **Portable:** everything is in the install folder (default `C:\Games\Halo 2 Recomp`):
  the programs, `game_files\` (the disc's files) and `data\` (settings, key map, saves,
  console identity, logs, downloaded content). There is no uninstaller, no Apps entry and
  nothing in the registry or your profile; delete the folder and the shortcuts to remove
  it. Setup refuses a folder it cannot write to, such as Program Files.
- **Update or repair:** run a newer Setup and choose the same folder. It shows the
  installed version and replaces only the program files: no disc needed, and saves,
  settings and the identity are kept. The same version offers Repair or Quit; an older
  Setup warns before downgrading.
- **Shortcuts:** Start menu entries for the game and its settings program, and an optional
  desktop shortcut. (Insignia Setup, a separate program up to 1.1.7, is the settings
  program's XBOX LIVE tab from 1.1.8; Setup removes the old one.)
- **Hi-res texture pack:** an optional task in Setup (unticked), or its own installer (below).
  With an older official pack installed, Setup offers the update to 4.1, ticked;
  unticked, the old pack is removed and the game uses its original textures.
- **RecompLauncher:** the release ZIP carries `recomplauncher.json` for
  [RecompLauncher](https://recomplauncher.com/sdk) (level 3). It asks only for the
  disc, imports it with `halo2_import.exe --prepare` (title update 1.5 included), and uses the
  same `data\settings.ini`. The game files stay in `game_files` (`keeps_copy`), so a new release
  needs no disc again. RecompLauncher installs every update itself: started by it, or in a folder
  it installed, the game's own update check is off. Its Big Picture mode always starts the game
  fullscreen.

## Linux and Steam Deck

`Halo2-Recomp-1.2.9-x86_64.AppImage` is Setup and the game in one file (64-bit Linux with
Vulkan; from 1.2.2). Make it executable (`chmod +x`, or Properties > Permissions) and start it.

- **Setup window:** it sets the game up from your Halo 2 disc image (and the Map Pack disc image,
  if you have it) into a folder you choose. Disc images beside the AppImage are found by
  themselves. It can also add Halo 2 to the application menu and to Steam (Library >
  Non-Steam, with its artwork), and install the hi-res texture pack. With no desktop it installs
  into its own folder with no questions; `--help` lists the options.
- **Portable folder** (from the release after 1.2.9): make a folder beside the AppImage, named like it plus `.home`
  (`Halo2-Recomp-1.2.9-x86_64.AppImage.home`). Setup then puts the game, its saves, settings and textures in there, and
  the game starts from there.
- **Halo 2 Settings** (from 1.2.5): what `config.exe` is on Windows, in the application menu: all settings, the
  controls, the Xbox Live identity, the Map Pack and Vista discs, and the Map Pack's bonus videos. The AppImage's
  `--settings` opens it too. On a Steam Deck it is in Desktop Mode only; Setup does not add it to Steam.
  Turning the videos into H.264 needs `ffmpeg` on your system; they play without it. When you add an Xbox Live
  identity, the game signs your saves for it and first copies them to `data/backup/`.
- **VSync, widescreen shape, SMAA and 5.1 sound** (from 1.2.5) are in F1 and Halo 2 Settings. SMAA is off by
  default on Linux.
- **Settings:** **F1**, or **View + Menu** (BACK + START) on a controller and the Steam Deck. The
  menu matches the Windows one: render scale, mouse aim and sensitivity, key bindings, button
  prompts, draw distance and the rest. The keyboard layout is the same as on Windows, and **ESC**
  asks before quitting (a campaign is saved first).
- **Steam Deck:** it plays in Game Mode and in Desktop Mode. In Desktop Mode, Steam's desktop
  layout also turns controller presses into keys; the game drops those copies, so menus don't
  skip. A gear in the corner of the touch screen opens the settings.
- **System Link over the internet or a VPN:** put the server's or the other PC's address, one
  line, in `data/server_address.txt` in the game folder.

<p>
<img src="docs/screenshots/linux-setup.png" alt="The Linux Setup window's options page" width="49%">
<img src="docs/screenshots/linux-settings.png" alt="The settings menu on Linux, Controls tab" width="49%">
</p>

## Android

`Halo2-Recomp-1.2.9-Android-arm64.apk`, for 64-bit Android with Vulkan (from 1.2.2). A controller
is recommended; on-screen touch controls are there too (a Fire button, or double tap as a setting).

- **First start:** choose your Halo 2 disc image, and the Map Pack disc image if you have it (put
  them in Downloads). The game is set up on the device, or on a removable SD card where the game
  files are.
- **Settings:** **Back**, or **Back + Start** on a controller: resolution, 60 fps,
  the hi-res texture pack (installed from the menu) and a **Server address** for System
  Link over the internet or a VPN.
- System Link plays with the PC builds and the dedicated server.

- **Frame rate** (from 1.2.5): Auto plays at 60 fps and changes to 30 on a device that cannot hold it. Auto never
  makes the picture less sharp than the Xbox's for it; 60 fps, chosen by hand, may. **Resolution** > Match display is
  the sharpest.
- **Maps after the install** (from 1.2.7): **Game > Add maps** takes the Map Pack disc, the Halo 2 for Windows Vista
  disc, a maps ZIP or a folder.
- **Xbox Live and Content Download** (from 1.2.8): **Online > Xbox Live** in the settings loads your own console's
  identity and Insignia account ([below](#xbox-live-insignia)).
- **Android version:** 11 or later (13 before 1.2.5).

<img src="docs/screenshots/android-touch.png" alt="Android: the title screen with the on-screen touch controls" width="60%">

## Settings

`config.exe` beside the game (Start menu: Halo 2 Recomp Settings) and F1 in the game edit
the same `data\settings.ini` and `data\keymap.ini`:

- **Tabs** (from 1.1.8; one VIDEO page before): **DISPLAY** (render scale: Native, the
  screen's own resolution, or 1x to 5x; fullscreen, VSync, frame rate, widescreen),
  **GRAPHICS** (anti-aliasing, anisotropic filtering, hi-res textures, smooth motion, motion
  blur), **GAMEPLAY** (field of view, centered crosshair, HUD at screen edges, language),
  **NETWORK** (XLink Kai, Public server, System Link), **CONTROLS** and **EXTRAS**. In the F1 menu, Page Up /
  Page Down or LB / RB switch tabs.
  - A help box explains the selected setting; a small clock after a name marks the ones that
    take effect at the next start.
  - Settings that don't apply are greyed, with the reason in the help box: HUD at screen edges
    when Widescreen is Off, field of view and mouse aim in Xbox Live and XLink Kai games, System
    Link with Xbox consoles without a verified console identity.
  - Both menus and RecompLauncher's settings come from one table, `lang/settings_table.json`.
- **Hi-res textures:** on or off. Without the pack (from 1.1.8), `config.exe` (GRAPHICS:
  DOWNLOAD AND INSTALL) or the F1 menu (the Hi-res textures row: Enter, A or a click)
  downloads and installs it; in the game it carries on while you play and is used from the
  next level.
- **Anti-aliasing** (from 1.1.0): **SMAA** (the default) or Off. SMAA smooths edges after the
  frame is drawn and costs almost nothing; it replaced the FXAA and MSAA settings (MSAA 4x
  cost about 40% of the frame rate). Settings from earlier versions switch to SMAA.
- **Smooth motion** (from 1.0.9, on by default): Halo 2 updates its world 30 times a second;
  smooth motion draws the frames in between, so characters, vehicles, effects and cutscene
  cameras move at 60 fps. Only the drawing changes: the game's logic, aim and network play
  still run at 30 updates a second. It takes effect at once.
- **Motion blur** (from 1.1.8, off by default): blurs the 3D view along the camera's movement
  when you turn or move quickly. The HUD and your first-person weapon stay sharp. It takes
  effect at once.
- **HUD at screen edges** (from 1.1.8, off by default): in widescreen, the HUD pieces at the
  sides (motion sensor, shield, weapon and grenade panels, with their numbers) move out to the
  edges of the screen during play. Off keeps the HUD in the middle 4:3, as the game drew it.
  Menus and cutscenes are not changed.
- **Frame rate** (from 1.0.6): **Auto** (the default) plays at 60 fps and switches to 30 for the
  rest of the session when the PC cannot hold 60 in play (an even 30 looks better than an
  uneven 40-50); **60** or **30** fixes it. Xbox Live matches run at 30 whatever it says.
- **CONTROLS:** every action with up to three keys or mouse buttons, plus mouse aim,
  sensitivity and invert (below).
- The F1 menu works with the keyboard, a controller or the mouse: click a tab, a row or its
  arrows, the wheel moves between rows, right click steps a setting back or clears a
  binding. On a controller, **hold Back and press Start** to open or close it.
- F11 or Alt+Enter switches fullscreen in the game and keeps the choice. Esc asks to quit.
- Esc and F1 pause the game only in single-player campaign (from 1.0.8). In split screen,
  System Link and Xbox Live the game keeps running under the menu, so no one drops out;
  your own player stands still while it is open.
- **Updates:** the F1 menu and `config.exe` check this repository's latest release (at most
  once every two hours) and show an UPDATE banner when there is a newer one. Choosing it
  runs `Halo2 Updater.exe`, which downloads the release ZIP, copies it over the install and
  starts the game again. `data\` and `game_files\` are never touched, so saves, settings,
  the key map and the console identity stay.

## Reporting a problem

Click **Report a problem** in `config.exe`. It opens:

- the logs folder (`data\logs`), with the newest log selected;
- a new GitHub issue filled in with the game version, Windows, CPU, GPU and memory.

Describe what happened and drag the log onto the issue (GitHub needs a free account).

On Android (from 1.2.9), choose **Report a problem** on the menu's Game page. If the game does not start,
hold your finger on the app's icon instead. It saves one ZIP in Downloads with the newest logs, why the app
closed, the settings and the device. Network addresses are hidden, and nothing is sent until you share it.

The game writes one log per run, keeping the last three and stopping routine lines at
20 MB. The log contains:

- a `[BUILD]` line (version, symbol id, Windows, CPU, GPU, memory);
- `[VIDEO]` lines when it starts and when a setting changes;
- a `[FREEZE]` report with every thread's call stack when no new game frame comes for 10
  seconds (from 1.2.0 it also catches a hang that keeps showing the same picture, such as a
  white screen), and a `moving again` line if the game recovers;
- a `[CRASH]` report for a fatal error;
- `[SHADER-KEY]` lines (from 1.0.6): the shaders your PC has built that the release's starter
  list does not have yet. They hold only the game's own shader settings, no names, paths
  or hardware details, and they let the next release build them in the background at the
  first start instead of mid-level (`scripts/merge_shader_keys.py`);
- `[XA2]` audio lines (from 1.0.8): the kind of output device (speakers, headphones, HDMI...,
  never its name), when the game first makes sound, and every 30 seconds its peak level,
  silent time, underruns and refused buffers. A lost output device or a change of Windows'
  default output is logged, and the sound moves to the current default device by itself
  (`RECOMP_AUDIO_FOLLOW_DEFAULT=0` keeps the first one).

Your Windows user name is blanked out. The `.pdb` files stay with the developer:
`scripts/symbolize_log.py` turns the offsets in a report into function names.

## Layout

| Folder | What it is |
| --- | --- |
| `halo2-native-tu15/` | The game: the 1.5 (title update 5) build. Runtime, D3D11 GPU backend, settings and overlay, installer and lift scripts |
| `xboxrecomp-toolkit/` | Vendored toolkit: kernel, NV2A, APU, USB, input and network (NVNET, System Link, the Xbox Live router) runtime, plus the Python lifter (`tools/`) |

## Building (Windows)

Requirements: Visual Studio 2022 with the C++ x64 tools and "C++ Clang tools for Windows"
(for the six math functions in `halo2-native-tu15/src/coremath/`), CMake, Ninja and Python 3.

1. **Game files.** Point the installer at your retail Halo 2 disc (an .iso/.xiso image, a
   drive, or an extracted folder). It checks the retail executable, copies the disc's game
   data, and patches it to title update 1.5 automatically, verifying every result by SHA-256:
   `python halo2-native-tu15\installer\tu15_install.py --disc "<path to Halo 2 disc>" --dest halo2-native-tu15\game`
2. **Analyze and lift `default.xbe`.** Copy `halo2-native-tu15\game\default.xbe` to
   `halo2-native-tu15\analysis\default.xbe`, then run, in PowerShell:
   ```
   halo2-native-tu15\analysis\run-pipeline.ps1
   halo2-native-tu15\analysis\run-lift.ps1
   python halo2-native-tu15\analysis\apply-gen-patches.py
   python halo2-native-tu15\analysis\recover-functions.py 0023E5A2:514 00331F68:2 00412A20:268
   ```
   This writes the generated C to `halo2-native-tu15\src\recomp\gen\`, reapplies the
   hand edits to it, and adds three functions the analysis does not find. Without the last
   step the game's `fmod(0, y)` goes wrong and the log fills with `Failed to resolve VA`.
3. **Lift the content downloader** (`downloader.xbe`, the disc's Xbox Live content
   installer). Copy `halo2-native-tu15\game\downloader.xbe` to
   `halo2-native-tu15\analysis-downloader\downloader.xbe`, then run:
   ```
   halo2-native-tu15\analysis-downloader\run-pipeline.ps1
   python halo2-native-tu15\analysis-downloader\apply-gen-patches.py
   ```
   This writes `halo2-native-tu15\src\downloader\gen\`.
4. **Build.** Run `halo2-native-tu15\build.cmd` (or
   `cmake -S halo2-native-tu15 -B halo2-native-tu15\build-ninja -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DXBOXRECOMP_BUILD_TESTS=OFF`
   then `cmake --build halo2-native-tu15\build-ninja --target halo2_recomp halo2_downloader halo2_config halo2_insignia_setup`).
5. **Run** one of the launchers in `halo2-native-tu15\`. F1 in game (or
   `build-ninja\Config.exe`) opens the settings.

| Launcher | What it is |
| --- | --- |
| `Launch-Halo2.cmd` | Offline: campaign and split screen |
| `Launch-Halo2-SystemLink.cmd` | System Link over the LAN, and over Tailscale when it is connected |
| `Launch-Halo2-Insignia.cmd` | Xbox Live through [Insignia](https://insignia.live), with your own console identity (below) |

The game runs in one window from start to exit, including the hand-over to the content
downloader and back. All saves and settings stay in the install folder: `SaveData\`,
with the settings in `SaveData\settings.ini`. Every launcher loads the console identity
when one has been set up, so the game's disk cache matches whichever launcher is used.
The offline launcher has no network; the System Link launcher's internet router is off.

### Release (Setup and RecompLauncher ZIP)

`python halo2-native-tu15\scripts\build_installer.py --version X.Y.Z` builds the player release in
`build-release\`:

- **Build settings:** the C runtime linked in, a `.pdb` for every program, the Windows
  subsystem, and no developer switches.
- **Version:** it sets the version resources (`res\*.rc`) and `src\version.h`.
- **Symbols:** it keeps each program and its `.pdb` in `out\symbols\X.Y.Z` (never shipped).
- **Setup:** it draws the Setup's pictures from `res\halo2.png` (`scripts\make_icon.py`
  makes the icon) and compiles `installer\halo2.iss` with Inno Setup 6.6 or newer (found by
  itself, or `--iscc`).
- **ZIP:** it writes the RecompLauncher ZIP (`scripts\recomplauncher_manifest.py`).
- **Bot starter memory:** `installer\bot_starter` goes into every package. Refresh it before a
  release with `scripts\update_bot_starter.py <bot_memory folder> ...` (or `--hub`): it takes each
  map's most experienced copy and leaves out all names and player records.
- **Shader starter list:** `installer\shader_keys.bin`, when present, goes into the Setup and
  the ZIP beside the game. At the first start (or the first after a release adds 20 or more)
  the game pauses behind a "PREPARING SHADERS" panel while every core builds them, then goes
  on by itself; Esc, B or a click plays at once and builds the rest in the background. Grow it from players' logs (and `data\shader-cache\keys.bin`
  files) with `python halo2-native-tu15\scripts\merge_shader_keys.py <logs or .bin files>`.
  It is recorded in play, so like the title update patches it is shipped, never committed.

Everything lands in `installer\Output` with `.sha256` files. `installer\manifest.h`
(sizes and hashes only) comes from `installer\gen_manifest.py <game folder> <disc image>`.
Both outputs contain code translated from the game, so they are never committed.

## Languages

**Language** in the F1 menu (VIDEO) or `config.exe`: English, 日本語, Deutsch, Français, Español,
Italiano, 한국어 or 繁體中文 (`language=en|ja|de|fr|es|it|ko|zh` under `[display]` in
`data\settings.ini`).

- **The game's text** is the disc's own: the USA/Europe disc holds all eight languages. Halo 2
  reads the console's language setting when it starts, so a change applies at the next start.
- **The F1 menu and `config.exe`** switch at once. Their text is `lang/ui_strings.json`, made
  into `src/h2_lang_table.h` by `scripts/make_lang_table.py`. Japanese, Korean and Chinese are
  drawn in Windows' own fonts for them (Yu Gothic UI, Malgun Gothic, Microsoft JhengHei UI).
  Key names stay as they are on the keyboard. These translations have not been reviewed by
  native speakers yet.

## Mouse and keyboard

Turn on **Mouse aim** in the F1 menu, or in `config.exe` (CONTROLS).

- **Aim:** the mouse turns the player directly, with no stick acceleration. The mouse is
  added to the arguments of the game's own turn function, so the pitch and vehicle-seat
  limits still apply.
  - Sensitivity and invert are in the same menus. F9 frees the pointer, which is hidden
    while you aim.
  - Relative and absolute mouse input both work (absolute: remote desktop, KVMs,
    tablets).
  - No aim assist with the mouse: nothing pulls the view, and shots go where the crosshair
    points. Homing, lock-on and the sword's lunge still work. A controller keeps its aim assist.
- **Menus:** outside play (intros, menus, cutscenes, pause), left click is Start and
  right click is B.
- **In play:** the mouse buttons and the wheel are bindings in the key map. Rebind them
  in F1 (applied at once) or in Config.exe.
- **Keys:** `keymap.ini` has Halo 2 for Windows' layout. The player's copy, with any changes,
  is `data\keymap.ini` (`SaveData\keymap.ini` in a development tree).
  Each key does what the CONTROLS page says, whatever Thumbsticks and Button Layout the
  Halo 2 profile has. **Clear All** empties the page to set every key yourself; the menus
  keep working with the arrows, Enter, Space and Backspace.
- **Controller buttons:** the CONTROLLER page (**Buttons** on Android) sets the button of each
  action and which stick moves. It counts in play only: the menus keep A and B. Left at the
  defaults, the profile's own layouts apply.
- **Controller only on Xbox Live:** sign-in is never blocked. The mouse turns itself off
  (aim, buttons, menu clicks, the captured pointer) when the player picks XBOX LIVE in the
  main menu, and back on with Campaign, Split Screen or System Link.
  - These are entry hooks on the four main-menu choices, matched to the retail functions
    the Halo 2 decompilation documents.
  - An Xbox Live match's traffic also turns the mouse off, for games joined from an
    invite.

## Widescreen

True widescreen, 16:9 by default. Change it in F1 or Config.exe: Off (4:3), Auto (the
monitor's shape), 16:9, 16:10 or 21:9. It takes effect at the next start. Linux and Android fill
the display by default; Android has the setting too from 1.2.9 (**Widescreen** on the menu's Display page).

**Borders** (from 1.2.9, on by default): when the picture's shape is not the screen's, such as 4:3 on a 16:9 screen, a
border fills the space that would be black. The game makes a `borders` folder where it is installed (Android: in the
game's own files folder); put your own picture there to use it instead: `4x3.png`, `16x9.png`, `16x10.png`,
`21x9.png`, or `border.png` for any shape. `borders/README.txt` has the sizes.

- **3D view:** wider (Hor+), with more at the sides and the same vertical view. The
  projection's aspect is multiplied in the game's own camera code (a hand patch on the
  generated C), and the game itself stays in its 4:3 mode, so nothing is stretched.
- **HUD, menus and text:** kept at 4:3 in the middle of the screen. A geometry shader
  squeezes flat 2D triangles drawn into the 640x480 screen with depth testing off;
  full-width ones (fades, full-screen effects) are left alone.
  With **HUD at screen edges** on, each HUD draw in play is placed as a whole from its
  vertices' position on the 640-wide screen: one in the left third moves out to the left
  edge, one in the right third to the right edge, the rest stay centred.
- Halo 2's own Xbox widescreen mode is not used: it is anamorphic and stretches the HUD.
- **Xbox Live is played at 16:9 at most,** what an Xbox in its widescreen mode shows, so no one
  sees more at the sides than a console player can. A wider picture (21:9) shows its middle 16:9,
  with bars at the sides. It switches when the player picks XBOX LIVE
  in the main menu, and back to the full view with Campaign, Split Screen or System Link.
  An Xbox Live match's traffic also switches it, for games joined from an invite (not in
  the first minute after sign-in, whose traffic to Insignia looks like a match).
- **A System Link game over XLink Kai is played the same way** (see XLink Kai below).
- `RECOMP_VIDEO_WIDESCREEN=0` forces 4:3 everywhere.

## Voice chat

From 1.2.7, on Windows, Linux and Android, for Halo 2's own multiplayer voice. The game sees an
Xbox Communicator in player 1's controller, and your microphone and speakers stand behind it.

- **The microphone is off by default.** Turn it on under **AUDIO** in the settings (**Push to
  talk** or **Always on**), or with **M**. Android asks for the microphone only then.
- **Push to talk:** hold **V**, **White** on a controller, or **TALK** on the touch screen. In a
  team game White talks to your whole team. M and V can be changed under CONTROLS.
- Microphone volume, automatic level and noise reduction are on the same AUDIO page.
- In the lobby everyone hears you; in a match, the players near you do, as on the Xbox.

## Xbox Live (Insignia)

Xbox Live needs the identity of a console you own. On Linux, load it in **Halo 2 Settings**; on Android (from
1.2.8), in the settings under **Online > Xbox Live**. The steps are the same as on Windows: open `config.exe` (Start menu: Halo 2
Recomp Settings), **XBOX LIVE** tab (from 1.1.8; up to 1.1.7 this was the separate Insignia
Setup program). Built from `native/config/identity.c`; the same steps also run without a
window: `config.exe --eeprom FILE --bios FILE --mcpx FILE [--hdd-key HEX | --hddinfo FILE]
[--drive FILE] [--check]`.

1. Choose your console's EEPROM.
2. Choose your console's BIOS image and its MCPX boot ROM. This proves the EEPROM is a
   real console's: only that console's BIOS opens its sealed section. It also makes
   Halo 2's per-title keys.
3. Give the hard-drive key, typed or from `hddinfo.txt`, or let the BIOS fill it in. It
   must be the key sealed in that EEPROM.
4. Save, then recover your account from Insignia (gamertag plus the 16-digit number from
   insignia.live), or load the accounts from a dump of your console's drive (raw image or
   xemu `.qcow2`).

Setup writes `eeprom.bin`, `hddinfo.txt`, `eepromkey.bin` and `titlekeys.bin` to
`data\Identity\` (`SaveData\Identity\` in a development tree). Save and Recover stay locked until steps 1–3 are verified, and
Setup itself has no network code. Nothing is built in, and no key is ever logged. Only
one copy of a console identity may be online at a time: keep the console, xemu and other
copies off.

- **Verified identity only:** the game checks the identity again at start against the
  BIOS key that Setup saved. Without a verified identity its router lets nothing reach
  the internet: no DNS lookups and no packets to Insignia. System Link still works.
- **Account recovery:** it runs through the game's own Xbox Live library. The recovery
  number goes to the game over a pipe and is never written anywhere.
- **Downloadable content:** the in-game content downloader installs the map packs from
  Insignia. On Linux and Android from 1.2.8.
- **30 fps in matches only:** Xbox Live matches run at 30 fps, one frame per simulation
  tick, because 60 fps jitters against the 30 Hz network game. The game is back at 60 fps
  10 seconds after a match ends. Being signed in alone, System Link and the campaign stay
  at 60. `RECOMP_HALO2_LIVE_60=1` keeps 60 fps in matches too.

## System Link co-op (experimental)

Two players can play the campaign together over System Link, each with their own Master Chief,
on Windows PCs. From 1.2.6 also on Linux and Android, in any mix.
Bungie cut network co-op from Halo 2 before release. The game still has the mode it would
have used, a lockstep mode in which both machines run the whole game from shared button
presses, and this project switches it on. (It was in 1.1.3 to 1.1.7, out of 1.1.8 and
1.1.9, and is back from 1.2.0.)

1. Both players: **System Link** in the main menu, on the same network (or Tailscale or XLink Kai).
2. The host creates the game. In **GAME SETUP** they pick co-op (the lobby then says
   **Cooperative**) with a level and difficulty.
3. The other player joins that game, and the host chooses **START GAME**.

It is experimental. If the two games drift apart, the joined PC takes the host's checkpoint
and carries on instead of leaving. Bots play multiplayer only: remove them with **X** on the
Choose Profile screen before a co-op game. To turn co-op off: `data\settings.ini`,
`[network]` `systemlink_coop=0` (Linux and Android: `systemlink_coop=0` in `settings.txt`).

Each co-op session writes its own log, `data\logs\coop-<date>-<time>.log`, on both PCs.
If co-op fails, open an issue with **Report a problem** in `config.exe` and attach the
`coop-*.log` and the game log (`halo2-*.log`) from both players. The repair of two games that
drifted apart uses UDP port 2311 and TCP port 2312.

## Bots in multiplayer

From 1.2.0, computer players can fill a multiplayer game (Slayer and the other game types, on
every map including the Map Pack), local or over System Link.

- On the **Choose Profile** screen press **Y** to add a bot (up to three on one PC, beside
  you) and **X** to remove one. They join the lobby like players and play the match.
- Bots play fair: they know only what a player could, by sight, the motion tracker, sound,
  their own memory of the map and the scoreboard. They do not see through walls.
- They learn as they play and keep it in `data\bot_memory` (one file per map): routes and
  where they get stuck, weapon and vehicle records, power weapon spots and respawn times,
  where people fight and ambush. Every version (Windows, Linux, Android and the servers) comes
  with a starter set learned over many matches on 25 maps. When an update brings a newer one,
  it is added once to what your own bots have learned; nothing of theirs is lost.
- They get harder as you beat them: each bot has a skill level that rises while human players
  out-score it (faster reactions and turns, more strafing and grenades, better aim with
  precision weapons) and eases back when it is far ahead.
- **Difficulty**: **Bot difficulty** in the F1 menu (GAMEPLAY) sets the level for the bots you add
  with Y: Auto (the default, the learning level above), Easy, Normal, Heroic, Legendary (the hardest
  fair level), Mythic (faster reactions and turns than a person) or Mixed (each bot draws one of
  Easy to Mythic). Bots in a match draw their level again at once.
- On anything but Auto the bots **stop learning to fight**: their skill, weapon records, melee and
  team tactics stay as they were until you go back to Auto, and nothing learned is lost. They still
  learn maps and routes. The menus and the server ask before leaving Auto.
- On a server it is `bot_difficulty` in `[server]` (`auto`, `easy` ... `mythic`, `mixed`, or a list
  such as `heroic,legendary,mythic`, from which each bot draws its level at every match start),
  `set bot_difficulty` in its console, or Bot difficulty on its web page.
- `H2_BOT_DIFFICULTY_FILE` names a file (one line, such as `mixed`) through which the game and
  the servers on one PC share the setting: whichever of them changes it, the others take it
  within a second.
- They drive, fly and man turrets, and choose weapons by how they have done with them.
- From 1.2.5 they play as a team and go for the objective: flags, bombs, hills, the ball and territories.
- Names come from `data\bot_names.txt` (one per line) or a built-in list.

Bots are for multiplayer only; remove them before a campaign or co-op game.

## Dedicated server

`h2server.exe` (in the install folder, from 1.2.0) runs a System Link server with no player
at the screen: it hosts a lobby, starts matches when players join, and moves through a
playlist. Players join it from **System Link** like any game, including xemu, Xbox consoles
(with the **Xbox and xemu** System Link setting) and XLink Kai.

- Windows: the **Halo 2 Recomp Server** Start menu shortcut runs it as a tray icon;
  `h2server.exe` in a terminal runs it there (Ctrl+C stops it). It keeps its own data in
  `<install>\server`, never your game's saves or settings.
- Linux: `Halo2-Server-x86_64.AppImage` from the release page (it needs the same disc files);
  Raspberry Pi (3/4/5, 64-bit Raspberry Pi OS): `Halo2-Server-aarch64.AppImage`. Opened on a desktop it
  shows Setup's window. With no desktop (Raspberry Pi OS Lite, SSH), put your disc images beside it and run
  `./Halo2-Server-aarch64.AppImage --install-service` (or `-x86_64`): it installs the server as a service that
  starts with the system and prints the web page's address. **Raspberry Pi with the Waveshare 1.3inch LCD HAT:
  add `--lcd`** (`--install-service --lcd`), or the screen stays off. `--uninstall-service` removes the
  service and keeps the game files; `--purge-service` removes everything. Details:
  [linux-server/service/README.md](halo2-native-tu15/linux-server/service/README.md).
- Docker and Unraid: the image `ghcr.io/dalves408/halo2-server:latest`. Unraid: put
  `halo2-server-unraid.xml` from the release page in
  `/boot/config/plugins/dockerMan/templates-user/`, then **Docker > Add Container**, template
  **halo2-server**, and pick your Halo 2 disc image (and the Map Pack's). Docker: the release's
  `docker-compose.yml`. Both set the game up from your disc images on the first start. Details:
  [linux-server/docker/README.md](halo2-native-tu15/linux-server/docker/README.md).
- Settings are in `server\server.ini` (`data/server.ini` on Linux): `[server]` name,
  `min_players`, `start_delay`, `countdown`, `shuffle`, `bots` (0-3 bots that fill the lobby
  up to `bot_limit` players and leave as people join, also during a match), `min_with_bots`
  (1: bots count for `min_players`) and a `[playlist]` of
  `<n>=<game type> | <map> [| score=N] [| time=M]` lines.
- **More bots** than one copy's four: a second server with `join=1` in `[server]` is a player, not a
  host. It joins the first System Link game listed with its bots (`bots=4`: its own player is one
  too). The two can start in any order: it waits until a game is listed, and waits again when the
  host goes away. Joined players start on red and a host evens out only its own bots, so
  `join_team=blue` (or `red`) puts the joining server's players on that team in team games: a host
  with `bots=3` and `host=spectator`, a joining server with four bots and `join_team=blue`, and one
  person make 4v4.
- **Map vote** (from 1.2.7): after a match the players choose the next map from three cards. `vote` is the
  seconds to vote (0 turns it off) and `vote_from` what is offered; both are on the web page too.
- **Weapons:** `start_weapon`, `second_weapon`, `map_weapons` (the game's own weapon sets, such as No Sniping)
  and `ban_weapons` (Rocket Launcher, Energy Sword) hold for the whole playlist; `start=`, `second=`, `weapons=`
  and `ban=` in a playlist line hold for that map. Where the map would place a banned weapon lies the nearest
  allowed one (`ban_replace`: a weapon's name for always that one, `none` for an empty spot), for every player,
  real consoles too. All of it is on the web page.
- A web page (`[web]` `port`, default 8080) shows the lobby and players, edits the playlist,
  kicks or bans players and restarts the server. With no password set yet, the first visit
  from your own network asks you to create one. A device signs in once and stays signed in.
- The server and a game copy can run on the same PC and play together (from 1.2.2).
- **Community maps:** a server can pass on maps made by the community. Put each map's package in its
  own folder in `community_maps`, beside `server.ini` (`ContentMeta.xbx`, `ContentImage.xbx`, `patch_v3.lvl` and the
  `.map`, package id 00C00000 to 00CFFFFF), with a `community.ini` that names its `title`, `author`
  and `permission` (how the author agreed). Add the map to the playlist and restart the server; no
  new release is needed. From 1.2.7, a player who lacks the selected map downloads it by itself and
  the server waits for them: up to 5 minutes, or 20 seconds when nothing is being downloaded. A
  download carries on when the player leaves the lobby. Both sides need 1.2.7 for this.
  Microsoft's own maps are never passed on: players get those from Insignia or their own discs.

### Raspberry Pi LCD screen (optional)

A Raspberry Pi with the [Waveshare 1.3inch LCD HAT](https://www.waveshare.com/wiki/1.3inch_LCD_HAT)
(240x240, a joystick and three keys) can show the server's status and run it without a
computer (from 1.2.2). It is **off unless you ask for it**: install with
`--install-service --lcd`, or run that line again on an installed server (it turns SPI on and lets
the server use it).

- **Dashboard:** the map and game type, what's next, players, bots and matches played, the
  countdown, and the address of the web page. Joystick up/down shows the scores (or the lobby)
  and the machine: CPU, temperature, memory, disk, uptime, LAN and Tailscale addresses.
- **Menus (KEY1):** a quick map change, the match, the playlist, players and bans, bots, server
  settings, the screen, restart and shutdown. Viewing is open to anyone; every change asks for an
  admin PIN (four joystick directions), set the first time.
- **KEY2** goes back, **KEY3** goes home and locks the admin menus; on the dashboard it turns the
  screen off. Settings: `server.ini` `[lcd]` (`rotate=180` for a HAT mounted upside down,
  `timeout=` seconds before the screen turns off).

<img src="docs/screenshots/lcd-hat.png" alt="The LCD HAT screens: lobby status, scores, the machine, and the menu" width="100%">

The pictures are the server's own drawing code, rendered at twice the HAT's size with sample
lobby data.

## Public online server

From 1.2.3, the game lists **USA West Slayer**, a public dedicated server
on Oracle Cloud (San Jose, California), in **System Link** > Available Games, on Windows, Linux,
Steam Deck and Android. No VPN, no port forwarding and no address to type: choose it and join.

- It runs the Linux dedicated server with every Xbox Map Pack map (11), a Slayer playlist and bots
  that fill empty slots. One System Link game holds up to 16 players.
- **Public server** (F1 > NETWORK, `config.exe` > NETWORK; Linux and Android: the settings menu)
  turns it on or off. It is on by default, and the game only sends to the server while it is on.

## System Link with real Xbox consoles

An Xbox (Halo 2 with title update 1.5) on the same network can play System Link with the game and the
dedicated server: set **System Link** to **Xbox and xemu** (on the server: `consoles=1` under `[server]` in
`server.ini`, or `H2_CONSOLES=1` in Docker). A console only accepts games keyed the way a retail Xbox keys
Halo 2, so this needs a console identity (the XBOX LIVE tab in config.exe), and every recomp player in that
game needs the same setting.

A console speaks System Link as raw network frames, which a normal program cannot send:

- **Windows:** install the free [Npcap](https://npcap.com) once (the default options). Without it the log
  says so and consoles do not see the game.
- **Linux (the AppImage, Steam Deck):** the game copies a small helper, `h2_console_link`, into the install
  folder's `data` and asks for your password once to let it reach the network card. Where no password
  prompt can appear (Steam Deck Game Mode), the log gives the one command to run in a terminal instead:
  `sudo setcap cap_net_raw+ep "<install folder>/data/h2_console_link"` (again after an update that changed it).
- **Linux server:** the service has the right already; in Docker add `cap_add: [NET_RAW]` with host networking.
- **Android:** not possible (no raw network access for apps); xemu still works over its UDP link.

Only System Link traffic (UDP port 3074) is read or sent. The log shows
`consoles on the LAN: on` at the start and `peer ... heard (an Xbox on the LAN)` when a console appears.

## System Link over a VPN

From 1.2.1, System Link works over these VPNs, so friends in different places can play as if on
one network:

- **ZeroTier, LogMeIn Hamachi, Radmin VPN, SoftEther VPN** (virtual networks with broadcast): join
  the same network on every PC and choose **System Link**. The game finds games on every network
  adapter.
- **Tailscale and NetBird** (no broadcast): the game asks Tailscale or NetBird for the other PCs in
  your network by itself, and answers any player who finds it (a dedicated server in Docker too).
- **WireGuard and anything else**: add the other PCs' addresses to `data\settings.ini`,
  `[network]` `peers=` (comma-separated). A server: `server\server.ini` `[server]` `peers=`, or
  the Unraid template's **Peers** field.

**Windows Firewall:** VPN adapters often count as public networks, and Windows' first firewall
prompt only allows the game on private ones. In `config.exe`, **Network** tab, click **ALLOW IN
FIREWALL** (or tick the same option at the end of Setup): Windows asks for admin once, and the game
is then allowed on every network.

## System Link over the internet (XLink Kai)

[XLink Kai](https://www.teamxlink.co.uk/) joins System Link players over the internet. The
game talks to it directly through XLink Kai's emulator connection (DDS), so no network
setup is needed:

1. Install XLink Kai from [teamxlink.co.uk/download](https://www.teamxlink.co.uk/download)
   (its installer adds WinPcap too) and sign in with your XLink Kai account.
2. In XLink Kai, open **Game Arenas** and join the **Halo 2** arena (under Xbox). Everyone
   who wants to play together joins the same arena.
3. Start the game and choose **System Link**. Host or join as on a LAN.

The **XLink Kai** row in F1 (VIDEO) shows **On: connected** while the game is linked to
XLink Kai, and switches it off and on at once; `config.exe` and RecompLauncher have the same
setting (`xlinkkai` under `[network]` in `data\settings.ini`, on by default). It does
nothing while XLink Kai is not running. Friends on the same network who both use XLink Kai
still see each other once.

A game over XLink Kai can have Xbox consoles and xemu in it, so it is played by Xbox Live's
rules: a 16:9 view at most, the game's own field of
view (the FOV setting waits), and no mouse aim (controller or keyboard). They apply while
XLink Kai shows **On: connected** and another XLink Kai player is in your game or lobby,
and lift 10 seconds after that ends.

Tested between two PCs running this recomp. Playing with Xbox consoles or xemu through
XLink Kai is untested: they need the **Xbox and xemu** System Link setting (which needs a
verified console identity) and Halo 2 at title update 1.5, like this recomp.

## Hi-res textures

**For players:** the [Hi-Res Texture Pack 4.1](https://github.com/dalves408/halo2-recomp/releases/tag/textures-4.1)
has the game's textures upscaled 4x, with mipmaps.

- **Install or update:** tick the texture pack task in the game's Setup, or run
  `Halo2-Recomp-HiRes-Textures-4.1-Setup.exe` from that release.
  - Setup downloads the five `texture-0N.bin` parts (4.57 GB), checks each one's size and
    SHA-256 and extracts them into `<game folder>\textures` (7.5 GB). With v4 installed it
    downloads only a 12 MB update.
  - An interrupted download resumes. `.bin` files placed beside the Setup are used instead of
    downloading.
- **From the menus** (from 1.1.8): `config.exe` (GRAPHICS, **DOWNLOAD AND INSTALL**) or the F1
  menu's Hi-res textures row run `halo2_texture_download.exe --install` beside the game: the
  same parts and checks as Setup (each part's size and SHA-256; the unpacked folder against the
  pinned manifest, file count and every file's size), downloaded into `data\Downloads`
  (resumable), unpacked with the LZMA SDK's decoder (`installer/texture_unpack.c`, from Marvel
  vs. Capcom 2's), swapped into `textures`, and the downloads deleted. A running game reads the
  pack as soon as it is in.
- **Loading** (from 1.1.0): pack files are read and their GPU textures made on two loader
  threads, and the game draws its own texture until the hi-res one is ready, so loading
  doesn't stall the game. Particle smoke (`_smoke_` files) is never loaded from a pack: soft
  smoke gains nothing from upscaling, and the upscaled one faded on NVIDIA and Intel GPUs.
- **On or off:** Hi-res textures in the F1 menu (at once, from 1.0.5) or `config.exe` (GRAPHICS,
  at the next start). 1.0.0 has no switch: it loads the folder whenever it is there.
- **Building the release:** `python scripts\build_texture_pack.py --revision <n>` packs a
  folder of DDS files into the `.bin` parts (each under 2 GB, checked by extracting them
  again) and writes their pins to `installer\texture_payload.iss`. `build_installer.py` then
  builds the addon, `installer\halo2_textures.iss`. The parts and the addon go on a
  `textures-<n>` release that is not marked latest, so the game's update check never sees it.
- **Revision 3** is a full rebuild (no update file): each texture's alpha and colour were fitted
  back to the original on a CUDA GPU, so each 4x4 block of the result averages to the
  original texel, with alpha 0 and 255 exact. The game Setup pins the manifests of earlier
  official revisions (`TextureOlderManifests`) to recognise and replace them.

**Making a pack:** put DDS replacements in `halo2-native-tu15\textures\`. Name each one
`<hash16>_<W>x<H>_<anything>.dds`, keeping the extracted texture's name. A file can be
any power-of-two multiple of the original size (2x, 4x and so on), in BC7, BC1–BC5 or
RGBA, with mipmaps. Cube maps are a single DDS cubemap.

- **Extract the originals:** `analysis\textures\tools\extract_textures.py` exports every
  texture in your maps as PNG, already named.
- **Distant objects:** `make_mip_aliases.py` writes `mip_aliases.txt`. Keep it in the pack
  folder so the replacement also shows on distant objects, which the engine draws from a
  smaller mip.
- **Build the pack:** `build_pack.ps1` converts upscaled PNGs to BC7 (needs DirectXTex
  `texconv`).
- **Switches:** `RECOMP_TEX_PACK=<dir>` uses another folder, `RECOMP_TEX_PACK=0` turns the
  pack off, and `RECOMP_TEX_PACK_LOG=1` logs each texture as it loads.

## Multiplayer Map Pack and bonus videos

If you own the **Halo 2 Multiplayer Map Pack** disc (2005), the game can take its maps and
videos from it, like the game disc itself:

- **In Setup:** an optional page after the game disc asks for the Map Pack disc (an image or a
  folder with its files) and whether to copy the bonus videos too (unticked).
- **Later:** `config.exe`, **EXTRAS** page. While the packs or videos are not all installed it
  shows a form (from 1.1.8): the disc (BROWSE, a click on the field, or drop its image on the
  window), **Copy the bonus videos**, **Then re-encode them to H.264**, and **INSTALL** with a
  progress bar.
- **Maps:** the Bonus Map Pack (Containment, Warlock), Killtacular (Sanctuary, Turf) and
  Maptacular (Backwash, Elongation, Gemini, Relic, Terminal), about 430 MB, installed where the
  game's downloaded content goes. Every file is checked against its pinned SHA-256
  (`installer/halo2_mappack.c`, `installer/mappack_manifest.h`). Blastacular was never on a
  disc: it comes from the in-game content download (Xbox Live through Insignia).
- **Videos** (about 2.8 GB): Another Day at the Beach (in English and the Windows display
  language), Halo 2: Killtacular (with the disc's subtitles: press S in the player), the audio
  test (5.1), the Halo 2 announcement trailer and Halo E3 2000. Watch them on the EXTRAS page.
  They are copied exactly as on the disc (MPEG-1 with CRI ADX audio); **RE-ENCODE TO H.264**
  there makes them about a quarter of the size with Windows' own encoders and removes the
  originals.
- **Packs and the console identity:** each pack's `ContentMeta.xbx` is signed for the
  hard-drive key the game runs with. The game signs it again at every start for the current key,
  so packs stay listed when you add or remove a console identity.

## Status

**The campaign is playable from start to finish:** a player completed the whole campaign, every
level from beginning to end, on 1.1.9 (issue #21). One reported hang, a white screen after a
Gravemind cutscene, has not been seen again in testing on 1.2.0; if it happens to you, the
log's `[FREEZE]` report now records it, so please attach the log to issue #21.

Campaign boots and plays at 60 FPS, with smooth motion drawing the frames between the game's
30 Hz updates (heavy open scenes can still drop below 60). Render scale (Native or 1x-5x),
anisotropic filtering and SMAA are available. Third-party pads work through SDL3.

Recent rendering fixes, each on by default with a switch to turn it off:

| Fix | Off switch |
| --- | --- |
| Cinematic depth-of-field split (missing hangar marines, see-through drone) | `RECOMP_GPU_ZCLIP=0` |
| Hard, flickering edges on light and decal passes | `RECOMP_GPU_DECAL_BIAS=0` |
| W-buffer depth stored as on the hardware (patchy fog, depth-correct floors) | `RECOMP_GPU_WBUFFER=0` |
| Depth buffer read as a colour texture (patchy fog), only while that memory is still the depth buffer (the loading screen reuses it) | `RECOMP_GPU_DEPTH_ARGB=0` |
| Perspective-correct colour and fog interpolation | `RECOMP_GPU_AFFINE_COLOR=1` |
| 60 FPS frame target (the frame rate setting; this forces 30) | `RECOMP_HALO2_SINGLE_VBLANK=0` |
| Visibility tests answered when the GPU has them, not by waiting at each one (1.0.6: about 18% faster on integrated graphics) | `RECOMP_GPU_ZPASS=sync` |
| Vertex batches with scattered indices or unaligned layouts repacked for the GPU instead of converted on the CPU (1.0.6) | `RECOMP_GPU_VSH_PACK=0` |
| A render target that changes size each frame is re-laid out on the GPU and copied back later, not waited for (1.0.8) | `RECOMP_GPU_RELAYOUT_ASYNC=0` |
| A draw's vertices and indices sent in one upload (1.0.8) | `RECOMP_GPU_GEOM_ONE_MAP=0` |
| Textures, scissor and clip constants not re-sent when unchanged (1.0.8) | `RECOMP_GPU_BIND_CACHE=0` |
| Smooth motion: in-between frames for the game's 30 Hz updates (1.0.9; also a setting) | `RECOMP_HALO2_INTERP=0` |
| The game thread waits for the GPU's acknowledgement instead of spinning a core (1.1.0: about half its CPU time) | `RECOMP_PFB_FLUSH_WAIT=0` |
| Textures that stopped changing are spot-checked each frame and compared in full every 16-31 frames (1.1.0) | `RECOMP_GPU_TEX_SETTLE=0` |
| Hi-res pack textures loaded on background threads (1.1.0) | `RECOMP_TEX_PACK_ASYNC=0` |
| Textures the game unloads kept on the GPU, up to 256 MB, and reused when they come back (1.1.0) | `RECOMP_GPU_TEX_PARK=0` |
| A clear over the start of a pending relayout copy trims it instead of waiting for the GPU (1.1.0) | `RECOMP_GPU_RELAYOUT_TRIM=0` |
| A full clear to the same colour not written to game memory again (1.1.0) | `RECOMP_GPU_CLEAR_SKIP=0` |

## Licenses

This project is licensed under the GNU General Public License v3.0 (`LICENSE`). You may
copy, change and share it under those terms; changed versions you share must stay under
the GPL v3 with their source available.

Halo 2 is (c) Microsoft/Bungie. This repository contains no game code or assets. The
release programs are built from code translated from the game's executable; they contain
no game assets, and the game files come from your own disc.
The xboxrecomp toolkit keeps its own MIT license (`xboxrecomp-toolkit/LICENSE`, with `LICENSES/` and `NOTICE`
for bundled components). SDL3 is zlib (`halo2-native-tu15/third_party/SDL3-3.4.20/LICENSE.txt`).
The GPU backend's register-combiner shader generator is adapted from MIT-licensed code
(`src/gpu/NOTICE.txt`). SMAA is MIT (`halo2-native-tu15/src/gpu/smaa/LICENSE.txt`).
The sine, cosine and similar functions that must give the same bits on every system are from
CORE-MATH (MIT, `halo2-native-tu15/src/coremath/LICENSE`).
The EXTRAS player decodes MPEG-1 with pl_mpeg by Dominic Szablewski (MIT,
`halo2-native-tu15/native/config/pl_mpeg.h`, with marked changes for CRI Sofdec video).
