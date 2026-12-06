# Backbreaker (Xbox 360) static recompilation

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Exploratory project to statically recompile Backbreaker (2010, NaturalMotion) for native Linux
and Windows using XenonRecomp. Requires a legally owned disc image; no game data is in this repository.

## Playing it
- **With RecompLauncher:** add this repository's link in RecompLauncher. It downloads the installer
  from the [latest release](https://github.com/owmyback/backbreaker-recomp/releases/latest), asks
  for your disc image, builds the game on your machine and adds it to Steam.
- **RecompLauncher still shows the previous release?** It gets the release list from its own
  website, which can take a few minutes to see a new release. It also keeps a copy of that list on
  your PC and can keep using it for over an hour, even after a restart. To make it check again
  (on Linux): quit RecompLauncher completely, delete
  `~/.local/share/com.recomplauncher.app/cache/releases/owmyback__backbreaker-recomp.json` and the
  `.json.tag` file next to it, then start it again. Your install, saves and settings stay.
- **On Linux without RecompLauncher:** double-click the release's
  `Backbreaker-Recompiled-x86_64.AppImage` (made executable). It asks for your disc image, shows the
  build's progress and adds the game to your applications menu and Steam. From a terminal,
  `Backbreaker-Recompiled-x86_64.AppImage install <your disc image>` does the same; the release
  notes have the steps.
- **On Windows:** unzip the release's `Backbreaker-Recompiled-windows-x86_64.zip` and drag your
  disc image onto `Backbreaker-Recompiled.exe`. Its `README.txt` has the steps. Settings are in
  `%LOCALAPPDATA%\backbreaker-recomp\settings.ini` (`resolution_scale=2` sharpens the picture).
- **Achievements:** started from RecompLauncher, the game reports its unlocks to it, for the
  launcher's own toasts, Beaten and Mastered, and leaderboards (Recomp Achievements, in alpha there;
  #178). The game has its own list and "Achievement unlocked" pop-up too, off until you turn them
  on: add `show_achievements=1` to `settings.ini`. F1, or the controller's Guide (PS) button, then
  opens the list over the game, and the same key or button closes it. On a Steam Deck the Steam
  button belongs to Steam and there's no F1 key: in Steam, open the game's controller settings and
  map the back grip R4 to the keyboard key F1 (#145). Either way it is all 29 of the game's
  achievements (1000 G), the three online ones too: win an online Exhibition game, win 20 of them,
  and take a custom team online ("Playing online" below). Unlocks are recorded whether anything
  shows them or not.
- **Naming a custom team (My Teams):** the game asks for the console's on-screen keyboard, and a
  panel with the text and a grid of keys opens over the game. Type on a keyboard and press Enter, or
  use the controller: d-pad and A pick the keys, X deletes, Y is a space, Start confirms, B cancels.
- **Mods:** plays, the AI's audibles, minigames and menus can be changed; see `docs/modding.md`.
- **Title Update #2:** a patch the game got on Xbox Live, from your own copy of its package; see `docs/title-update.md`.

## Playing online

Two players can play an Exhibition match over the internet, by friend code or by Quick Match,
which pairs strangers. https://play.owmybackbreaker.com/ shows who is hosting a public match right
now.

**What you need:** the game with Title Update #2 (`docs/title-update.md`): online play is built on
the update. Both players need the same disc release and the same update, on Linux or Windows in any
mix, and nothing in the mods folder (a game with mods stays offline). A controller plays the game;
the keyboard has shortcuts for the online panels. There are no ports to open on your router: both
games connect to the project's server, which passes the match between them, so neither player
learns the other's address.

**Turn it on**, either way (it is off until you do):
- **RecompLauncher:** Backbreaker's settings, Online, set **Online Play** to On.
- **`settings.ini`:** add `online=1` (on Linux in `~/.config/backbreaker-recomp/`, on Windows in
  `%LOCALAPPDATA%\backbreaker-recomp\`).

While it's on, each start connects to the project's server: `docs/privacy.md` says what that
server learns, what it keeps and for how long. The first time, the game asks CHOOSE YOUR ONLINE
NAME, up to 15 characters.

**Play a friend:** the host picks Xbox LIVE > Exhibition > Player Match > Create Match, with
Availability set to Private, then shows the friend code in the lobby (below). It appears at the top
of the screen for twelve seconds, like `K7M-2QX`, and is copied to the clipboard: send it to your
friend. Your friend opens the code panel at the main menu and types it; the dash and upper or lower
case don't matter. A notice says whether the match was found, or why not.

**Play a stranger:** Xbox LIVE > Exhibition > Player Match > Quick Match joins an open public
match, or hosts one and waits for a player when there is none; Custom Match lists them all to
pick from, the same list as https://play.owmybackbreaker.com/. A new installation plays strangers
once it has solved a puzzle, about a minute of one core in the background after its first online
start; friend codes work at once. A game too old for the server stays offline, and its log says
`takes only a newer game than this one`: update it.

| What | Xbox controller, Steam Deck | PlayStation controller | Keyboard |
|---|---|---|---|
| Show your friend code (host, in the match lobby) | X (Invite Friends) | Square (Invite Friends) | none: use the controller |
| Enter a friend code (at the menus) | hold View, press Y | hold Share or Create, press Triangle | F2 |
| Change your online name (at the menus, not in a lobby) | hold View, press X | hold Share or Create, press Square | F3 |
| Report the last player you played (at the menus) | hold View, press B | hold Share or Create, press Circle | F4 |
| Report a player after a whole match | Feedback, on the screen after it | Feedback, on the screen after it | none: use the controller |

Hold View (or Share or Create) first, then press the other button. In the panel that opens for a
code, a name or a report:

| In the panel | Xbox controller, Steam Deck | PlayStation controller | Keyboard |
|---|---|---|---|
| Type | D-pad or left stick to a key, A | D-pad or left stick to a key, Cross | type |
| Delete | X | Square | Backspace |
| Space | Y | Triangle | Space |
| Capitals or small letters | click the left stick | L3 | Shift |
| Done | Start | Options | Enter |
| Cancel | B or View | Circle, or Share or Create | Esc |

**Achievements:** a win in an online Exhibition gives Head to Head and counts toward Online, On
form (20 wins; the game keeps the count in its save), and taking a custom team online gives Create
and Dominate.

A moderator reads every report; no report bans anyone by itself. **If the game crashes in an
online match**, its next start asks whether to send a short report about it. Most crashes are the
game's own bugs, and nothing is sent unless you say yes.

**Not connecting?** The log (`logs/backbreaker.log`, beside your saves) says `[online] connected
to the session service` near the top when it works, and a line with `no online play` says why when
it doesn't. Include that log with a bug report.

## Start here
- `docs/ROADMAP.md` - phases, current status, what each phase did and what is next
- `docs/runtime.md` - building and running the runtime, its layout and debugging aids
- `docs/modding.md` - changing plays, the AI's audibles, minigames and menus, and sharing it as changes
- `docs/title-update.md` - Title Update #2: playing with it (the installer's `title-update`), what it changes, and building it from a checkout
- `docs/testing.md` - the tests that need no game files, and the command for each
- `docs/feasibility.md` - the original analysis and recompiler notes
- `CONTRIBUTING.md` - rules (no game files, ever), workflow and testing for contributors

## Layout
- `tools/`        - our own helper scripts (disc extraction, XEX decryption, switch tables, function bounds, the game's archive)
- `scripts/`      - contributor setup (`setup.sh`: your image to a build in one step)
- `config/`       - XenonRecomp configuration and generated switch tables
- `patches/`      - our changes to XenonRecomp
- `runtime/`      - the host runtime (kernel, GPU, audio, input)
- `tests/`        - tests that need no game files (`docs/testing.md`)
- `game/`         - extracted/decrypted game files (gitignored, copyrighted)
- `ppc/`          - recompiled C++ output (gitignored, derived from game code)
- `third_party/`  - upstream clones such as XenonRecomp (gitignored)
- `docs/`         - roadmap, notes and analysis results

## Game files
You need an ISO image made from your own retail Backbreaker (Xbox 360) disc. No game files are
included or provided here. Below, `<iso>` is the path to your image.

## One-step setup
    scripts/setup.sh "<iso>"      # then: ./build/backbreaker --timeout 30

`scripts/setup.sh` runs the steps documented below in order - prerequisite checks, extraction,
decryption, the XenonRecomp clone + patch + build, the recompile, the import glue, the CMake
build and the game-free tests. A step whose output already exists is skipped, so re-running it
is cheap and safe; `--force` redoes everything, `--jobs N` limits the compile jobs and
`--regenerate` re-derives `config/backbreaker_switch_tables.toml` and the leaf-function block of
`config/backbreaker.toml` from your image (two recompile passes, see "Recompile"). The image path
goes only into the two extraction commands: it is never printed, written to a file or committed.

## Steam Deck and other distributions
    scripts/setup.sh --portable "<iso>"

builds, in a container, a version that runs on SteamOS (Steam Deck), Debian 12+, Ubuntu 22.04+,
Fedora, Arch and other current distributions (#134). The machine you build on needs only podman or
docker and git, whatever its distribution; the first run builds the container (about 15 minutes),
later runs rebuild only what changed. It produces:
- `dist/Backbreaker-x86_64.AppImage` (about 1 GB): one file, ready to run.
- `dist/backbreaker-linux-x86_64/`: the same as a folder, started with `./backbreaker`, and
  `dist/backbreaker-linux-x86_64.tar.gz` of it, for systems without FUSE.

**Both hold your game** - code recompiled from your disc, and the disc's files. They are for your
own machines: never upload or share them. Anyone else makes their own from their own disc with the
same command.

Where they keep things: settings in `~/.config/backbreaker-recomp/settings.ini`; saves,
achievements, screenshots, the mods folder and the logs of the last three runs (`logs/`) in
`~/.local/share/backbreaker-recomp/`. On the machine
you build on, `--portable` copies the checkout's settings and saves there once. Needs on the
target: an x86-64 CPU with AVX2 (2013 or newer; the game says so if not), a Vulkan 1.3 driver
(Mesa or NVIDIA) and glibc 2.35+.

On a desktop, put the AppImage in `~/Applications` and give it a menu entry (it carries one, with
the game's own icon). On a Steam Deck:
1. Copy the AppImage over (USB stick, network share, or `scp`), in Desktop Mode.
2. Make it executable: right-click > Properties > Permissions, or `chmod +x`.
3. Steam (desktop) > Games > Add a Non-Steam Game to My Library > the AppImage. It is then in your
   library in Gaming Mode; the controls work through Steam Input.
4. Start with `fps=30` and `resolution_scale=1` in `~/.config/backbreaker-recomp/settings.ini`; the
   Deck's GPU is far smaller than a desktop's.
5. For the game's own achievements list (`show_achievements=1` in `settings.ini` turns it on), open
   the game's controller settings in Steam and map the back grip **R4** to the keyboard key **F1**. Steam keeps the Steam (Guide) button for its own menu, and the
   Deck has no F1 key, so the list has no other way to open there (#145). R4 then opens and
   closes it, and the d-pad moves through it.

After changing the code, run `scripts/setup.sh --portable` again: it recompiles only what changed
and repacks the AppImage (about a minute and a half for a change to the runtime).

If the game plays slowly at times (#146), add `show_fps=1` to `settings.ini`. The top-left corner
then shows the game's own frames a second, its speed (below 100% it runs in slow motion) and its
longest frame. Steam's performance overlay can't show this: it counts the window's redraws, which
stay at 30 while the game slows down. Every run also leaves its log in
`~/.local/share/backbreaker-recomp/logs/backbreaker.log`; the two runs before it are `.1.log` and
`.2.log`. Copy it to a PC and run `tools/fps_report.py` on it. For a report about slow play, add
`timing_reports=1` to `settings.ini` as well and play part of a match: the log then says where each
second's time went, on the CPU and on the graphics card (#185).

## Reproduce extraction
    mkdir -p game/extracted game/disc
    python3 -I tools/xdvdfs.py "<iso>" game/extracted default.xex > docs/disc-listing.txt
    python3 -I tools/xex_decrypt.py game/extracted/default.xex game/extracted/default.pe
    python3 -I tools/xdvdfs.py "<iso>" game/disc --all     # full disc, used by the runtime

## XenonRecomp setup
    git clone --recursive https://github.com/hedge-dev/XenonRecomp.git third_party/XenonRecomp
    git -C third_party/XenonRecomp checkout ddd128b
    git -C third_party/XenonRecomp submodule update --init --recursive   # submodules as of ddd128b
    git -C third_party/XenonRecomp apply ../../patches/xenonrecomp-backbreaker-instructions.patch
    cmake -S third_party/XenonRecomp -B third_party/XenonRecomp/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
    ninja -C third_party/XenonRecomp/build

## Recompile
    python3 -I tools/find_switch_tables.py game/extracted/default.pe config/backbreaker_switch_tables.toml
    # function_bounds.py adds leaf-function switch bounds, pointer-only and branch-only functions;
    # pass the ppc_func_mapping.cpp of a previous run so the analyzer's own functions are not duplicated
    python3 -I tools/function_bounds.py game/extracted/default.pe config/backbreaker_switch_tables.toml config/backbreaker.toml ppc/ppc_func_mapping.cpp
    mkdir -p ppc && third_party/XenonRecomp/build/XenonRecomp/XenonRecomp config/backbreaker.toml third_party/XenonRecomp/XenonUtils/ppc_context.h

## Build and run the runtime
See `docs/runtime.md` (import glue generation, CMake/Ninja build, `./build/backbreaker --timeout N`).

## Play the newest build
Once `build/` exists, updating is two commands from the repo root:

    git pull
    cmake --build build -j 8

If the pull changed `config/` or `patches/`, the recompiled code under `ppc/` no longer matches.
`git diff --stat ORIG_HEAD HEAD -- config patches` right after the pull says whether it did. Then
run `scripts/setup.sh` (no image path needed once `game/` exists) instead of the `cmake` line: it
re-applies a changed patch to XenonRecomp and rebuilds it, recompiles `ppc/` whenever it is older
than XenonRecomp or the config, and builds. The other steps see their output and skip.

Run it from the repo root too - the game files are found by paths relative to it (`game/disc`,
`game/extracted`):

    ./build/backbreaker                          # windowed, at the game's own 1280x720
    ./build/backbreaker --resolution-scale 2     # 3D at 2560x1440 - sharper, costs frame rate
    ./build/backbreaker --anisotropy 1           # the game's own texture filtering (the default is 16)

To keep a resolution scale without typing the flag, add a line to `game/settings.ini` (create
the file if it isn't there yet; the window writes the rest when it closes):

    resolution_scale=2

`--resolution-scale` still overrides it for one run, and headless runs ignore it.

Matches render at 1280x720 instead of the game's 1152x640 stretched to 1280x720, which keeps the
ball and the grass sharp. `native_720p=0` in `game/settings.ini` (or `--native-720p 0` for one run)
gives the game's own size back.

The game runs at 60 frames a second, twice the console's 30. For the console's rate, add `fps=30`
to `game/settings.ini` the same way, or pass `--fps 30` for one run (`--fps 60` likewise).
Headless runs use 30 unless given `--fps`. What 60 changes in the game, and how:
`docs/runtime.md`, "Frame rate" ([issue #89](https://github.com/owmyback/backbreaker-recomp/issues/89)).

Files in `game/mods/` replace the disc's files at the same path, without a rebuild: for example
`game/mods/media/Movies/Xbox360/505.wmv` replaces the 505 logo movie, and
`game/mods/media/PlayDatabase/Offense/Dagger.pd` replaces that play inside the game's archive
(`tools/pkd.py extract --mods` copies it out to edit). The log names each replaced file. Editing
and sharing mods: `docs/modding.md`; where an installed build keeps its files: `docs/runtime.md`,
"Where files live".

The game opens with two logo movies (505 Games, NaturalMotion; about 21 s). `skip_intro=1` in
`game/settings.ini` (or `--skip-intro 1` for one run) leaves them out; headless runs skip them unless
given `--skip-intro 0`. The attract movie (after about two minutes on the title screen) and the
trailers in Locker Room > Bonus > Media > Videos always play.

Textures get 16x anisotropic filtering, which keeps the field sharp toward the horizon (the game
asks for it on only a few textures). `anisotropy=N` in `game/settings.ini` (1-16; 1 is the game's
own) or `--anisotropy N` for one run changes it; headless runs use 1 unless given the flag.

`show_achievements=1` in `game/settings.ini` (or `--show-achievements 1` for one run) turns on the
game's own achievements list (F1) and unlock pop-up. They are off otherwise: RecompLauncher shows
achievements for players who start the game from it (#178; `docs/runtime.md`, "Achievements").

`show_fps=1` in `game/settings.ini` (or `--show-fps 1` for one run) shows the game's own frames a
second, its speed and its longest frame in the top-left corner of the window (#146). Speed is game
time over real time: the game counts a frame as at most 1/30 s, so a long frame slows it down even
when the frame count looks fine (`docs/runtime.md`, "Frame rate").

Both flags only change 3D scenes (`--resolution-scale` goes to 4, `--anisotropy` to 16); what each
does to the picture - and what it leaves alone, like the 1280x720 attract movie and UI textures -
is in `docs/runtime.md`. On a Radeon RX 9070 XT neither costs measurable frame rate: headless over
the Exhibition route, scale 1, scale 2 with `--anisotropy 16` and 4K (scale 3) with
`--anisotropy 16` all hold the console's 30 fps, within 0.4% of each other in frames rendered
([issue #82](https://github.com/owmyback/backbreaker-recomp/issues/82)). A weaker GPU will show a
difference sooner: the runtime prints an `[gpu] N fps` line once a second, so try the flag and
watch that number.

In the window:
- **F12** - save the picture you see as `screenshots/<date-time>.png`
- **F10** - GPU frame capture (draws, shaders, render targets) of the next frame to `captures/frame_N/`
- **F11** or **Alt+Enter** - borderless fullscreen; window size, position and fullscreen state are
  remembered in `game/settings.ini`, next to the `resolution_scale`, `native_720p`, `fps`, `anisotropy`, `skip_intro`, `show_achievements` and `show_fps` above

Everything else - headless runs, screenshots by frame number or by second, scripted input,
controllers, the renderer's debug aids - is in [`docs/runtime.md`](docs/runtime.md).

To report a bug: open an issue here with what you expected, what you got, and the F12 screenshot;
for anything that looks wrong on screen, also attach the F10 capture taken at that moment (its
`summary.txt` and `draws.txt` are what make a rendering bug fixable). Both folders are gitignored:
attach the files to the issue, never commit them.

## Licence
This project's code is free software: you can redistribute it and modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, version 3 or (at your
option) any later version ([`LICENSE`](LICENSE)). It comes with no warranty. Files derived from
Xenia keep its BSD 3-Clause licence ([`docs/licenses/xenia-LICENSE.txt`](docs/licenses/xenia-LICENSE.txt)).
The installer's AppImage also holds open-source tools and libraries under their own licences:
`NOTICES.txt`, attached to each release, lists them and where their source is. The source of the
GPL and LGPL ones no distribution keeps (XenonRecomp, the FFmpeg fork, the AppImage runtime's
libfuse) is attached too, as `third-party-sources.tar.xz`.

The licence covers this project's own code, never the game. Backbreaker and everything on its disc
belong to their owners. This project isn't affiliated with or endorsed by them, includes none of
the game, and needs your own copy of it.
