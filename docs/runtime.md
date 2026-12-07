# Runtime

`build/backbreaker` runs the recompiled game on the host.

## Build and run
The one step (`scripts/setup.sh "<iso>"` from the repo root, see README) does everything below;
the commands are still listed individually because they are also useful on their own.

    python3 -I tools/xdvdfs.py "<iso>" game/disc --all        # once: extract the disc
    python3 -I tools/gen_imports.py game/extracted/default.xex game/extracted/default.pe \
        third_party/XenonRecomp/XenonUtils/xbox/xboxkrnl_table.inc \
        third_party/XenonRecomp/XenonUtils/xbox/xam_table.inc runtime/generated/imports.cpp
    cmake -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
    ninja -C build
    ./build/backbreaker --timeout 15     # run from the repo root

By default a window opens (SDL3 + Vulkan) showing what the game renders; its title shows the
revision it was built from, the game's frame rate and the display rate. Press **F12** in that window to save the picture you see as
`screenshots/<date-time>.png` (`_2`, `_3` ... for repeats within one second): the presenter copies
the swapchain image it has just drawn and a helper thread writes the PNG, so no guest thread is
involved and presentation does not stop. That read-back needs the swapchain image to be usable as a
copy source, which is something the surface decides: where it will not allow it, the presenter says
so once and F12 does nothing. `--headless` runs without a window (the renderer still
runs if a Vulkan GPU is available, for screenshots). F11 or Alt+Enter toggles borderless
fullscreen; window size, position and fullscreen state are remembered in `game/settings.ini`
(written on toggle and on close - `game/` is gitignored), and `--fullscreen` starts fullscreen
whatever that file says. Build dependencies: Vulkan headers/loader, SDL3 and shaderc (Fedora:
`libshaderc-devel`) development packages. Set `BB_VK_VALIDATION=1` to
enable the Vulkan validation layer (needs it installed; Fedora: `vulkan-validation-layers`).

Every build stamps in where it came from. `cmake/git_version.cmake` asks git for the short
revision, the branch and whether the tree had uncommitted edits, and writes them to
`build/generated/build_version.h` (`runtime/build_id.cpp` is the only file that reads it). That
string is printed by `--version` (which exits before any game file is opened), is the first line of
every run's log, is the second word of the window title, and heads every
`captures/frame_N/summary.txt`, so a log, a screenshot of the window and a capture folder all trace
back to one checkout. The stamp is redone on every build, so it follows `HEAD`, the branch or a new
edit straight away; a source tarball, or a machine without git, says `unknown` rather than failing
the build.

### Runtime kit (#138)
The build has two halves. The **runtime** (`backbreaker_runtime`, everything in `runtime/` except
the import glue) is a static library that needs no game files: it is compiled against
`runtime/sdk/ppc_config.h`, its own copy of the executable's four layout values, and configure stops
if `ppc/ppc_config.h` says something else. The **game** is `ppc/` plus the import glue
(`runtime/generated/imports.cpp`), both made from the player's executable, linked with the whole
runtime library: the runtime replaces recompiled functions with strong definitions of the same
name (`play_lock.cpp`, `fixed_seed.cpp`, `thread_times.cpp` ...), and from an ordinary archive the
linker would keep ppc/'s weak versions instead (8 of the 14 hooks were dropped when tried that way).

    cmake -B build-rt -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DBB_RUNTIME_ONLY=ON
    ninja -C build-rt                                                   # no ppc/, no game/ needed
    cmake --install build-rt --component runtime --prefix <kit>         # the runtime kit
    packaging/installer/link_game.sh --kit <kit> --ppc ppc --imports runtime/generated/imports.cpp \
        --out <dir>/backbreaker                                         # the game, from the kit

The kit holds `lib/libbackbreaker_runtime.a` (plus SDL3 and shaderc in a `BB_PORTABLE` build, and the
XMA decoder's FFmpeg libraries), the headers `ppc/` and the import glue are compiled with, and
`share/backbreaker-runtime/`: `version.txt` (the line `--version` prints), the runtime's
`ppc_config.h`, and `ppc-compile.args`, `imports-compile.args` and `game-link.args`, every
argument CMake uses, one per line (`@KIT@`, `@PPC@`, `@GAME@` are filled in by the linker step).
`link_game.sh` compiles only the `ppc/` files whose objects are missing or older than their source,
and all of them when the kit's compile arguments or headers change; after a runtime update it
relinks in about a second. It is the prototype of the installer's build step (#138); the kit holds
no game content.

### Installer tools (#138)
`backbreaker-installer` (`installer/`) takes a player from their own disc image to a built game
with nothing from the host but glibc, a Vulkan driver and the kernel: no Python, OpenSSL or compiler.

    ./Backbreaker-Recompiled-x86_64.AppImage install <image> [--prefix <dir>] [--jobs <n>] [--progress]
    ./Backbreaker-Recompiled-x86_64.AppImage play [--prefix <dir>] [-- <game options>]
    ./Backbreaker-Recompiled-x86_64.AppImage rebuild [--prefix <dir>]
    ./Backbreaker-Recompiled-x86_64.AppImage add-to-steam [--prefix <dir>]
    ./Backbreaker-Recompiled-x86_64.AppImage

The program inside is `backbreaker-installer`, but nothing puts it on the PATH: it runs as the
AppImage, and its messages name the AppImage's own path (`$APPIMAGE`). With no command it plays,
once the game is installed in the default folder, and before that prints its help in a terminal.

**A double-click with nothing installed** (a file manager, or a Steam shortcut to the AppImage: no
terminal on stdin or stderr) asks for the disc image and installs it in windows of the desktop's
own dialog program (`installer/desktop.h`): zenity, which GNOME and a Steam Deck have, else kdialog
(KDE's, driven over D-Bus with `dbus-send` for its progress window). A question first, then the
file chooser (starting in the AppImage's folder), a progress window with the install's steps, and
how it went. The menu entry and the Steam shortcut are added as from a terminal; while Steam is
running, the last window has an Add to Steam button for once it is closed. What a terminal would
have shown goes to `~/.local/share/backbreaker-recomp/logs/installer.log` (`$XDG_DATA_HOME`), which
the window names when the install fails. With neither program, a notification (`notify-send`) gives
the `install` command; with no display at all, it prints its help as before. Tested 2026-12-05 with
the real zenity 4.2.2 (on a headless gamescope) and kdialog 26.08.3 (offscreen, on a private
D-Bus), stand-ins answering for the player, installing from an image packed from the disc's
files; not yet on a Steam Deck.

`install` from a terminal also adds Backbreaker to the applications menu:
`~/.local/share/applications/backbreaker-recomp.desktop` (`$XDG_DATA_HOME`, `installer/menu_entry.h`),
which starts `<prefix>/bin/backbreaker` with the title's icon, `<prefix>/game/icon.png`. The icon is
made from the player's own executable (the `icon` command's, `tools/title_icon.py`'s), by `install`
or, for an older install, by `play`. `--no-menu-entry` leaves the entry out, and `--progress` (a
launcher's install) never puts one in the menu, since the launcher has its own entry for the game. `TryExec` hides
the entry once the game's folder is gone; deleting the `.desktop` file removes it.

**The window's name and icon with a launcher:** a launcher's install (`--progress`), and `play`
started by RecompLauncher (it sets `RECOMPLAUNCHER_MODE`), write the same file hidden
(`NoDisplay=true`): not in the menu, but KDE Plasma and GNOME take a window's name and icon from the
entry its app id names, `backbreaker-recomp`. Without one, the game started from RecompLauncher had
no Backbreaker icon in Plasma 6.8's taskbar on Wayland (2026-11-19), although its window had the
icon set (`[video] window icon` in the log). The hidden entry never goes in place of an entry for a
game that's still there (a terminal install's, or another launcher install's), nor of one without
`TryExec`, which this installer didn't write; it replaces one whose game is gone.

**Add to Steam** (#160): `install` from a terminal, and `add-to-steam` on its own, add Backbreaker
to Steam as a non-Steam game, for every Steam account on the machine, in
`userdata/<account>/config/shortcuts.vdf` (`installer/steam_shortcut.h`). The entry starts
`<prefix>/bin/backbreaker`, in quotes, with no launch options and the title's icon,
`<prefix>/game/icon.png`. Steam is found at `~/.steam/steam` and the other folders its launcher script
uses, and Flathub's Steam at `~/.var/app/com.valvesoftware.Steam/.local/share/Steam`. On a Steam
Deck (2026-11-18), after a fresh `install` with Steam closed, Gaming Mode's library had the one
entry, with its icon, and it started the game. Details:
- **Steam has to be closed:** it reads the file when it starts and writes its own list back when it
  closes. While a process named `steam` of the player's is running, nothing is written: `install`
  says so and names the `add-to-steam` command to run once Steam is closed, and `add-to-steam`
  itself stops with exit code 1. In a Steam Deck's Gaming Mode, Steam is always running, so this is
  done from Desktop Mode.
- **No duplicates:** an entry that already starts the same program is updated, and so is one named
  Backbreaker, in any case, that starts something else (the portable AppImage, say). The entry keeps
  its `appid`, which Steam keys the game's playtime, controller settings and library artwork by. It
  also keeps its other keys and, when it already started this program, the player's launch options.
  Run again with nothing to change, it writes nothing.
- **A new entry** has the keys, order and defaults of Steam's own "Add a Non-Steam Game", and
  `crc32(Exe + AppName) | 0x80000000` as its `appid`, as Steam ROM Manager and RecompLauncher give
  it. Steam stores the id in the entry and uses it as stored. An entry it adds itself gets an id
  of its own: on the maintainer's PC (Steam client 1792618285, October 2026), neither shortcut's
  id was that checksum.
- **A file it can't read**, a value type it doesn't know or a file cut short, is left as it is, and
  so is a path with `"`, `` ` ``, `$` or `\` in it. The file as it was before the first change is
  kept beside it as `shortcuts.vdf.before-backbreaker`.
- **Flathub's Steam** can only start a program its sandbox can see. When it gets the shortcut, the
  installer prints the line that lets it read the game's folder:
  `flatpak override --user --filesystem=<prefix>:ro com.valvesoftware.Steam`. Started there, the
  game should keep its player files in that sandbox's own folders
  (`~/.var/app/com.valvesoftware.Steam/data/backbreaker-recomp`, Flatpak's `$XDG_DATA_HOME`). Not
  tried with Flathub's Steam yet: only the files it writes, under a temporary HOME.
- **Leaving it out:** `--no-steam` leaves the shortcut out, and `--progress` never adds one, since
  RecompLauncher has its own Add to Steam and the game would be there twice. Removing the game in
  Steam removes the shortcut. Library artwork (cover, banner, logo) is left empty (decided
  2026-11-18, #160): nothing from the game can ship, and the title's icon is too small for a cover.

`install` checks the image (below), copies the game's files, runs XenonRecomp, compiles `ppc/` and
links the game, into `~/.local/share/backbreaker-recomp/install` by default (`$XDG_DATA_HOME`; the
player's saves and settings stay where the installed layout puts them, "Where files live"). That
folder has the checkout's layout, which XenonRecomp's config expects: `config/`, `game/disc`,
`game/extracted`, `ppc/` (only its headers once compiled: XenonRecomp makes the sources again in
seconds), `obj/` and `bin/backbreaker`. `play` builds whatever changed and starts the game with
`--data-dir <prefix>/game`: a new runtime kit relinks in about a second, and `ppc/` is compiled again
only when XenonRecomp's source, the config, the kit's compile arguments or the executable changed
(`obj/build.stamp`). XenonRecomp counts by `xenonrecomp/SOURCE`, its commit and the patch's SHA-256,
not by the program's bytes: a newer build container's clang makes a different program from the same
source, and it translates the same way. `ppc-inputs` prints the bundle's part of that as one hash
(Releases, below). Parallel compiles: the CPU threads, or fewer when free memory is short (1 GB a
job; the biggest file peaks at about 720 MB). `ppc/` is compiled with the kit's arguments plus
`-g0`: crash backtraces use the exported symbol names, not debug info, and without it the biggest
file takes 11 s instead of 13 s. The optimisation level stays the kit's `-O2`: `-O1` compiles `ppc/` with
23% less CPU but makes the game's threads need 28-40% more (ROADMAP, phase 10). A second installer
started on the same folder while one is working
stops with a message (`<prefix>/.lock`).

**From Steam by hand**: without `add-to-steam`, in "Add a Non-Steam Game", pick Backbreaker from the
list (the menu entry, with its icon), or browse to `<prefix>/bin/backbreaker` (by default
`~/.local/share/backbreaker-recomp/install/bin/backbreaker`) or the AppImage, with no launch options;
a shortcut made by browsing has no icon until one is picked in its properties
(`<prefix>/game/icon.png`). The game finds its files from its own path, `<prefix>/game` beside its
`bin/` once `game/.complete` is there ("Where files live"), so the folder Steam starts it in doesn't
matter. The AppImage also relinks after a runtime update; `bin/backbreaker` keeps the runtime it was
linked with until `play` runs. On the maintainer's Steam Deck (2026-11-18), after `install` in a
terminal, Steam's list had Backbreaker without browsing, its library entry shows the icon beside the
name, and it started. Steam's library artwork (the cover and banner) stays empty either way: Steam
takes it only from files named after the shortcut's id (ROADMAP, phase 10, part 5).

Everything it builds with comes from its bundle, `build-installer/AppDir/usr/lib/backbreaker-installer`
(`installer/build.h` has the layout), made in the portable build container by
`packaging/installer/build_installer.sh`: the runtime kit (`BB_PORTABLE`), XenonRecomp with
`patches/`, `config/`, clang and lld 23 with the libraries they load, and a sysroot of Ubuntu 22.04's
glibc, libstdc++ and Vulkan loader packages, so the game it builds needs glibc 2.35, as the portable
build does. `MANIFEST.txt` lists every package and version in it, and `NOTICES.txt`
(`packaging/installer/notices.sh`) every third-party part's licence and source: the Debian copyright
files of the Ubuntu and apt.llvm.org packages, the licences of what the container builds from source
(`/usr/local/share/licenses`), XenonRecomp's and FFmpeg's from their checkouts, and the AppImage
runtime's from `packaging/installer/licenses/`. The bundle is about 420 MB, and the
AppImage, `build-installer/Backbreaker-Recompiled-x86_64.AppImage`, about 110 MB; it holds no game
content. `packaging/portable/test_distros.sh --installer <AppImage> --image <your image>` installs and
runs the game with it in each distribution's container, none of which has a compiler.

**RecompLauncher** (#138, part 4) is the front end players will use: it takes their disc image,
runs the installer, shows the settings and starts the game. `recomplauncher.json`, at the repo's
root, tells it how: recomplauncher.com reads it there (its "Check my repo" step doesn't open an
AppImage), and `build_installer.sh` puts a copy at the AppImage's root, where the launcher reads it
(its `docs/DEVELOPERS.md`, "Where the file goes"):
- `game`: an `.iso` holding `default.xex` (`"xdvdfs"`), with the USA/Europe dump's size and CRC32
  for its "verified" badge.
- `prepare`: `install {game} --prefix {install}/build --progress`, so the built game lives in the
  launcher's own folder for the game and goes when the player removes it there; done when
  `bin/backbreaker` and `game/.complete` exist. Its `version` makes players who set up already build
  again; a new runtime only needs `play`'s relink, so it changes only when the install itself does.
- `start`: `play --prefix {install}/build --`, with the player's launch options after the `--`. In
  Big Picture mode (`RECOMPLAUNCHER_MODE=bigpicture`) `play` adds `--fullscreen`.
- `config` and `settings`: `{config}/backbreaker-recomp/settings.ini` (resolution, frame rate,
  window, texture filtering, intro logos, the frame-rate counter; native 720p under Advanced),
  edited line by line, so the keys the game writes itself (window size and position) stay.
- `saves`, `folders` and `actions`: saves, achievements and settings for its backups; Open Mods
  Folder and Open Screenshots; the log folder for crash reports. `exit_codes` explain `play`'s 7 and 8.

**Releases** (`.github/workflows/release.yml`, #160): a `v*` tag pushed, or the workflow run by hand
(Actions, Release, Run workflow, with the tag to make), builds the AppImage in the build container
(cached between runs) and attaches it, `MANIFEST.txt`, `NOTICES.txt` and `third-party-sources.tar.xz`
to a **draft** release, with `packaging/installer/release_notes.md` as its text. The maintainer
looks the draft over and publishes it on GitHub. Run again for the same tag, it replaces a draft's
files; a published release is left alone. Before the draft:
- **The AppImage is checked:** it starts (unpacked, since a runner has no FUSE), its manifest names
  `Backbreaker-Recompiled-x86_64.AppImage`, the name RecompLauncher looks for, and it holds no disc
  image, executable, translated code or title image.
- **The sources archive** (`packaging/installer/sources.sh`): the source of the GPL and LGPL parts
  that no distribution keeps, so it comes from the same place as the AppImage: XenonRecomp at its
  pin with its submodules (binutils' disassembler, libmspack) and our patch, the FFmpeg fork at its
  pin, and the libfuse release and patch the AppImage runtime is built with (checked against their
  SHA-256). About 19 MB, and the same bytes from the same inputs. glibc's and GCC's come from
  Ubuntu's source packages on Launchpad, which `NOTICES.txt` links at their versions.
- **`prepare.version`:** RecompLauncher reruns `prepare` only when it changes, and its start step
  runs `play`, which would recompile `ppc/` for minutes with nothing on screen. So when the
  `ppc inputs` line of `MANIFEST.txt` differs from the last published release's and
  `prepare.version` doesn't, the run stops and says to raise it in `recomplauncher.json`.

A pull request that changes `packaging/`, the decoder's build or the workflow builds and checks the
AppImage the same way, and uploads nothing; so does a push to `main` that changes them. GitHub keeps
caches per branch, and a pull request can use its own branch's and `main`'s, so `main`'s run keeps
the build container (9-13 minutes to build) and the decoder cached for every new pull request.

To try it before there is a release: put `Backbreaker-Recompiled-x86_64.AppImage` alone in a folder,
then in RecompLauncher (0.90 beta 63 or newer) Settings, Bring Your Games, "Pick a Folder…", that
folder, and "Add Without Updates" when it asks which game it is. The AppImage's name has no
"install" or "setup" in it on purpose: RecompLauncher reads such a name as an installer's in several
places. Its folder scan skips the program then, unless the folder's name has the word too (its
`install.rs`, `NOT_THE_GAME`), and says "There's no program in that folder."; and a download
whose own program looks like a setup goes back to being treated as one (`own_setup.rs`). Until
2026-11-18 it was `Backbreaker-Installer-x86_64.AppImage`, which needed a folder named with
"Installer". It reads the manifest from the AppImage, and shows the game as "Backbreaker" with our
settings page when it did; named after the folder, with no settings, it
didn't. On the Deck (2026-11-18, RecompLauncher 0.90.0-beta.64) the first try was the second
kind: its AppImage reader (the backhand crate, 0.21) can't read an extended symlink inode, which
`mksquashfs` writes for a symlink with extended attributes, and every file built on the
maintainer's Fedora PC has an SELinux label. `build_installer.sh` now passes `-no-xattrs`, and the
release workflow checks the image has none. Built that way, the whole flow worked on the Deck: the
settings page, the disc image asked for and the game built (3-4 minutes, offline), Play, the folder
actions, and its Add to Steam, from which the game started in Gaming Mode (ROADMAP, phase 10, part
4). The Steam entry's icon is RecompLauncher's to set (its catalog's, or a picture the player
picks under Pictures, such as `build/game/icon.png` in the game's folder), not the manifest's. A verified developer's account can use Settings, Developers, "Add a build"
instead, which adds the folder the same way (its `devtools.rs`, `add_folder`) and has a Developer tab
listing what it read; other accounts don't see the Developers section (its `ui/app.js`, `devAllowed`).

The single steps are commands too:

    backbreaker-installer check <image>                 is it Backbreaker, the release supported?
    backbreaker-installer game-files <image> <game dir> [--progress]   disc/ + extracted/default.{xex,pe}
    backbreaker-installer list <image>                  | extract <image> <dir> --all | <file>...
    backbreaker-installer decrypt <default.xex> <default.pe>
    backbreaker-installer imports <default.xex> <default.pe> <imports.cpp>
    backbreaker-installer icon <default.pe> <icon.png>
    backbreaker-installer ppc-inputs [--bundle <dir>]   the bundle's part of what ppc/ is built from (Releases)

`list`, `extract`, `decrypt`, `imports` and `icon` write the same bytes as `tools/xdvdfs.py`,
`xex_decrypt.py`, `gen_imports.py` and `title_icon.py` (AES-128 and SHA-256 are in
`installer/crypto.cpp`, checked against the standards' test vectors by `tests/installer_test.cpp`;
the kernel's export tables are compiled in from XenonRecomp's `XenonUtils/xbox/*_table.inc`).
`check` (also the first step of `game-files`) reads only the file system and `default.xex`, and
refuses, each with its own message and exit code:
- 3: the image can't be opened (missing, unreadable, a folder);
- 4: not an Xbox 360 game disc (an archive or a content package is named as such), or no `default.xex`;
- 5: another game (its title ID; Backbreaker's is `464F07DA`);
- 6: damaged: a file or folder runs past the end of the image (a cut-short copy), or `default.xex`
  isn't a known release (`kKnownReleases` in `installer/game_check.cpp`: its SHA-256).
- 7: (`play`, `rebuild`) the game isn't installed in that folder; 8: the build failed (the message
  ends with the compiler's or linker's last lines; the whole log is in `<prefix>/obj/`).

It doesn't read the rest of the disc, so damage elsewhere goes unnoticed until the file is used.
Messages never contain the image's path. `--progress` prints `progress <0-1> <step>` lines, the form
RecompLauncher shows as a progress bar. `scripts/setup.sh` still uses the Python tools.

## Windows (#174)
The runtime and the game build for Windows by cross-compiling on Linux with llvm-mingw (clang, lld
and MinGW-w64 with the UCRT, all redistributable). `ppc/` is the same generated C++ as on Linux, from
`scripts/setup.sh`'s recompile.

    scripts/windows_deps.sh      # llvm-mingw, and SDL3, shaderc, the Vulkan headers and the XMA decoder for Windows
    cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/llvm-mingw.cmake -DBB_PORTABLE=ON \
          -DFFMPEG_XMA=$PWD/third_party/win64/ffmpeg-xma
    ninja -C build-win backbreaker   # build-win/backbreaker.exe: 147 MB with debug information, 54 MB stripped

`backbreaker.exe` is linked statically: it needs only Windows' own DLLs, the UCRT that Windows 10
and 11 have, and `vulkan-1.dll`, which the GPU driver installs. Like every build it holds the game's
code, so it's never shared. What's different there:
- **Guest memory** (`runtime/memory.cpp`): one placeholder reservation (`VirtualAlloc2`) of the 4 GB
  window and the 4 GB kept inaccessible after it (#212; that part simply stays a placeholder), with
  the 512 MB of physical memory as a section viewed at 0xA0000000 and 0xC0000000 (`MapViewOfFile3`),
  and the rest committed. Windows maps views only at 64 KB boundaries, so the console's 0xE0000000
  view, which starts at physical 0x1000, isn't there: the range stays reserved. On Linux, with that
  view made inaccessible, the match route (boot, menus, Exhibition, 240 s) never touched it
  (2026-11-19). Windows 10 1803 or newer.
- **The write watch** (`mem::watch`): `VirtualProtect`, and a vectored exception handler in
  `runtime/main.cpp` that takes a write to a watched page before anything else sees it.
- **Crashes, `--timeout`, Ctrl+C**: an unhandled-exception filter prints the same report as the
  Linux signal handler (host frames as offsets into the program), a thread ends a `--timeout` run,
  and a console handler takes Ctrl+C.
- **Files**: the CRT opens everything in binary mode, `runtime/platform.h` has `pread`, `pwrite`,
  `fnmatch` and `timegm`, and the manifest (`runtime/windows/`) makes UTF-8 the process's code page,
  so paths are UTF-8 as on Linux.
- **The player's files**: `%LOCALAPPDATA%\backbreaker-recomp` holds what `~/.local/share` and
  `~/.config` do on Linux. The settings file is `%LOCALAPPDATA%\backbreaker-recomp\settings.ini`
  (pasted into Explorer's address bar, that opens it), with `saves\`, `logs\` and `screenshots\`
  beside it. A new install starts at `resolution_scale=1`, the console's 1280x720; the keys are the
  same as on Linux ("Where files live").
- **Presenting** (`runtime/video/presenter.cpp`): one present for each game frame, with vsync. On
  Windows a present holds the GPU queue until the display's next refresh, and the renderer submits
  to the same queue. Presenting once for each refresh, as Linux does, made every round trip to the
  GPU take 3-4 ms on a 240 Hz display and the frame rate fall to 49-53 around each play; with one
  present for each game frame they take about 1 ms and the match holds 60. `BB_PRESENT_MODE` picks
  another way on either system: `fifo` (one for each refresh, Linux's default), `paced` (Windows'
  default), `mailbox` or `immediate` (no present waits for a refresh).
- **The 60 Hz vblank interrupt** (`platform::sleepUntilPrecise`): the game's frames are paced by it,
  and a Windows sleep ends on a timer tick, up to 1-2 ms late. A high-resolution waitable timer and
  a spin through the last half millisecond keep it on time, so frames are 16.7 ms apart as on Linux
  (uneven frames make the game's fixed simulation steps skip and double, which shows as a jittering
  camera). `BB_PRECISE_VBLANK=0` gives the plain sleep back.
- **Pipelines** are kept in `pipelines.bin` beside the shader cache: AMD's Windows driver compiled
  every one again on each run (1-2 s freezes in the menus), where Mesa keeps its own cache.
- **Not there yet**: the guest thread sampler (`--sample-threads`), which interrupts threads with
  signals on Linux (`runtime/debug/debug_win.cpp` stands in). `BB_PERF`'s timing and hitch reports
  work there.

**The installer for Windows** (`packaging/installer/build_installer_windows.sh`): cross-compiled on
Linux like the game, into `build-installer-windows/Backbreaker-Recompiled-windows-x86_64.zip`
(about 90 MB; 390 MB unpacked). The zip's folder holds `Backbreaker-Recompiled.exe` (the installer,
`backbreaker-installer.exe`, under the name it is started by), a `README.txt` for players,
`recomplauncher.json`, and `bundle/`: llvm-mingw's Windows release cut down to clang, lld, the MinGW-w64
headers and x86-64 libraries; the runtime kit; `XenonRecomp.exe`; `config/`; `MANIFEST.txt` and
`NOTICES.txt` (`packaging/installer/notices_windows.sh`). No game content, as in the AppImage. On
Windows the installer's commands are the same ("Installer tools"), with these differences:
- Double-clicked in Explorer with nothing installed, `Backbreaker-Recompiled.exe` asks for the disc
  image in Windows' "Open" window and installs it; an image dropped on the program is installed
  too. Either way the console window stays open for the result. (Once the game is installed, a
  double-click starts it, as on Linux; Linux's double-click asks for the image in the desktop's own
  dialogs, "Installer tools".)
- The game goes in `%LOCALAPPDATA%\backbreaker-recomp\install`, with a Start-menu shortcut in
  place of the applications-menu entry.
- **No console window beside the game.** `Backbreaker-Recompiled.exe` is a console program, so
  Windows opens a console for it whenever it isn't started from one: a double-click, a Steam
  shortcut, and RecompLauncher's Play (the launcher runs `prepare` without a window, but starts
  `start` like any program). `play` leaves that console (`platform::leaveOwnConsole`) once the
  game is built and before it starts, so the window closes and the game gets none; a build after
  an update still shows its progress there first. The window is on screen for about 0.1 s when
  there is nothing to build (measured from a windowless parent, 2026-11-23). What the launcher
  redirects (it keeps the game's stderr) is passed on to the game as before. From a terminal
  nothing changes: the console is shared with the shell, and the game's log stays in it. The
  Start-menu shortcut starts `bin\backbreaker.exe` itself, also a console program, and this
  doesn't cover it.
- **RecompLauncher on Windows** picks the release's file by the words in its name (`windows`,
  `x86_64`, `.zip`), unpacks it into the game's folder, and reads `recomplauncher.json` from the
  top of it (its `docs/DEVELOPERS.md`, "Releases that install cleanly" and "Where the file goes").
  The zip's manifest is made from the repository's by `build_installer_windows.sh`, with what
  differs on Windows: the program is `Backbreaker-Recompiled.exe`, the built game is
  `build/bin/backbreaker.exe`, and `settings.ini` is under the launcher's `{local}`
  (`%LOCALAPPDATA%`, where the game keeps it; `{config}` is `AppData\Roaming` there). The program
  isn't named `backbreaker-installer.exe` in the zip because the launcher takes a program with
  "install" in its name for a setup program, never the game (its `install.rs`, `NOT_THE_GAME`), as
  it did with the AppImage's first name. Not tried in RecompLauncher on Windows yet.
- Tested under GE-Proton 11-12 (2026-11-23): from the zip's folder alone, `rebuild` translated the
  game, compiled its 115 files and linked it in 28 s (16 threads), and `play` started the result,
  which ran headless at full speed.

**Tested** (2026-11-19, under GE-Proton 11-12 on Linux; the system's Wine 11.21 hung setting up its
prefix): boot, the menus and the match route headless, its screenshots rendered like the Linux
build's; XMA sound through WASAPI with no underruns; a window, its Vulkan device and the boot movie.
To run it that way, `proton run` once creates a prefix, then Proton's own Wine runs the program with
its console output:

    export STEAM_COMPAT_DATA_PATH=/tmp/bb-pfx STEAM_COMPAT_CLIENT_INSTALL_PATH=~/.local/share/Steam
    P=~/.local/share/Steam/compatibilitytools.d/GE-Proton11-12
    "$P/proton" run build-win/backbreaker.exe --version
    WINEPREFIX=/tmp/bb-pfx/pfx "$P/files/bin/wine" build-win/backbreaker.exe --headless --timeout 30

## Where files live
`runtime/paths.cpp` (#134). Two layouts:
- **Checkout** (the default, as before): everything relative to the working directory, so run from
  the repo root. The game's files and the player's settings, saves (`game/saves`), the game's cache
  partition (`game/cache`), achievements and a custom unlock sound (`game/sounds/achievement.wav`) are
  in `game/`; screenshots and captures go to `screenshots/` and `captures/` beside it.
- **Installed**: inside an AppImage (its runtime sets `APPIMAGE` and `APPDIR`; the game's files are
  the AppImage's `game/`), when a launcher passes `--data-dir <dir>` (a directory with `disc/` and
  `extracted/`), or when the program is the installer's `<prefix>/bin/backbreaker` and
  `<prefix>/game/.complete` exists (#138: found from `/proc/self/exe`, so a shortcut needs no options;
  a checkout's `build/backbreaker` never matches). The game's files may then be read-only.

The window's icon is `icon.png` in the game's files, when it's there: the title's own image, which the
installer, `scripts/setup.sh` (`game/icon.png`) and `scripts/package_portable.sh` make from the
player's executable. X11 and KDE Plasma (Wayland's `xdg_toplevel_icon_v1`) show it; GNOME shows the
menu entry's icon, found by the window's app id, `backbreaker-recomp` (`SDL_SetAppMetadata`), the name
of the installer's and the portable AppImage's `.desktop` files. The log says `[video] window icon`. The player's go to the per-user folders:
  `~/.config/backbreaker-recomp/settings.ini` and `~/.local/share/backbreaker-recomp/` (`saves/`,
  `cache/`, `achievements/`, `sounds/`, `mods/`, `screenshots/`, `captures/`, `logs/`), following
  `$XDG_CONFIG_HOME` and `$XDG_DATA_HOME`. The log's `[paths]` line names all three.

`--user-dir <dir>` puts all of the player's files in one directory instead, in either layout. The
shader cache is in `~/.cache/backbreaker-recomp` in both.

**Log file** (`runtime/log_file.cpp`, #146): in the installed layout and with `--user-dir`, each run's
log is also kept in `logs/backbreaker.log`, with the two runs before it as `backbreaker.1.log` and
`backbreaker.2.log`. That's the log of a run started from Steam or a launcher, which has no terminal.
It holds everything the process writes to stderr: the runtime's log, a crash report, SDL's and the
Vulkan driver's messages. The file is stderr itself, so a crash report is complete in it. A thread
copies what it gets on to the terminal or pipe the run started with, every 20 ms, and the last of it
just before the process ends, so the console still shows the whole log. A console that goes away (a
closed pipe) no longer ends the game: SIGPIPE is ignored once the file is open. At 256 MB the file
stops growing and the rest goes to the console only. The checkout layout writes no file.

**Sandbox** (#213, docs/multiplayer.md, "The sandbox"): at every start the game locks itself out of
what it doesn't need, so a game taken over by a bad packet can't reach the rest of the computer. It
writes only in `saves/`, `cache/`, `achievements/`, `logs/`, `screenshots/`, `captures/`, the
settings file and the shader cache; `install/`, `mods/` and the rest of the player's folder are
read only, and the rest of the home folder is out of reach (on Windows for writing only, so far),
but for what the links in `mods/` lead to at the start, which it reads (docs/modding.md).
It starts no other program. `--no-sandbox` leaves it out for a run, to find out whether it is what breaks
something; the log's `[sandbox]` lines say what it covers on that system.

**Mods folder:** `mods/` in the player's directory (`game/mods` in the checkout layout) overlays the
disc. A file there replaces the disc's file at the same path, matched without regard to case like
the disc itself, from the next launch, with no rebuild: `mods/media/Movies/Xbox360/505.wmv` replaces
the 505 logo, for example. Only files are replaced; directory listings stay the disc's, so a mod
can't add files the game finds by listing a directory. The log names each file a mod replaces
(`[mods] ... replaces ...`), or adds where the disc has none (`adds`). Most of the game's content is
inside the archive `packedfilesx360/PackedOutputX360` (`.pkh` index, `.pkd` data), and a file named
like one of its entries replaces that entry (#169): `mods/media/PlayDatabase/Offense/Dagger.pd` for
`media\PlayDatabase\Offense\Dagger.pd`. The file layer shows the game a rewritten index in which those
entries point past the original data, and a data file with the replacements appended there at
2048-byte boundaries (`runtime/kernel/pack_overlay.cpp`); the log names each replacement when the
game opens the archive and again when it first reads it (`[mods] the game read ...`). The whole
archive can still be replaced too. `tools/pkd.py` lists, extracts and repacks the archive, and makes
and applies mods as changes; `docs/modding.md` is the guide.

**Portable build** (`scripts/setup.sh --portable`, #134; README, "Steam Deck and other distributions"):
- The container (`packaging/portable/Containerfile`): Ubuntu 22.04, so glibc 2.35 is the floor;
  clang 23 from apt.llvm.org; SDL3 3.4.20, shaderc 2026.2 and Vulkan-Headers 1.4.350 built from
  pinned tags; AppImage's static type2 runtime at a dated release, checked against its SHA-256.
  Tagged by the Containerfile's hash, so editing it builds a new image. It holds tools only.
- `setup.sh --portable` runs the same steps inside it (`--in-container`) with its own build
  directories: `third_party/XenonRecomp/build-portable`, `third_party/ffmpeg-xma-portable` and
  `build-portable/`. `ppc/` and `game/` are shared with the native build; `ppc/` counts as current
  when it is newer than the config and the XenonRecomp patch, so neither build recompiles the other's
  output. Symlinked `game`, `ppc` or `third_party`, and a git worktree's repository, are mounted at
  their own paths so they resolve in the container. The image, if given, is mounted read-only as
  `/image`.
- `-DBB_PORTABLE=ON` links SDL3 (static; it still loads X11, Wayland, PipeWire, PulseAudio and ALSA
  at run time), `shaderc_combined` and the C++ runtime in. The binary needs only `libvulkan.so.1`,
  `libm`, `libc` and the loader: `objdump -p` and `ldd` list nothing else, and its newest glibc
  symbol is 2.35.
- `scripts/package_portable.sh` makes the folder (a launcher passing `--data-dir`, `bin/`, `game/` as
  hard links to the checkout's), the AppImage (an `AppRun`, a `.desktop` entry, the title's own
  icon from its XDBF resource via `tools/title_icon.py`, a zstd squashfs) and the `.tar.gz`.
- `packaging/portable/test_distros.sh` runs the AppImage headless in containers of Ubuntu 22.04
  and 24.04, Debian 12 and 13, Fedora and Arch, each with its own Vulkan loader and Mesa: the
  Exhibition route on the GPU where the distribution's Mesa supports it, a boot to the title on
  lavapipe (software Vulkan) where it doesn't.

**CPU check:** the build targets x86-64-v3 (AVX2, FMA, BMI1/2, F16C, MOVBE). `runtime/cpu_check.cpp`,
built for baseline x86-64, runs before anything else and on a CPU without them prints what is
missing, also in a message box, and exits with code 1, instead of the first such instruction ending
the process with SIGILL.

## Renderer
`runtime/gpu/renderer.cpp` executes the game's draws with Vulkan (one device shared with the
window, `runtime/video/vk_context.cpp`): shaders are translated (see below) and compiled with
shaderc on first use, EDRAM render targets are Vulkan images, resolves copy into images keyed by
their guest address, and the presenter shows the image resolved to the front buffer.
- A render target is one image per EDRAM base, pitch, MSAA mode and *storage* format (Xenia's
  GetStorageFormat): the `AS_` color formats only change what a resolve writes, and 8_8_8_8_GAMMA is
  stored as 8_8_8_8. The game draws the same tiles as 2_10_10_10_FLOAT and as
  2_10_10_10_FLOAT_AS_16_16_16_16 several times a frame; with an image for each, every switch was an
  EDRAM transfer (#121: 1.5 ms of GPU time a frame in the rain at resolution scale 2).
- A draw that writes every sample of a tile skips the transfer of that tile (#121). D3D clears a
  target by drawing one rectangle into a 4x MSAA view of the same tiles at a quarter of the pixels,
  with depth and stencil forced, so what the tiles held before the clear does not matter. The draw
  qualifies when it is one screen-aligned rectangle (its covered pixels are known from the vertex
  data), every sample passes (no depth or stencil test that can fail, alpha test, alpha to coverage
  or kill), and for each target: all four color channels written with blending off, or depth
  written with the test always passing and all 8 stencil bits replaced. Tiles only partly covered
  are transferred as before. In the rain at scale 2 this skips about 300,000 of 1.1 million tiles a
  second.
- Each draw's constants, indices and vertices are copied out of guest memory into the frame's
  upload buffer, where the GPU reads them. The shadow, reflection and main passes draw the same
  meshes, so a draw whose indices or vertex range are the same bytes an earlier draw of the frame
  copied uses that copy instead (#121), as long as the guest cannot have changed them since. The
  guest rewrites memory the GPU reads only after the command processor has shown it the GPU is
  past those reads (a fence or other memory write, a scratch register, the read pointer, an
  interrupt), and every one of those makes earlier copies unusable. GPU writes to guest memory
  (resolve writebacks, memory export) do the same for the pages they touch, and ranges with a GPU
  write pending are copied every time. In the heaviest rain frames this reuses 84% of the index
  bytes and 62% of the vertex bytes and takes the command processor thread's work from 11.4 to
  8.5 ms a frame.
- **The geometry cache (#146).** Indices and vertices that stay the same from frame to frame are
  kept in a cache: `runtime/gpu/geometry_cache.h`, and `geomCached` in the renderer.
  - **Why.** The copies above were reused only within a frame, and only until the guest next saw
    progress. In a match that happens about 300 times a frame, nearly all of it `EVENT_WRITE_EXT`
    screen extents. Yet 70% of the vertex bytes copied, and nearly all of the index bytes, were the
    same as the last copy of that range. On the Steam Deck the copying was a third of the command
    processor thread's work, and that thread decides the frame rate there.
  - **Where.** The cache is a 64 MB ring at the start of the one upload buffer; the frames' parts
    come after it. A cached copy is good while the write watch (below) says its guest pages are
    unwritten, and no GPU write has been recorded over them. Progress signals don't matter to it.
  - **What gets cached.** A range of at least 1 KB, copied alike (by a fingerprint) in 3 frames in a
    row, with no GPU write over it. Only then are its pages protected, because a write fault costs
    the game's thread about 90 µs (#119) and some buffers are rewritten every frame. A cached range
    found written is left uncached for 300 frames, then 600, up to 2,400.
  - **Why the ring can't overwrite data in use.** Each frame may write at most an eighth of the
    ring, and a copy is used only while it is less than half the ring behind the newest; an older
    one is copied forward. With two frames in flight, data a frame reads can't be overwritten
    before the GPU has run that frame. `tests/geometry_cache_test.cpp` simulates that.
  - **Result,** measured on the PC with `packaging/portable/test_distros.sh`'s route (`--fixed-seed`):
    - **Exhibition** (started from a saved profile): the command processor's work went from 6.5 to
      4.7 ms a frame in the match. Indices fell from 17.7 to 2.2 ms a second, vertices from 48.7 to
      14.4.
    - **Training Camp's passing drill** (a new profile, which the same presses take there): 7.3 to
      5.3 ms a frame.
    - Write faults and the frame count stayed the same.
  - **Switches.** `BB_GEOM_CACHE=0` turns the cache off. `BB_GEOM_CHECK=1` checks every cached copy
    it hands out against a host copy of the guest bytes taken when it was cached, and logs any that
    differ: a write the watch missed.
  - The vertex loop also reads its fetch constants from the register file, not back out of the
    upload buffer. That buffer is write-combined memory, so every CPU read of it misses the cache.
- A resolve whose destination lies inside an earlier resolve's (predicated tiling, or a texture
  atlas filled a strip at a time) goes into that image, at the place its address has in the
  destination's tiled layout. That layout is in the *destination* format's pixel size, which a
  resolve can change: the crowd's impostor atlas (#55) is 64 fans drawn as 8_8_8_8 a row at a time
  and resolved as 1_5_5_5, each row 256 KB further on. Counted in 4-byte pixels that was 64 rows
  instead of 128, so every row of fans landed on the legs of the row before and the stands showed
  torsos beside their legs and fans sunk to the shoulders.
  The image is looked for among every destination at a lower address that is near enough to contain
  the tile, nearest first (`runtime/gpu/resolve_tiles.h`), and only among those resolved this frame
  or the last. It used to be the four just below and no further, while destinations stay listed
  after the game has freed their memory. In an Exhibition game started after a Tackle Alley game in
  the same session (#198) the scene's texture lies where Tackle Alley's loading resolved cube map
  mips: ten old destinations between the first 320x720 strip of the scene and the second, 80 KB on,
  and four more below the third. Those strips got images of their own, the texture the game samples
  had only its left quarter, and the rest of the field was black under the interface and the
  controlled player's outline. The log shows it: one `resolve destination ...: 1280x720` line for
  each strip, 0x14000 apart, where a match has one.
- A resolve copies the rectangle its vertices span (Xenia's GetResolveInfo), within the scissor -
  which is often a power of two or whole EDRAM tile rows bigger - and within the destination the
  game declared (`RB_COPY_DEST_PITCH`), so a resolve image is exactly as big as the textures that
  read it. Sized by the scissor, a 320x180 destination came out 320x184 (four rows of whatever EDRAM
  held), and the 320x180 texture that sampled all of it spread those rows into the bloom.
- Resolves are also written to guest memory (#45), tiled and in the destination's format, by a
  compute shader. The CPU reads some of them: the game's "Stadium texture generator" thread
  renders the field lightmap and compresses the resolved picture to DXT1 itself, so without this
  the grass is black. These writes reach guest memory before anything that tells the CPU the GPU
  got that far (fences, interrupts, the read pointer; see "GPU fences" below). Formats written: 8_8_8_8, 2_10_10_10 and D24S8
  depth. Others (the log says which, once each) stay on the GPU. Where guest memory can't be
  imported as a Vulkan buffer (it fails on RADV), the writes go through memory export's staging
  buffer and are copied out. Each write costs a GPU sync, so a destination resolved in each of the
  last 60 frames (scene, shadow maps, bloom, front buffer) stays on the GPU for as long as it keeps
  being resolved every frame. The log names each one (`resolve writeback: <address> is resolved
  every frame`).
- `--screenshot N[,N...]` writes `screenshots/frame_N.png` (the front buffer of swap N; works
  headless). `screenshots/` is gitignored - pictures of the game are not committed. F12 in the
  window writes the same kind of PNG from the swapchain image instead, i.e. what the window showed
  (letterboxed and at the window's size).
- `--screenshot-at S[,S...]` takes seconds since launch instead, on the clock `--press` uses, and
  writes `screenshots/t_S.png` (as typed: `t_200.png`, `t_212.5.png`) at the first swap at or
  after that time; the log line names the frame and the exact time. On their own, neither form
  makes two runs of the Exhibition route show the same scenes everywhere: the **coin toss is
  random** (from about 125 s, one run kicks off and the other receives), and so are the loading
  screen's art and tip, the wind and the weather. With `--fixed-seed` (see "Scripted input") those
  come out the same: in five runs the toss screen matched pixel for pixel and the kickoff had the
  same kicking side, wind and returner. The play itself still differs in detail, since it depends
  on frame timing. A slower build (e.g. `BB_VK_VALIDATION=1`) boots and loads slower, so it reaches
  each menu later in both seconds and frames. Avoid times right at a scripted press (the frame
  before and after it differ).
- `--resolution-scale N` (1-4) renders at N times the game's resolution: 2 = 2560x1440,
  3 = 3840x2160. To keep a scale for every windowed run, put `resolution_scale=N` in
  `game/settings.ini` (#115); the flag overrides the file for one run and doesn't change it, and
  headless runs ignore the file, so scripted routes and screenshots stay at 1 unless they pass the
  flag. The log says where a scale other than 1 came from (`[gpu] resolution scale 2
  (game/settings.ini)`). The game still sees 1280x720; render targets, viewports, scissors, resolves and
  clears are scaled. (The attract movie itself is a 1280x720 video, so it only gets smoother
  scaling; 3D scenes are where the extra resolution shows.) Measured on a Radeon RX 9070 XT
  (issue #82, main at 2d55d49, headless Exhibition route, 245 s, ABBA): scale 1 rendered 7,265 and
  7,268 frames, scale 2 with `--anisotropy 16` 7,251 and 7,261, scale 3 with `--anisotropy 16`
  7,248 and 7,241 - all at the 30 fps cap. The renderer's cost is per draw on the CPU, not per
  pixel, so resolution only starts to matter once a GPU is the limit.
- Matches render at 1280x720 (`native_720p=1` in `game/settings.ini`, the default; `--native-720p
  0|1` for one run; headless runs keep the game's size unless given the flag). With a 1280x720
  display the game draws the match at 1152x640 and stretches it to 1280x720, as on the console
  (`sub_82381928` picks 1152x640 for displays up to 1280 wide, 1920x1080 above), which softens the
  whole 3D picture a little: the ball and the grass at kickoff most visibly. The runtime asks
  `sub_827A09B0` for a 1280x720 view instead (and 1280x360 for the two-player split), and
  everything after follows the view's size - the game re-tiles the scene for EDRAM (four 320-wide
  tiles instead of two 576-wide ones) and sizes its post-processing buffers from it (640x360,
  320x180) - so nothing is stretched, and at resolution scale 2 the picture is exactly 2560x1440.
  About 25% more pixels to draw; the rain route still holds 60 fps at scale 2 on the RX 9070 XT.
- Anisotropic filtering: every texture the game minifies with linear filtering and mips gets at
  least N:1 anisotropic filtering. The game asks for it on only a few textures, so without it the
  field blurs toward the horizon, worst from the low kickoff camera. Windowed runs use
  `anisotropy=N` in `game/settings.ini` (1-16, default 16: no measurable cost, #82); `--anisotropy N`
  overrides it for one run, and headless runs stay at 1 (the game's own) unless they pass the flag.
  The log says which (`[gpu] anisotropic filtering 16x (game/settings.ini)`). UI textures (base
  level only) are left alone. Needs the GPU's `samplerAnisotropy`, and the log says if it's missing.
  Two other things soften the 3D picture and are not filtering: unless `native_720p` (above) is on, the game
  renders the match at 1152x640 and stretches it to 1280x720 (draw `post_process` 12e50a79),
  and a window shorter than the scaled frame gets it shrunk to fit (2560x1440 into a maximized
  2560x1362 window is 0.95x); fullscreen (F11) shows the frame 1:1. Depth of field and motion blur
  (`bb_post_process`) are off for still pictures such as the kick aim: checked with `BB_DEBUG_EXPR`.
- Compiled shaders are cached on disk: `$XDG_CACHE_HOME/backbreaker-recomp/spirv/` (else
  `~/.cache/...`), one SPIR-V file per shader, keyed by a hash of its GLSL and compile options, so a
  changed translation simply gets a new file. Compiling with shaderc was nearly all of a new shader's
  cost (1.8 s for the 61 shaders the side select needs, a freeze, every run); with the cache only the
  very first run pays it. At the end of a frame that needed new shaders or pipelines (at most once a
  second, adding up everything since the last one) the renderer logs a `first use` line: how many
  it translated, how many shaderc compiled, how many came from the cache and how many pipelines it
  created, each with the time it took. Deleting the folder is always safe.
  `--no-shader-cache` compiles everything.
- `--no-render` turns the renderer off (command stream side effects only, as in phase 3).
- Unsupported textures (1D/3D/cube and some formats, for now) show as magenta, and unsupported
  features log one `[render] WARNING` each.

On a crash, timeout, `kill` or Ctrl+C it prints the host backtrace (sub_XXXXXXXX names are guest functions),
the last 32 kernel calls, a per-import usage summary, and the allocations still held grouped by
the import that made them.

While a run is up, the GPU thread prints one status line per second on stderr, and that line is the
frame trace every frame-rate question here starts from:

    [rt] [gpu] 30 fps, 900 draws/s, 30 frames total, front buffer 00840000 1280x720, 390 xma frames, mem 43+62 MB, longest frame 33 ms, speed 100%

`fps` and `draws/s` are that second's counts, `frames total` is what the guest has finished since
the run started (so comparing it across two runs of the same timed route is the frame-rate ratio),
the front buffer is the guest's own surface address and size, and the two numbers after `mem` are
guest virtual and physical bytes in use, in MB. `longest frame` and `speed` (#146) are the longest
gap between two of the game's swaps in that second and the game's speed over it (see "Frame rate",
"Speed"); they come last, so tools that read the line from its start still work with older logs.
`[rt] ` is the prefix on every log line (`info()`
in `runtime/log.h`); the tag after it says who wrote it - `[gpu]`, `[render]`, `[iso host]`,
`[video]`, `[capture]`. `tools/fps_report.py` reads a saved log of these lines into a dip report;
it is under "Debugging aids" below.

The top of a log says what the run is: `built from`, `[cpu]` (the CPU's name, its cores and
hardware threads), the settings, and `[vulkan] device:` with the card and its driver. Every five
minutes the GPU thread says it again on one line (`runtime/run_info.cpp`, #185), because a player's
report carries only the last 2 MiB of the log and a long session's top is no longer in it:

    [rt] [run] c5f8d6f (main, built 2026-11-28), Title Update 2, Linux; CPU AMD Ryzen 5 5600X 6-Core Processor (6 cores, 12 threads); graphics NVIDIA GeForce RTX 3070 (driver NVIDIA 566.36); resolution scale 2, 60 fps, anisotropic filtering 16x, matches at 1280x720

For the same reason a line that could repeat without end is logged once per kind, not once per
address: `[render] memory export stream` names each stream constant and format once, with the
first buffer seen as its example (per buffer it was 70% of an hour's log).

## Depth transfers without stencil export
An EDRAM transfer into a depth target (see "EDRAM aliasing" in `docs/ROADMAP.md`) has to carry the
stencil values with the depth. With `VK_EXT_shader_stencil_export` the transfer's shader writes
both in one draw. NVIDIA's drivers don't have the extension. Until #202 the shader used it
regardless there and the pipeline had no stencil attachment, so transferred tiles kept the
destination image's old stencil: in matches, a black strip over the last 80 pixels (one EDRAM
tile column) at the right of the 1280-wide picture, with the players drawn inside it.

The stencil has to arrive exactly, and not only for stencil tests: the game clears color targets
through 4x depth targets at the same tiles, with the color's low byte as the stencil reference.
The tiles such a clear covers only in part go from the color target to the depth target and back,
and a stencil lost on the way is the color's low byte lost.

Without the extension the stencil takes draws of its own, in the samples the shader doesn't
discard (`transfer()` in `runtime/gpu/renderer.cpp`):
- none for the tiles whose stencil the destination still holds from the last time it had them.
  `g_tileStencilGen` counts, for each of the 2048 tiles, the times its stencil may have changed,
  and a depth target remembers the count it last held (`Image::stencilGen`). Their draw writes the
  depth only;
- for the other tiles, the first draw writes the depth and stencil 0, and then one draw for each
  value the tiles may hold writes it where the source has that value, over the tiles that may
  hold it only. `g_tileStencil` keeps the values that stencil draws and depth clears wrote to each
  tile (the scene uses 0, 10, 19 and 255; a clear makes it its one value);
- for tiles a color target wrote since (their bits can be anything), one draw for each of the 8
  bits, with the write mask keeping the others.

Every draw of a transfer, with or without the extension, covers the rectangles its tiles make
up, not one box around them all: for the few tiles along two edges that a clear leaves to a
transfer, the box was the whole target.

`stencil draws` in the `GPU time` line counts them, and `stencil held in` the transfers that had
tiles of the first kind. They are not free. GPU time for EDRAM transfers in live play, per frame:

| Card and settings | With stencil export | Without, as first written | Without, now |
| --- | --- | --- | --- |
| RX 9070 XT, 30 fps mode, scale 2 (`BB_NO_STENCIL_EXPORT=1` for the last two) | 2.7 ms (3.3 before the rectangles) | 8.7 ms | 5.6 ms |
| A10G, 60 fps mode, scale 2 | no such driver (2.9 ms with no stencil carried) | 6.1 ms | 4.7 ms |
| A10G, 60 fps mode, scale 1 | no such driver | 2.6 ms | 2.4 ms |

Most of what is left is color targets and depth targets over the same tiles, where the 8 draws
carry bytes nobody reads; leaving a tile's stencil where it is until something reads it would
remove them. `BB_NO_STENCIL_EXPORT=1` runs this path on a card that has the extension, to test it
without an NVIDIA card: on the test route its picture matches the extension's.

Keeping `g_tileStencil` costs the command processor thread time too, in the "EDRAM sync" step of
each draw that writes stencil (`noteStencil()`): the test route has 2 million such draws, of
about 400 tiles each. As first written, every card paid that, and a player's RTX 3070
with a Ryzen 5 5600X turned out to be limited by that thread, not by the card, at resolution
scale 1 in 60 fps mode (#202). Now:
- a device with the extension keeps no records, since only a transfer without it reads them;
- without it, a note that repeats the last one is left out while nothing else has touched the
  records (no tile changed owner and no transfer ran: `g_stencilEpoch`). The scene's draws repeat
  one note over the same rectangle, so 92% of the notes on the test route are left out.
  `BB_STENCIL_NOTE_CHECK=1` checks each note that is left out against the records: it would have
  had to leave every tile's values as they are, with no other image holding a tile's stencil. On
  the route: 1.84 million notes left out, 734 million tiles, none wrong.

EDRAM sync per frame in the match (Ryzen 7 9800X3D, RX 9070 XT, headless Exhibition route, 60 fps
mode, scale 1):

| | With stencil export | Without (`BB_NO_STENCIL_EXPORT=1`) |
| --- | --- | --- |
| Before the stencil records (#209) | 0.43 ms | (the black strip) |
| With the records kept on every draw | 1.13-1.17 ms | 1.25-1.41 ms |
| Now | 0.53 ms | 0.74-0.76 ms |

The second column's 0.2 ms over the first comes with the 278 stencil draws a frame it records.

## Vulkan validation
`BB_VK_VALIDATION=1` runs the process under the Khronos validation layer; `2` adds the layer's
info messages. `runtime/video/vk_context.cpp` installs one `VK_EXT_debug_utils` messenger, both
chained into `VkInstanceCreateInfo::pNext` (so instance creation itself is validated) and created
with `vkCreateDebugUtilsMessengerEXT` (device-level messages). Messages go through the `[rt]`
logger, not the layer's own stdout messenger; an identical message is logged three times and then
counted only. Every way the process ends prints one line:

    [rt] [vk-val] 1 validation message(s), 1 distinct: 0 error(s), 1 warning(s)

A pipeline is named by its handle in these messages, and the `[render] pipeline N 0x...` line the
renderer prints when it compiles one carries the same handle, which is how an error gets tied back
to the guest state that made it.

That is what a run has to look like to call itself clean, and the route it is measured on goes into
a match: `--press "a@20,a@26,a@42,right@47,a@51,a@80,a@86,a@100,a@106,a@112,a@118,a@124,a@130,a@170,a@180,a@190,a@200"`
is boot, the movies, the saves, the menus, Exhibition's side, team and stadium selection, the match
load and the match itself, so the 3D scene's draws, the skinning export draws and the HDR and depth
targets are added to the front end's transfers and clears. A headless run of it under the layer
(8020 frames) ends with `5 validation message(s), 2 distinct: 0 error(s), 5 warning(s)`: the
loader note below and one SPIR-V interface note the layer itself calls "not invalid" (a vertex
shader output that one pixel shader does not read). It is not the whole check: a shader that
fails to translate or compile is not a validation message - the renderer logs a `[render]` warning
and carries on without those draws, which takes the front buffer and the screenshots with it. The
log has to be read as well as the count line. On the route above the `[render]` warnings left are all
"not supported yet" ones - texture formats and depth resolves - each logged once per thing
missing, none of them API misuse.

What is left in a clean run is loader noise, not our API use: `terminator_CreateInstance: ... libvulkan_dzn.so` (that driver cannot open
here) and, at level 2, which ICDs were found and how the physical devices sorted.

What the renderer keeps in step for this:
- A dynamic render pass carries the color slots up to the last one that has an image
  (`colorSlots` in `renderer.cpp`), and the pipeline for it is built with the same number; the two
  counts have to be equal anyway (VUID-VkGraphicsPipelineCreateInfo-renderPass-06055,
  VUID-vkCmdDraw-colorAttachmentCount-06179). A slot inside that range with no image keeps its entry:
  no format (`VK_FORMAT_UNDEFINED`) in the pipeline, and no image view in the pass, in which case the
  spec ignores the attachment's other members and discards writes to it.
- A pixel shader used in a pass that has no image for one of the outputs it writes is compiled again
  without that output (`BB_COLOR_MASK`, `Shader::variants`): a write to a location the pass has
  no attachment for is an undefined value, which the layer calls
  `Undefined-Value-ShaderOutputNotConsumed-DynamicRendering`.
- `shaderDemoteToHelperInvocation` is enabled only when the GPU offers it, and shaderc is told to
  target Vulkan 1.2 on a GPU that does not (a 1.3 module that declares the demote capability is
  invalid unless the device has it, VUID-VkShaderModuleCreateInfo-pCode-08740).
- Features the renderer asks the device for are read with `vkGetPhysicalDeviceFeatures2` and only
  requested when present, instead of asking for names the GPU may not have.
- A pipeline with rasterizer discard (a memory export draw with no render targets) leaves the
  fragment stage out: such a pipeline may not carry one
  (VUID-VkGraphicsPipelineCreateInfo-pStages-06894), and the export comes from the vertex shader,
  which runs anyway.
- Every pipeline states its viewport, scissor, stencil masks and reference, constant blend color and
  depth bias dynamically - the EDRAM transfer pipeline included, so a transfer after a scene draw is
  a draw like any other - and a draw then sets a state only where the bound pipeline uses it: the
  stencil ones only when its stencil test is on (a depth buffer used without a stencil test has no
  stencil state, and setting it anyway is counted as drawing with a state the pipeline states statically,
  VUID-vkCmdDraw-None-08608), the depth bias only on a polygon offset.

Clean has to hold while the window is being driven, not only boot to movie: 1280x720 to 900x520 to
1600x900 (each size goes through `SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED`, which tears the swapchain
down and makes another one after `vkDeviceWaitIdle`), iconified and back (the minimized path fails
`createSwapchain` and retries every 50 ms), and closed. With the layer on, all of that ends
with the same line: 0 errors, and only the loader's own note left.

## Layout
- `runtime/main.cpp` - loader, crash handler
- `runtime/function_table.*` - the table indirect calls go through: one slot per instruction of
  the game's code, host memory outside the guest's window, read-only once built (#111).
  XenonRecomp's own table, inside guest memory after the image, is not used. An indirect call's
  target is checked before the table is read (`PPC_CALL_INDIRECT_CHECKED` in
  `runtime/ppc_hooks.h`, #210): it has to be an instruction of the game's code, or the run ends
  with `indirect call to guest ...: outside the game's code` (or `not an instruction's address`)
  and the caller
- `runtime/memory.*` - 4 GB guest address space, with 4 GB reserved and inaccessible after it so
  that host code running past the window's end faults instead of reaching other host memory
  (#212), and allocators; every tracked allocation records
  the import that made it, which is what the report above can group by
- `runtime/kernel/` - kernel/XAM imports
  - `objects.*` handles, events, semaphores, waits
  - `thread.cpp` guest threads (PCR, KTHREAD, TLS, host pthreads); the stack is returned to the
    heap when the thread exits
  - `files.cpp` file system (game:\ -> game/disc, cache:\ -> game/cache; saves mounted at runtime)
  - `xam_content.cpp` saves: content packages in game/saves/<type>/<name>/, mounted as save:\
  - `xam_keyboard.cpp` the on-screen keyboard: a request for the overlay's text-entry panel
  - `memory_imports.cpp`, `sync.cpp`, `strings.cpp`, `system.cpp`, `xex.cpp`, `variables.cpp`
- `runtime/generated/imports.cpp` - weak logging stub for every import (from tools/gen_imports.py);
  compiled into the game, not the runtime library (see "Runtime kit")
- `runtime/sdk/ppc_config.h` - the executable's layout the runtime library is built for
- `installer/` - `backbreaker-installer`: the image check and the game-file steps in C++ (see "Installer tools")

## Status (2026-11-12, headless phase 3; the current state is in docs/ROADMAP.md)
Phase 3 (headless subsystems, see docs/ROADMAP.md) works end to end: the game boots, initializes graphics, audio, voice
(XHV2), comms and input, plays the 505 and NaturalMotion logo movies at ~30 fps, loads its sound
banks (~3 s), then runs its front end at a steady 30 fps (~65 draws per frame, likely the game's
own cap). Tested for 5 minutes: memory stays flat (~106 MB virtual + 276 MB physical) once the
load is done. It did not use to: a thread's stack was never returned, so the front end's movie
player grew the virtual heap 1 MB per loop (issue #5). Nothing is
drawn: the command processor executes PM4 packets only for their side effects.

The earlier "slow menu" was a loading screen stuck forever: FMOD's sound-bank loader waited on the
XMA hardware decoder, which did not exist. With XMA emulated (silent output) loading completes.

Subsystems:
- `runtime/video/presenter.cpp` - window and presentation: the process main thread runs SDL and
  Vulkan, the guest's main thread runs on its own host thread (16 MB stack); at each swap the
  command processor only publishes the front-buffer address/size (lock-free) and the presenter
  copies it on its own schedule, so the game never waits on the window. Currently a raw copy:
  the picture is black because nothing renders into the front buffer yet. Window size, position
  and fullscreen state are read from `game/settings.ini` (issue #9); `runtime/settings.cpp` reads
  and writes that file with every key it knows, the resolution scale (#115) included
- `runtime/gpu/` - Vd* imports, PM4 command processor, register file at 0x7FC80000, 60 Hz vblank
  interrupt; MMIO stores reach it through `runtime/ppc_hooks.h` (force-included into ppc/).
  `GuestMmioStore32` only warns about a store no device handles inside the device window
  0x7F000000-0x7FFFFFFF (`mem::kDeviceBase`/`kDeviceEnd`): XenonRecomp turns every store followed
  by `eieio` into `PPC_MM_STORE_U32`, and D3D also uses `eieio` after plain writes to physical
  memory, so those are stored as normal memory with no warning (issue #25).
  Predicated tiling is honored: `SET_BIN_MASK`/`SET_BIN_SELECT` (and their `_LO`/`_HI` halves)
  set 64-bit masks, and a packet with the predicate bit (header bit 0) is skipped unless
  `select & mask` is non-zero, as in Xenia. D3D's replayed command buffers depend on it: without
  it, the GPU->CPU callback that queues D3D's worker job fired on every replay (3000+ times),
  the job's pending count went negative and match loading hung
- `runtime/apu/audio.cpp` - XAudio render driver: the game's (FMOD's) render callback every 256
  samples at 48 kHz, submitted frames to SDL3 and `--audio-dump` (see "Audio" below)
- `runtime/apu/xma.cpp` - XMA decoder: 320-context array (register 0x600), kick/lock/clear
  registers (0x650/0x690/0x6A0); a kick runs one decoder pass on the kicking thread
  (`xma_context.h`, frames decoded by `xma_frame_decoder.cpp`; see "XMA" below)
- `runtime/hid/` - one neutral pad on user 0, no keystrokes
- `runtime/kernel/xam.cpp` - notifications, local profile "Player", profile settings (the console's
  defaults for a fresh offline profile, logged by name; the game never writes any, #98)
- `runtime/kernel/xnet.cpp` - networking, offline: XNet/WSA startup succeeds, no Ethernet link,
  DNS lookups fail (the game looks up "localhost" when a match loads), `WSACreateEvent` returns a
  real event (as Xenia's xam_net.cc). Sockets are kernel objects with handles from the same table,
  so `socket`/`closesocket`/`setsockopt`/`ioctlsocket` (FIONBIO)/`bind`/`listen` succeed and keep the
  state asked for, but nothing is ever connected or received: `connect` is refused, `select` reports
  nothing ready after at most 100 ms, `recv`/`recvfrom`/`WSARecvFrom`/`accept` give WSAEWOULDBLOCK,
  sends succeed and are dropped, and an unknown handle gives WSAENOTSOCK. No host socket is opened.
  Offline is the only mode this has ever been run in. To try online, each socket object would carry
  a host socket (family and type as asked for, addresses converted since the guest keeps them in
  network order), and `select`/`recv`/`accept` would report real readiness instead of inventing a
  timeout - which also means waking on the guest's signalling rules through `kernel::waitForObjects`
  rather than sleeping. Even then a match could not be hosted or joined: the Xbox Live half (XNet
  signing, XNADDR/XID mapping, QoS, the `XMsg*` requests) is still stubbed.
- `runtime/kernel/scopes.cpp` - the game's compiled-out profiler markers carry function names;
  crash and timeout reports list each thread's recent scopes
- `runtime/debug/guest_trace.cpp` - GUEST_TRACE(addr) wraps a guest function to log args/result

## Audio
The game mixes its own audio (FMOD Ex, `media/sounds/XBox360/*.fev/.fsb`) and hands the result
to the render driver one frame at a time: `XAudioSubmitRenderDriverFrame` gets 6 channels x 256
samples of big-endian float, one channel after another, in the 5.1 order FL FR FC LFE BL BR
(`runtime/apu/frame_convert.h`). The runtime queues each frame on an SDL3 audio stream on the
default playback device: as 5.1 when the device has more than two channels (SDL maps it to the
device layout), otherwise as a stereo downmix (centre and surrounds at -3 dB, LFE dropped, front
channels at full level). FMOD mixes in 5.1 even though `XAudioGetSpeakerConfig` says stereo: with
XMA decoded (#93) all six channels carry sound on the test route; only the logo movie is front-only.

The render callback runs every 5.33 ms on its own guest thread. With a device open, the stream's
fill level steers it: below 4 frames (21 ms) an extra callback runs, at 12 frames (64 ms) one is
skipped, so the game's audio clock follows the device's clock and the queue can neither run dry
nor grow. Without a device the timer alone paces it.

- Windowed runs play audio; `--mute` opens no device (the game's audio still runs).
- Headless runs open no device unless `--audio` is given.
- `--audio-dump <file.wav>` writes the stereo downmix of every frame as a 32-bit float WAV, with or
  without a device (the header is rewritten about once a second, so a killed run leaves a valid file).
  `SDL_AUDIO_DRIVER=disk SDL_AUDIO_DISK_OUTPUT_FILE=<file>` with `--audio` exercises the device path
  (pacing, underrun counting) without sound.
- Every 5 s the log has `[apu] N frames (+n, a audible), queue q, underruns u, skipped s, extra e;
  xma kicks k, frames d decoded s silent, errors e decode p parse, t ms/s in passes (u decoding)`
  (queue in frames, -1 without a device; "audible" = a sample above 1/32768; xma counts are totals
  since launch; the times are CPU time per second of the last 5 s, summed over the game threads
  that kick); the exit report adds per-channel peaks and RMS levels.

### XMA
Nearly every sound in the banks is XMA (FSB sample mode `FSOUND_XMA`). FMOD drives the decoder
hardware itself: it fills a context (two input buffers of 2 KB packets, an output ring of 256-byte
blocks, loop points, subframe counts) and kicks it through the kick register; it then reads 16-bit
big-endian PCM from the ring, moves the read offset, sets the output valid again and kicks again.

A kick runs one decoder pass on the kicking thread (`runtime/apu/xma_context.h`, a port of Xenia's
`XmaContextNew`): frame by frame, following frames across packets and into the other input buffer,
until the output ring is full or the input runs out; a full ring is reported by clearing the
output valid bit. Lock waits for a pass in progress on that context, and a pass's result is merged
into the context as it is in memory at the end (only the fields the decoder owns), so the game's
own writes meanwhile survive. `tests/xma_context_test.cpp` checks the walk on synthetic packets.

Each frame goes to `runtime/apu/xma_frame_decoder.cpp`: FFmpeg's `xmaframes` decoder (one frame
per packet, preceded by a byte with the bit padding), built from the FFmpeg fork Xenia uses by
`scripts/build_xma_decoder.sh` into `third_party/ffmpeg-xma` (static, decoder only, LGPL-2.1+;
`scripts/setup.sh` runs it, `--no-xma-decoder` skips it). CMake links it when it is there and
says so; without it the build still works and every frame plays as silence (the log's first
`[xma]` line says which). A frame the decoder rejects also plays as silence; the first 20 are
logged with FFmpeg's error.

One difference from Xenia: a pass that starts with no valid input still delivers the rest of the
stream's last frame (Xenia's starved-input branch resets the write offset and drops it).

## Movies
The game plays its movies with its own player, Microsoft's WMV decoder (VC-1 video, WMA Pro audio)
linked into the executable: the CPU decoding is recompiled code, and the picture is assembled by
GPU shaders the renderer runs. All are 1280x720 at 29.97 fps with stereo sound at 48 kHz:
- `505.wmv` (11.4 s) and `nmlogo.wmv` (9.9 s), the boot logos, played by `NmgMovie::Play`
  (`sub_82804660`) from the boot code while the game loads. `skip_intro=1` in `game/settings.ini`
  or `--skip-intro 1` leaves them out (`runtime/intro_movies.cpp`); headless runs skip them unless
  given `--skip-intro 0`, so the title screen comes about 4 s after launch, as scripted routes expect.
- `attract.wmv` (30.5 s), on the title screen after about two minutes without input.
- `Bonus/Trailer1-5.wmv` (69-85 s; Trailer5 is a copy of the attract movie), in Locker Room > Bonus >
  Media > Videos (`media\bonusVideo\bonusVideo_list.xml`).

Every movie used to stop after a second or two (#132). The player keeps eight 128 KB reads ahead of
its parser on each of its two file handles and reads one block past the end of the file; it expects
`ERROR_HANDLE_EOF` from that read and treats any other error as a broken stream. The Win32 error
comes from `RtlNtStatusToDosError`, which answered 317 (`ERROR_MR_MID_NOT_FOUND`) for every status.
The parser, still a second or two of video behind its reads, then failed its next refill
(`0x80500001` from `sub_828188E8`), the video decoder reported end of stream, and the player said it
was done. `runtime/kernel/ntstatus.h` now maps the statuses as Windows does (tested by
`tests/ntstatus_test.cpp`). Checked headless against the files decoded with FFmpeg: the boot logos,
the attract movie and trailer 1 play to the end, and their sound matches the soundtrack sample for
sample at a constant offset over the whole movie, so speed and A/V sync are right (the picture
follows the same clock, within a frame or two in screenshots).

## Achievements
The game's 29 achievements (1000 G) come from its own SPA resource: an XDBF blob in the XEX,
named after the title id 464F07DA, at 0x82E00000 in the loaded image (`runtime/kernel/spa.h`
parses it; `tests/spa_test.cpp` checks the parser on hand-built blobs). Only English strings are
in it.

**The player's list** (the overlay and `--achievements`) is the title's own: all 29, at their own
gamerscore (`runtime/kernel/achievement_list.h`, tested by `tests/achievement_list_test.cpp`). From
2026-11-19 to 2026-12-05 it left out the three online ones (Online, On form; Head to Head; Create
and Dominate: 120 G), which couldn't be earned before online play, and rescaled the other 26 to
1000 G; with online play in the game (roadmap phase 12) they are in, at the maintainer's word. The
game awards them in its own match code (Title Update 2's): an Exhibition won online gives Head to
Head and adds one to the count of online wins that Online, On form wants 20 of, a count the game
keeps in its save with the other achievement counters, and a custom team taken online gives Create
and Dominate (first earned here on 2026-12-04). The table is checked against the title's list as it
loads (the same achievements at the same gamerscore); the log says whether it matched:
`[xam] the player's list: 29 (1000 G), the online ones included`.

The game reports an unlock with the XDK's `XUserWriteAchievements` (recompiled as `sub_828F7A30`),
which is `XMsgStartIORequest(0xFB, 0x000B0008, overlapped, {count, X_USER_ACHIEVEMENT*}, 8)`: a
message to XAM's XGI app, not an import of its own. `runtime/kernel/xam_achievements.cpp` handles
it: the first time an id is reported, the log says
`[xam] achievement unlocked: First of Many (10 G)` and the unlock is written to
`game/achievements/464F07DA.txt` (`<id> <unix time>  # name` per line; gitignored with the rest
of `game/`). When a match starts the game reads the list back through
`XamUserCreateAchievementEnumerator` (all 29, with texts), and earned ones carry the "achieved"
flag and their unlock time, as in Xenia, so the game knows they are done.

The game has no achievements screen of its own: on the console that was the system Guide's, and
the game does not even import `XamShowAchievementsUI`. The runtime draws one instead (#101,
`runtime/video/overlay.cpp`). It is **off unless the player turns it on**: `show_achievements=1` in
`settings.ini`, or `--show-achievements 1` for one run (#178). RecompLauncher shows achievements
for players who start the game from it (see "RecompLauncher" below); the setting is for players who
don't. Off, F1 and the Guide button do nothing, and no pop-up comes and no sound plays; unlocks are
recorded all the same, and `--achievements` prints them. The log says which it is:
`[overlay] the game's own achievements list and pop-up are off: show_achievements=1 turns them on`.
With it on:
- **F1**, or the controller's **Guide (PS) button**, opens the achievements list over the game:
  every achievement with its icon (from the SPA), gamerscore, description, and the unlock date of
  the earned ones; secret ones show as "Secret achievement" until earned; totals at the top.
  Up/Down (d-pad, left stick or arrow keys) moves, LB/RB or PgUp/PgDn a page, Home/End, and the
  mouse wheel scrolls; B, Back, Esc, F1 or Guide closes it. While it is open the game sees a neutral
  controller, and the button that closed it stays released for the game until it is let go (the B
  that closes the list was otherwise the game's "back" too). A direction kept held moves again,
  after 0.4 s and then 8 times a second.
- **One achievement in full:** a row has room for one line of the name and one of the description,
  cut with `..`, and some descriptions are longer. A, Enter (not Alt+Enter, which is full screen) or
  a left click on a row opens that achievement on a card over the dimmed list: its large icon, the
  whole name, gamerscore, the unlock date (or "Locked"), and the whole description, wrapped. B,
  Back, Esc, Backspace, A, Enter or any click goes back to the list; Up/Down move to the previous or
  next achievement with the card still open. A secret one that's still locked stays hidden there too.
- **On a Steam Deck** the Guide button is the Steam button. Steam keeps it for its own menu and the
  game never sees the press, and the Deck has no F1 key. The way in is a back grip mapped to F1 in
  the game's Steam Input layout: R4 → keyboard F1, tested in Gaming Mode on 2026-11-17 (#145; README,
  "Steam Deck and other distributions", step 5).
- An unlock shows an "Achievement unlocked" pop-up (icon, name, gamerscore) for 5 s, at the top of
  the screen, or at the bottom of the list when the list is open, with the unlock sound. Several
  unlocks at once take turns, and the pop-up says how many more are waiting (#105).
- The unlock sound is the runtime's own (the console's belonged to the dashboard, not the game): a
  short (0.45 s) bright "pip-pop" synthesized in `runtime/apu/system_sound.h`: a soft B5 pickup,
  then an E6 tone that glides up into pitch over a quiet shimmer. It is in the spirit of the
  console's sound (short, bright, rising) but its own notes and shape. Peak -4.4 dBFS,
  mixed into the front channels of the game's audio output (device and `--audio-dump`).
- The game is turned down 10 dB under the sound (ducking: down over 15 ms, back up over 0.3 s
  after the sound ends, about 0.75 s in all). In play the game runs at about -18 dB RMS and
  reaches -10 dB under a touchdown crowd, which buried the sound when it was simply added on top;
  ducked, it sits 7-8 dB over the game and the mix stays under 0 dBFS.
  `BB_DEBUG_CHIME=<seconds>` plays it at that time in any run, to check it in a dump.
- A sound of your own replaces the chime: put it at `game/sounds/achievement.wav` (any WAV that
  SDL reads; `ffmpeg -i <your file> game/sounds/achievement.wav` converts other formats). It is
  converted to 48 kHz mono and scaled to the chime's peak, and cut at 10 s; the game is ducked under
  it the same way. The log says which
  sound is in use (`[apu] unlock sound: ...`). Like everything under `game/`, it is never committed.
- F12 screenshots include what the overlay shows.
- `--overlay-preview <file.png>[@WxH]` draws the list and a pop-up over a grey backdrop into a PNG
  (default 1920x1080) and exits: the drawing can be checked without a window or a GPU.
  `--overlay-preview-detail` draws the list with the achievement with the longest text open in full
  instead, to check the card's wrapping. `--overlay-preview-keyboard` draws the text-entry panel
  (see "On-screen keyboard").

How it is drawn: on the CPU with SDL3's software renderer (its built-in 8x8 font, scaled by
2/3/4/6 at 720p/1080p/1440p/2160p; icons decoded with `SDL_LoadPNG_IO`), only when what is shown
changes. The presenter then calls `overlay::record` once, after the game's blit and before the
F12 read-back: it copies the new picture into an RGBA8 image when it changed and blits the
visible panels (opaque) onto the swapchain image, in the presenter's own command buffer. Nothing is
created until something is first shown (then one image and one staging buffer the size of the
window), and nothing is recorded while nothing is shown: a hidden overlay costs one atomic load per
present (the unlock counter).

`--achievements` prints the same list in the terminal and exits without starting the game (run it
from the repo root).

### RecompLauncher (Recomp Achievements)
A game started from RecompLauncher reports its unlocks to it (#178), and the launcher does the
rest: its own toast, the game marked Beaten and Mastered on the player's profile, the leaderboards.
The runtime never talks to accounts or servers, only to the launcher that started it. Started any
other way, none of this runs.

- **The channel.** The launcher starts the game with `RL_SESSION` set to a local socket (Linux) or
  a named pipe (Windows), and each side sends one JSON object per line
  ([Recomp Achievements](https://github.com/elripalda/RecompAchievements), `docs/SPEC.md`, version 1).
  `runtime/recomp_achievements.h` and `.cpp` are the runtime's own client for it, written from that
  description with none of the library's code: the library's licence has a clause GPLv3 doesn't
  allow on a linked work.
- **What is sent.** `hello` on connect; `native_list`, the achievements with their id, name,
  description and gamerscore; one `native` with `"earlier": true` for each already earned (the
  launcher keeps those as Casual, so they can't move anyone up a leaderboard); `native` with the
  frame number for each new unlock; `save_loaded` when the game opens a save it has (it writes saves
  with "create always", so an open is a load).
- **The list is the player's**: all 29, the online ones included (until 2026-12-05 the 26 that can
  be earned offline, so Mastered could be reached without online play). An unlock of one outside the
  list is not sent. Their gamerscore is the title's own (1000 G). The launcher turns gamerscore into
  its own points (up to 10 G is 5, up to 30 G is 10, up to 75 G is 25, more is 50): the 29 come to
  515, over the 500 the maintainer first set (the 26 came to 445), which they accepted for the
  online ones (`achievement_list.h`; `tests/achievement_list_test.cpp` checks it). The log has the
  sum: `[xam] RecompLauncher's list: 29 (1000 G, 515 of the launcher's points)`.
- **What is read.** `quiet`: the launcher shows the toast, so the runtime's own pop-up and sound
  stay away even with `show_achievements=1` (the list still opens). The launcher's other messages
  are for memory rules and are ignored.
- **When it goes wrong.** `RL_SESSION` set with nothing behind it, or a launcher that goes away
  mid-game, gets one warning in the log and the game plays on. Unlocks are always written to the
  store first, so the next session reports them as earlier ones.
- **Testing.** `tests/recomp_achievements_test.cpp` checks every line's text, the reading of the
  launcher's lines and a whole session against a socket of its own, without game files.
  `tools/launcher_stand_in.py <the game and its arguments>` plays the launcher's side for a real
  run and prints what the game sends (Linux).
- **Not there yet.** The launcher's side needs Backbreaker listed on recomplauncher.com with its
  list (`{"format": 1, "game": "<its id>", "source": "native", "console": "x360"}`), and Recomp
  Achievements is in alpha with testers: nothing here has been seen in the launcher itself.

The other XGI messages the game sends: `XUserSetContext` (0x000B0006) and `XUserSetPropertyEx`
(0x000B0007) for presence and stats (nothing to do offline), and `XUserReadStats` (0x000B0021),
which is refused as "not signed in to LIVE" (0x80151802, as Xenia). Any other `XMsgStartIORequest`
is reported as done, and every message is logged once. That is no answer for a message whose
caller reads one: `XStringVerify`, which asks LIVE's string service whether a custom team's names
are fit to show (app 0xFC, message 0x0005000C), crashed the game that way, so the XDK's function
linked into the game is replaced (`runtime/kernel/string_verify.cpp`, the update build only) and
every string is fine.

## Frame rate
Windowed runs default to 60 frames a second, twice the console's 30 (#89). `fps=30` in
`game/settings.ini` or `--fps 30` gives the console's rate. Headless runs use 30 unless they are
given `--fps`, so test routes and their frame-numbered screenshots stay as they were. The log says
which applies: `[rt] 60 fps (game/settings.ini)`.

**The guest clock.** The game times its frames with `mftb` (the PowerPC time base) and the
performance frequency (`KeQueryPerformanceFrequency`). XenonRecomp emits `mftb` as the host TSC,
and the runtime used to report the TSC rate as the frequency. Backbreaker's frame timer
(sub_82649BE0, its struct at 0x82CD0138) keeps only the low 32 bits of that frequency. A 4.7 GHz
TSC leaves 405 MHz, so every frame measured 11.6 times too long. The game clock (0x82C7B9D0)
clamps a frame to 1/30 s, so every frame counted as exactly 1/30 s. That was right at 30 fps and
twice the speed at 60, whatever the frame actually took. Now the instruction patch emits `mftb` as
a call to the runtime's `ppcQueryTimeBase()` (`runtime/kernel/system.cpp`), a 50 MHz count, the
console's rate, scaled from the TSC. `KeQueryPerformanceFrequency` says 50 MHz too. A slow frame
now counts as what it took, up to the clamp.

**What makes it 30, and what 60 changes** (`runtime/frame_rate.cpp`):
- *The present interval.* Before each swap, the command stream has the CPU call D3D's
  sub_8241A410 (through an interrupt) with an argument whose bits 8-11 say how many vblanks a
  frame stays up. The game asks for 2 (argument 0x264): 30 fps on the 60 Hz vblank. At 60 it gets
  1. The log shows each new argument the game passes (`[gpu] swap argument 00000264: present
  interval 1 (the game asks for 2)`). Through the route and a match, it never changes.
- *The gameplay tick.* The game object (constructed by sub_82274628) runs the simulation in fixed
  steps. Each frame adds the game clock's time to an accumulator (+168) and runs one step for each
  +172 in it, 1/30 s. At 60 frames a second, every step would be drawn twice. At 60 the step is
  1/60 s. PhysX is set to take 1/60 s substeps (`NxScene::setTiming`, maximum 6), so it now does
  one per step instead of two.

Measured over the Exhibition route at 60: 60 PhysX steps a second of 1/60 s each, adding up to
1.000 s of game time per second, as at 30. A frame that runs late (the game clock's time above
1/60 s) gets two steps, so a dip below 60 fps keeps the game's speed.

**Below 30 fps.** The game clock's advance (sub_823F8F68, once a frame) counts a frame as at most
1/30 s. On the console that kept a slow frame to one step, and the game ran in slow motion below 30
fps: the Deck at 26 fps played at 87% speed (#146). Online, a slow host slowed the match for both
players. Now a frame counts its own time up to 1/15 s, so a frame that took two steps' time gets two
(four at 60), and the game keeps its speed down to 15 fps. 1/15 s keeps a slow frame to two steps,
so a machine slow because of the steps themselves doesn't fall further behind with each frame. A
step still sees the tick as its time: before each one the match update (sub_82277110) sets the
clock's delta to the tick, and puts the frame's back after the last. Code outside the steps (the
camera, animation, the menus) reads the frame's time from the clock (sub_823F8EC0, called from 430
places), so it keeps the same speed. The clock's advance also smooths a value toward a target by the
frame's time (the floats at 0x829DD62C), and that is worked out again with the frame's own time. The
log says so the first time: `[game] a frame took 48.2 ms: the game clock counts it as 48.2 ms, not
the console's 33.3`. `--console-frame-clamp` keeps the console's way, and so does an online session,
on both machines: the game that joined isn't made for a host's frame of more than two steps (1/30 s
at 60 steps a second), and crashed playing them back. So below 30 frames a second a slow host slows
the match for both players again, as on the console; the log says so once a session (`[game] a frame
took 41.0 ms in an online session: the game clock counts it as the console's 33.3 ms`). A test can
make every frame slow with `BB_TEST_PRESENT_INTERVAL=3` (20 fps) or `4` (15).

**Online sessions step at 60** on both machines, whatever the setting: from the moment one is made
or joined until it is deleted, the game object's tick is 1/60 s, and the player's own after. The
tick is read every frame, so the change takes effect at the next one. The swap keeps the
player's interval: the simulation runs on the game clock, not on the swaps, so at 30 frames a
second each frame takes two steps and the game keeps its speed. Sessions stepped at 30 until
2026-12-04. Why one rate for both: docs/multiplayer.md, "How a match is played over the network".

Code that counts ticks rather than time runs twice as fast at 60. Tackle Alley's between-attempts
sequence raced a time-based fade that way and never finished (#139, fixed: "Fixes to the game's own
code"). Not covered yet: other code with its own idea of 30 Hz. The constant 1/30 (0x8200E744) is
read in 33 functions: the clock's clamp, the game object's tick, defaults and rates. Apart from
the clock's, none was found clamping the frame's time. One forces 1/30 into an update in
sub_82277110 while the byte 0x82C75097 is set. The code only ever clears that byte and nothing
points at it, so it looks unused, and it was 0 throughout the route and a play-test. Above 60
fps would need a faster guest vblank (`runtime/gpu/`, 60 Hz) and a matching tick.

**Speed** (#146, `runtime/gpu/frame_stats.h`). Because the game clock clamps a frame to 1/30 s, a
frame that takes longer loses game time: one 50 ms frame loses 17 ms, and the game plays in slow
motion. A second can do that and still count 29 or 30 frames. So each second also reports:
- the longest gap between two of the game's swaps;
- the game's speed, game time over real time: each gap of dt advances the game by min(dt, 1/30 s).
  A gap still open when the second closes counts toward that second, so a freeze shows in every
  second it lasts.

It's an estimate from the swaps' host times. The game measures its frames with its own timer, which
runs at the same pace, so the two agree while frames are steady. A loading screen that stops drawing
reads as slow too. Both numbers end the `[gpu]` status line (`longest frame 52 ms, speed 94%`).
`tools/fps_report.py` sums the game time lost and lists the slow seconds that aren't fps dips.

**The fps readout.** `show_fps=1` in `settings.ini` (or `--show-fps 1` for one run) shows the game's
frames, speed and longest frame over the last second in the top-left corner of the window, and turns
the speed gold below 98%. It's the number to watch on a Steam Deck. Its performance overlay counts
the window's presents, and the presenter presents on every vsync, showing the last picture again
when the game hasn't finished a new one. So under Steam's 30 fps limit that overlay reads 30 even
while the game slows down. The readout is drawn by the overlay (`runtime/video/overlay.cpp`) and
hidden while the achievements list is open. It redraws once a second and then uploads only its own
rectangle. Windowed runs only. `--overlay-preview` draws it with sample numbers when it's on.

## On-screen keyboard
#186. My Teams asks the console for its on-screen keyboard (`XamShowKeyboardUI`) to name a custom team,
its city and the city's abbreviation: for the first two as soon as a new team's editor opens, and
again whenever A is pressed on one of the three fields. Without an answer nothing happened, so A
on those fields seemed to do nothing. The runtime answers in two ways
(`runtime/kernel/xam_keyboard.cpp`):
- **In a window** the overlay shows a text-entry panel (`runtime/video/overlay.cpp`, the keys and
  the text in `runtime/video/text_entry.h`, tested by `tests/text_entry_test.cpp`): the game's
  title for the field, the text so far with how many characters the game allows, and a grid of
  keys. Type on a keyboard (Backspace deletes, Enter confirms, Esc cancels), or use the controller:
  d-pad or left stick to move over the keys, A to press one, X deletes, Y is a space, a left stick
  click switches between capitals and small letters, Start confirms, B or Back cancels. The call
  returns `ERROR_IO_PENDING` and its `XOVERLAPPED` completes with the text in the game's buffer, or
  with `ERROR_CANCELLED`, which leaves the field as it was. The game sees a neutral controller
  meanwhile, as under the achievements list. The game shows these three fields in capitals whatever
  the case typed.
- **Headless**, or with `--keyboard-text <text>` in any run, the call completes at once and the
  panel is never shown: with that text, or without the option with the text the game offered
  ("MY TEAM", "MY CITY"). The log has each request and its answer (`[xam] keyboard "TEAM NAME"
  (flags 1, 14 characters): ...`). `--keyboard-text` also answers what the runtime asks in the
  same panel (a friend code, a report after a crash), at once; without it a headless run is
  not asked those.
- The panel's font is the overlay's (printable ASCII): a character outside it, typed on a keyboard,
  is kept in the text and shows as `?` in the panel.
- `--overlay-preview-keyboard <file.png>[@WxH]` draws the panel into a PNG and exits.
- Checked on the PC on 2026-11-24: headless with `--keyboard-text`, the team's name and city show
  the text and the abbreviation its first three letters; in a window (under `gamescope --backend
  headless`) with scripted presses, deleting "MY TEAM", picking O, W, L from the grid and Start
  names the team OWL, and B on the city's panel leaves "MY CITY". Both on a build that also had
  the jump table fix of #186.

## Fixes to the game's own code
- Tackle Alley at 60 fps (`runtime/tackle_alley.cpp`, #139): after a tackle the next attempt never
  started (the player stood still, the clock frozen). The between-attempts stage (43) starts a
  0.25 s fade to black, and Tackle Alley sets up the next attempt when that fade has finished,
  while still in stage 43. Meanwhile the play-flow state machine (sub_8215B710) steps one state a
  tick and requests the next stage after about 14 ticks: 0.47 s at 30 fps, but 0.23 s at 60, before
  the fade is done. Its fade back in then cuts the fade to black off, and the attempt is never set
  up. The play flow now waits in that state (64) while the fade to black runs in stage 43, which
  restores the order the console's timing gave; at 30 fps it never has to.
- A play's player slots (`runtime/play_lock.cpp`): a play builds its list of 11 player slots on
  first use under the play lock (`sub_82323D28`), and the render thread does that when it looks a
  play up to draw the route display. The drill set-up in `sub_8236E8D0` has the same build inlined
  without the lock, so on a Training Camp retry both threads could build the same play: 22 slots,
  and `sub_823DBCD0` crashed handing out the team's 11 players (a read at guest 0x0000FB00, most
  passing-drill retries). That one build now takes the play lock too and checks the play's "built"
  flag inside it.

## Controllers
Controllers are read through SDL3 (a DualSense's Cross/Circle/Square/Triangle are A/B/X/Y,
Create/Options are Back/Start). They are users 0-3: at start in the order SDL lists them, and the
first controller to press a button becomes user 0, the only one signed in to the player's
profile, so the profile and saves go with the controller the player picked up. Before 2026-12-04
user 0 was always the first SDL listed, and Start on another at the title screen made the game
say that no profile was signed in (#110). A controller keeps its user while it stays connected;
one that connects takes the lowest free user (`runtime/hid/user_slots.h`). The log shows `[hid]
controller on user 0: ...` when one is found, and a line when the first press moves one to user 0. On KDE Plasma 6.7+, turn off System
Settings -> Game Controller -> pointer navigation, or the stick also moves the mouse.

## Scripted input
`--press "start@12,a@20,down@24.5"` presses each button that many seconds after launch (held
150 ms), reported as pad state and as keystrokes, added to any real controller on user 0. A press
that begins while the overlay has the controllers (the achievements list, the keyboard panel) goes
to the overlay instead, and the log says so (`scripted press: a (the overlay's)`). Routes
count on the title screen about 4 s after launch: headless runs skip the two boot logo movies
(about 21 s) unless given `--skip-intro 0` (see "Movies").
Buttons: a b x y start back up down left right lb rb lt rt ls rs (`lt`/`rt` pull the trigger fully
for the hold). Example that gets past the title
screen to the main menu: `--press "a@20,a@26"`. Sticks: `ls_` or `rs_` plus `left`, `right`, `up`
or `down`, as `stick@seconds[:duration]` - full deflection of that axis for the duration (150 ms
by default), then released; reported as pad state only (no stick keystrokes). The kickoff of the
Exhibition route: `rs_down@196:1.0,rs_up@197:0.3` pulls the right stick back and pushes it forward.

**Which pad.** Every item goes to pad 0 (user 0) unless it names another pad first, so
`--press "a@20,2:a@22"` presses A on pad 0 at 20 s and on pad 2 at 22 s, on one clock. The pad is
one digit, 0-3, the four controllers the runtime reads - one character, so `00:b@2` is refused and
not read as pad 0 - and a stick's duration colon comes after the
`@`, so `2:ls_up@196:1.0` is pad 2's left stick held up for a second. A pad a script names is
reported to the game as a connected controller, with no real one behind it - which is how a headless
run gets a second pad for local multiplayer (#110) - and its keystrokes carry that user index. The
log line says what was scripted and for which pads:
`[hid] scripted 17 button presses, 2 stick holds on pad(s) 0,1`.

**Two pads, into a local match** (#110). The route that gets two players to a kickoff:

    --press "a@20,a@26,1:left@33,a@40,a@52,1:a@56,a@70,a@85,a@100,a@115,a@126,1:a@132,a@142,1:a@148" --screenshot-at 34,42,58,72,105,130,150

Pad 0 works the menus. `1:left@33` is pad 1 joining, on the controls/side screen - that screen takes
the d-pad and the stick from a second pad, not A or Start, and the words under the pads change from
"1 PLAYER" to "2 PLAYER COMPETITIVE" (a stick hold there reads "2 PLAYER CO-OPERATIVE", both pads on
one team). Pad 0 is HOME and pad 1 AWAY: `a@52` puts READY under HOME, then team and stadium
selection, `a@115` starts the match, and the coin toss screen is headed "PLAYER 2 ... PLAYER 1".
In play each pad drives its own team: adding `1:right@154,1:down@157` moves and pages only the AWAY
team's play sheet (to 2/2) and leaves pad 0's sheet where it was.

`--fixed-seed` gives a run the same random numbers as every other run with the flag (#71), so a
route's coin toss, wind, weather and loading screens come out the same. For test runs only.
- Most of the game's randomness comes from one generator (multiply-with-carry, state at
  `0x82CC5430`), which the game seeds from the wall clock and re-seeds when a match loads. A fixed
  seed alone doesn't help: it is drawn about 10,000 times a second, much of it once per frame and
  from up to five threads, so how many draws come before the toss depends on timing. Under the flag
  every call site gets its own stream instead (`runtime/fixed_seed.cpp`), and the re-seed restarts
  them all. A one-off pick such as the toss gets the first number of its own stream, however long
  the menus took.
- The C runtime's `rand()`, seeded with `time()` and `GetTickCount()` at startup, gets the same
  seeds: the guest date starts at 2010-07-01 12:00:00.5 UTC, and the boot clock holds at 0 for its
  first second.
- Still different between runs: whatever depends on frame timing or on the frame a press lands on,
  such as physics and how a play unfolds.

## GPU frame capture
`./build/backbreaker --capture-frame 1200` (or a list: `--capture-frame 300,1200,2400`) records the
frame ending with that swap into `captures/frame_N/` (gitignored). `--capture-at S[,S...]` takes
seconds since launch instead, like `--screenshot-at`; the folder is still `frame_N`, and the log
says which (`[capture] --capture-at 230: frame 6512`). In the window, **F10** captures
a frame right after the press (the log names its folder), for a moment that is hard to reach by
frame number:
- `summary.txt` - draw count, primitive types, shaders used, render-target setups, textures
  (format, dimension, size, tiling), distinct pipeline states (fixed-function state per draw,
  with draw counts), PM4 packet histogram
- `draws.txt` - every draw: packet, current vertex/pixel shader, the decoded draw state
  (`runtime/gpu/state.cpp`: primitive and indices, EDRAM mode, render targets with formats, tile
  bases, write masks and blending, depth/stencil, rasterizer, alpha test, viewport, scissor,
  shader setup), then the raw registers changed since the previous draw (named from Xenia's
  register table), the ALU constants that changed, as floats (`vs c12 = (...)`, `ps c38 = (...)`),
  and the bound texture fetch constants; shader loads are listed in order. Each texture line ends
  with what guest memory holds at its address (`data: N/M nonzero, fnv <hash>, first bytes <hex>`,
  over the first 256 KB): a texture the game renders on the GPU and reads back, or never fills,
  shows as all zeros or as the same pattern every frame
- `registers_start.txt` - non-zero GPU registers at the start of the frame
- `shaders/vs_*.bin`, `shaders/ps_*.bin` - shader microcode used in the frame (big-endian dwords)

`--dump-shaders` writes every unique shader the game loads during a run to `captures/shaders/`.

To compare two of those folders: `python3 -I tools/capture_diff.py captures/frame_1006
captures/frame_1026` (issue #79). It prints only the parts that moved - the counts, the sets of
render targets, textures, pipeline states and shaders (including whether the microcode behind a
shader name matches the bytes the name hashes to), the EDRAM copy list, the frame-start registers,
and the draw sequence - and stays silent about the parts that did not. What moved is what changed
in what the renderer asked for: a pipeline state only `summary.txt` records, a texture the frame
stopped sampling, one shader's microcode, one uniform, one draw's blending.

Two frames of the same scene differ in things that say nothing about what was drawn, so by default
it ignores the draw numbers (`draw 133` in `draws.txt`), the raw register deltas, and the base
addresses in the index-buffer pointer and in the texture lines; `--raw` puts those back when where
something was allocated is the thing being chased. Two of the things printed among those register
deltas are not registers, and stay in either way: the shader constants (`vs c4 = (...)` is a
uniform, and it says where an object stands and what colour it is) and the textures, which are
compared as what they are - format, dimension, size, tiling - rather than the address they were
uploaded to. Two things there are left with the deltas: the `(N ALU constant dwords changed)`
marker, which counts what moved since the draw *before* this one and so changes when that draw
changes; and the vertex fetch constants, whose `data=` hash is taken, by design, over the first
64 KB at the address rather than over the vertices the draw reads, so it moves between two frames
of a still picture. `--raw` prints both as written. Draws line up on what
they are rather than on exact text, so a draw whose blending changed is printed as that one field,
and one extra draw is printed as one insertion instead of the rest of the frame having changed.
`--brief` names what moved without printing the draw blocks, `--max N` caps the items per section,
`--fields N` the changed fields of one draw, `--all` shows the sections that match too.

Exit status is 0 if the frames agree, 1 if they differ, 2 if a folder is not a capture, so a bisect
can be driven by it: capture the same frame on two builds and compare the folders (the `built from`
line each capture's summary starts with is shown in the header and never counted as a difference). A capture that
contradicts its own files (a `draws.txt` short of the draw count in `summary.txt`, a shader list
that does not match `shaders/`) is reported as a problem instead of being trusted, and a section of
`summary.txt` this script does not read is reported rather than skipped, so a capture from a newer
runtime cannot hide a difference. Those rules are checked by `tests/test_capture_diff.py` against
the small capture pairs in `tests/data/`, which CI runs.

## Which effect a captured shader came from
`python3 tools/shader_effects.py captures/frame_1006` (or single `.bin` files) answers that
question, which a capture cannot answer by itself: it names a shader only by a hash of its
microcode. The answers come from the game's shader pack, `PackedOutputX360.pkh` (index) +
`PackedOutputX360.pkd` (data) under `game/disc/packedfilesx360/` - so it needs the extracted
game files, which are gitignored and therefore not in CI. 2035 entries, 57 of them `.fx360`
effect files, the units the renderer names (`player_highlight.fx360`, `bb_ball.fx360`);
`--effects` lists them and `--extract DIR` writes them out (game data, never commit it).

Over the 173 distinct shaders in the captures here (84 pixel, 89 vertex), 82 pixel shaders sit
verbatim inside one effect, at a byte offset partway into the entry, and 2 are in the pack
nowhere. No captured vertex shader matches its pack copy byte for byte: the tool instead reports
the longest unbroken run of dwords it shares with an effect as `[partial]` (`96/126 dwords
agree: shader 30-125 is pack 559-654`), which is a shortlist rather than an answer. That shader
shares 96 dwords with `bb_satin` and 94 with `bb_cloth`, `bb_foam`, `bb_leather` and
`bb_armour_leather`, because those effects ship the same vertex shader; the difference in
agreement is only how far each effect's copy was relinked, which says nothing about which of
them drew the triangle, so the line names the effects it cannot separate with their counts
(`4 more within 10 dwords: bb_armour_leather.fx360 94, bb_cloth.fx360 94, ...`) instead of
picking one. 12 of the 62 partial vertex shaders read like that. Agreement runs 50-88% of the
shader's dwords (median 71%), and where there is a run it ends where the captured microcode does
and starts partway into it (anywhere from dword 12 to 93): the capture holds extra dwords in
front of the pack's copy, and the tool says so on the line.

The other 27 vertex shaders name no effect, and the report says how much they agree with
anything in the pack rather than leaving that out: 21 share 9 dwords with some effect (the
prologue they have in common) and nothing more, 3 share 5, one shares nothing, and 2 agree over
12 of their 30 dwords - that clears `--near 12` but is less than half the shader, and the line
says which of the two cuts it failed (`shorter than half of the 30 dwords it is`) because
"below --near" would be false. So the `--near` threshold is not what leaves 25 of the 27
unnamed; there is a clean gap, and nothing sits just under it.

Exit status is 0 when every shader was found, 1 when some were not, 2 for a missing pack or a
bad input, so it can gate a check.

## Renderer debug aids
Environment variables for chasing a wrong picture (`runtime/gpu/debug_aids.cpp`, issue #40). Each
is off unless set, they're read once, and their log lines start with `[debug]`. Shader hashes are
the ones in a capture's `draws.txt` (`ps=...`); addresses are hex, physical or in any of the
A0/C0/E0000000 views.
- `BB_DEBUG_PS=<hash>[,<hash>...]` paints those pixel shaders' color 0 in a flat color, by position
  in the list: magenta, cyan, yellow, green, red, blue, white, orange. A hash can be shortened to
  its first hex digits (`2bf5593d`). A draw that shows up in the screenshot in its color is that
  shader's; one that stays hidden is covered, clipped or not drawn.
- `BB_DEBUG_EXPR=<GLSL vec4>` (with `BB_DEBUG_PS`) outputs that expression instead, to look at one
  value: `vec4(r[4].xyz, 1.0)` (a temporary register), `vec4(psc.c[38].xyz, 1.0)` (a constant).
  The names are the translator's (`xenos-translate` prints a shader's GLSL).
- `BB_DEBUG_DUMP=<address>` also saves the 8_8_8_8 resolve image at that address on `--screenshot`
  and `--screenshot-at` frames, as `screenshots/resolve_<address>_<frame>.png`, and logs its channel means (an image that
  is all transparent black, for example, shows as `A 0.000`). The PNG is in the image's own channel
  order; the log says when the guest reads it with red and blue swapped.
- `BB_DEBUG_WATCH=<address>[,<frames>]` hashes the 256 KB there at every swap and logs each frame
  where it changed (nonzero bytes, first bytes). It logs every resolve whose destination overlaps
  those 256 KB as it happens. With each change it also lists the resolves of the last `<frames>`
  frames (default 30) wherever they went, one line per destination, largest first (top 16), since
  the CPU may copy or compress a resolve into the watched range: the field lightmap in issue #45 was
  resolved to 08B14000 and compressed to 05DC5000.
- `BB_DEBUG_RESOLVE_CHECK=1` checks the resolve-image check (below) against a hash of the image's
  whole memory, every time one is looked up. It logs each case once per address: a change that the
  sampled fingerprint alone would have missed (#114), a write that left the bytes the same (the
  image is dropped anyway), or a change that was missed and the image kept (a bug). Slow: it hashes
  every resolve image the game samples, every frame.

## GPU fences
The game learns how far the GPU has got from fences: `EVENT_WRITE_SHD` packets that write a value
to memory, D3D's scratch registers, and the ring's read pointer. On the console the command
processor writes them when the GPU reaches them. The runtime does the same (issue #73): the
renderer counts its submits on a Vulkan timeline semaphore, each pending GPU write (resolve
writebacks, memory export) carries the submit that makes it, and a fence written after pending
writes is queued with that submit instead of stopping the command processor. Once the GPU has
finished it, the pending writes are copied to guest memory and then the fence is written, in
order. The command processor applies finished ones between packets, while it waits in
`WAIT_REG_MEM` (the game may be waiting for one of them) and while the ring is idle. Everything
else the guest can see a GPU result through (`MEM_WRITE`, `REG_TO_MEM`, `COND_WRITE`,
`EVENT_WRITE_EXT`, interrupts) still waits for all of it first. The renderer also submits its
work in pieces as it records (after resolves and memory export draws, and before the command
processor waits for the game), so the GPU runs while the CPU records instead of after it. Without
timeline semaphores (a log line says so) the command processor waits at every fence instead.

## Memory export's two ways
Memory export draws (the game skins its players on the GPU and reads the result back) and resolve
writebacks write into guest memory. The renderer has two ways to get them there
(`importGuestMemory()` and `createExportBuffer()` in `runtime/gpu/renderer.cpp`):

- **Import:** guest physical memory, all 512 MB, is handed to the driver as one Vulkan buffer
  (`VK_EXT_external_memory_host`), and the GPU writes it directly. AMD's and NVIDIA's Windows
  drivers take it. The log says `guest physical memory imported (512 MB) for memory export`.
- **Staging:** a 512 MB buffer of the renderer's own; the ranges a draw touches are copied in before
  it and out after. RADV refuses the import, so Linux on a Radeon and the Steam Deck have always
  run this way. The log says `using a staging buffer for memory export`.

`memory_export=staging` in `settings.ini` (or `--memory-export staging` for one run) chooses the
staging buffer where the import would work; `import` and `auto` (the default) import where the
driver takes it.

### Through video memory on NVIDIA
Both buffers are system memory, and on NVIDIA a vertex shader's stores into system memory are slow
(#185). Measured as GPU time per memory export draw, each writing about 55 KB, 132 of them a frame:

| Card | Stores into the guest memory buffer | Stores into video memory |
| --- | --- | --- |
| Radeon RX 9070 XT (RADV, staging) | 4.8 us | 6.2 us with the copy |
| RTX 3070 (Windows, import or staging) | 146 us | not measured |
| A10G (Linux, driver 595.99, import) | 307 us | 8 us; 20 us with the copy |

So with `memory_export=auto` on an NVIDIA card, export shaders store into a third buffer, in video
memory and as large as guest memory so that addresses stay offsets (`g_exportMirror`, 512 MB), and
the barrier that follows a run of export draws comes with one `vkCmdCopyBuffer` of the run's ranges
into the guest memory buffer, imported or staging. The log says `memory export through video
memory (an NVIDIA card)`. On the A10G in 60 fps mode, a frame's export draws went from 38 ms of
GPU time to 2.2-2.7 ms, and the match from 19 fps to between 47 and 60 at resolution scale 1
(medians of runs on a 4-core machine whose GPU is then idle half the time). `memory_export=import` or `staging` keeps the stores going straight into that buffer on
every card, to compare; `BB_EXPORT_MIRROR=1` turns the video memory buffer on for any card and `0`
off.

The copy carries whole ranges, so this relies on an export draw writing every word of its streams.
This game's do: `BB_EXPORT_COVERAGE=1` (staging buffer only; one GPU wait per export draw, so very
slow) fills each range with a pattern before the draw and logs what is left of it afterwards, and
found none in 280,000 draws of the test route. Run it again if export draws ever look wrong in a
scene the route doesn't reach.

To compare ways on one machine, run a match with timing reports on each and read `draw (no
attachments: memory export)` in the `GPU time` lines: milliseconds, then the number of runs.

## Renderer performance line
`timing_reports=1` in `settings.ini` (or `--timing-reports 1` for one run) turns on everything in
this section that a performance report needs: what `BB_PERF=1`, `BB_CP_TIME=1` and `BB_GPU_TIME=1`
do, which a player on Windows has no easy way to set (#185; `runtime/timing_reports.h`). The
variables still work, alone or with the setting, and `BB_GPU_TIME=2` or `3` keeps its extra detail.
The log grows by a few lines a second with it on, so a player's report (the log's last 2 MiB) holds
fewer minutes: a few minutes of play with part of a match is the report to ask for.

`BB_PERF=1` adds one `[perf]` line per second (issue #73) that says where the renderer's time went:
swaps and draws, the CPU time of the command processor thread (which also runs the renderer) and
how much of it was spent polling in `WAIT_REG_MEM`, i.e. waiting for the game rather than working,
GPU waits and flushes, texture bytes hashed and the time it took, texture uploads, resolves and
writebacks, memory export draws (and how many waited for the GPU), syncs that had pending writes,
GPU vertex copies and draws recorded again after a sync, index and vertex copies reused (see
"Renderer"), and the write watch: texture checks answered without reading, write faults and pages
watched. Pair it with `tools/fps_report.py` on the same log for the fps side.

A second line covers the geometry cache (#146, see "Renderer"):
- hits, with their bytes, and new copies into the cache;
- copies moved forward in the ring, because they were too far behind;
- cached copies found written, which are then dropped;
- copies that didn't fit the frame's ring budget and went to the frame's part instead;
- how many vertex and index ranges it is tracking, and the megabytes written through the ring;
- with `BB_GEOM_CHECK=1`, how many cached copies it handed out that differed from guest memory.

`BB_CP_TIME=1` (with `BB_PERF=1`) adds a line with the command processor thread's time in draws,
split by step: setup, constants, indices, vertices, textures, EDRAM sync, pass and recording, and
memory export and after, with the bytes each copied into the upload buffer (#121). In heavy frames
that thread, not the GPU, decides whether a frame is ready by the next vblank: the game's present
waits for the GPU to drain, then for the vblank, so the CP's work per frame plus that drain has to
fit in 16.7 ms.

`BB_GPU_TIME=1` (with `BB_PERF=1`) adds where the GPU's time went (issue #121). The renderer writes
a Vulkan timestamp each time the kind of work it records changes, and reads them back once the
frame's GPU work is done. The time from one timestamp to the next is charged to the kind of work
that started at the first, so one more line a second gives:
- busy time;
- "between submits": time the GPU spent between two command buffers, idle or running the
  presenter's work;
- passes, full barriers and EDRAM transfers (and their tiles);
- milliseconds and stretches per kind: draws by pass (named by their attachments: format/guest
  format, pitch, MSAA, base tile), EDRAM transfers, resolve copies, MSAA resolves, depth
  resolves, writebacks, resolve clears, texture uploads, depth packing, vertex copies.

Every layout change is a full barrier, so the GPU runs these kinds one after another and the split
is close to what each costs. `BB_GPU_TIME=2` splits EDRAM transfers by source and destination
target, and `BB_GPU_TIME=3` also splits draws by pixel shader, blending and primitive type. Both
add a `calls by kind` line with how many of each there were, with their tiles or indices.

## Thread timing and hitch reports
`BB_PERF=1` also times every thread (#146; `runtime/debug/thread_times.cpp`, logic in
`thread_times_core.h`). `BB_THREAD_TIMES=0` turns that part off.
- **Why:** on the Steam Deck the remaining slow moments are single long frames, and the renderer's
  own lines couldn't say what the game's threads were doing during them.

What it measures:
- **From the kernel,** every 20 ms, for every thread: time on a CPU, and time runnable but waiting
  for one (`/proc/self/task/<tid>/schedstat`). Waiting for a core is what too few cores look like.
- **From the runtime:** each thread's wall-clock time inside the calls that block or spin, by kind:
  - guest waits (the four wait imports), sleeps (`KeDelayExecutionThread`), file opens and reads;
  - spinning on a held critical section (`RtlEnterCriticalSection` spins with `sched_yield`);
  - write-watch faults (the handler's part only; the kernel's share of a fault isn't seen);
  - the command processor polling `WAIT_REG_MEM`;
  - **the GPU fence spin:** D3D's wait for the GPU, `sub_8240F1B8`. It reads the fence and spins
    in `sub_82419CB0`, whose delay hints (`db16cyc`) are recompiled to nothing.
  - For each kind, the longest call and its guest caller are kept.
- **Thread names:** the threads carry them (`bb-gpu-cp`, `bb-vblank`, `bb-audio`, `bb-timestamp`,
  `bb-g<N>` for guest thread N), so `top -H` tells them apart. The names are set without
  `BB_PERF` too. Reports also use the game's own names ("Pool thread 0", "RenderThread",
  "Morpheme Update 2", "File-System thread").

What it prints:
- **`[hitch]`:** a report for every frame of 80 ms or more, measured over the 20 ms snapshots
  just around it:
  - a header with how many cores were busy, and the total time threads waited for a core;
  - a line for the game's main thread (guest 1), the command processor, and any thread that was
    busy for a tenth of the frame, waited for a core, read files, spun on a lock or faulted 50
    times. Each line gives CPU time, time waiting for a core, the time inside each kind of call,
    and the time outside them.
- **`[perf]   threads:`** each second: the same for the second, in short.
- **What the game's main thread ran.** Each `[hitch]` report also gives:
  - guest 1's stacks: the share of samples in the GPU fence spin, then its commonest stacks, innermost
    first. Each stack starts with the import or runtime function it stopped in, if any, such as
    `[MmAllocatePhysicalMemoryEx]` or `[__mprotect]`, followed by up to four recompiled
    functions (`sub_...`);
  - guest 1's functions: the recompiled functions on its stack in the most samples outside the
    fence spin, whole calls included. The main loop's outer frames are in all of them.
- **How the sampling works:** a timer on guest 1's own CPU-time clock signals it every 2 ms of CPU
  it uses, so a waiting thread isn't interrupted. The handler records the host return addresses in
  a ring of the last ~20 s, and a report symbolizes the samples of its window (`dladdr`, as
  `--sample-threads` does).
  - **Switches:** `BB_THREAD_STACKS=0` turns the sampling off, and `BB_HITCH_MS=<ms>` (at least 20)
    reports shorter frames than 80 ms, for a faster machine where the same work takes less time.
- **Why the main thread:** on the Deck the hitches in play are bursts of the game's main thread
  working through the whole frame, roughly once a play, while the other threads wait for it.

What it showed on the PC (Exhibition route, 30 fps, match seconds):
- The game's main thread spends about 950 ms a second in the GPU fence spin, and the command
  processor about 930 ms polling for the game.
- So at 30 fps two cores spin nearly all the time, each waiting for the other until the next
  vblank. With 16 hardware threads that costs the others about 30 ms a second of waiting for a core.

The Steam Deck has 8 hardware threads; its log is what tells whether this matters there.

What it costs, on the PC's route (`BB_THREAD_TIMES=0` against on, back to back):
- the sampler thread used about 1 ms of CPU a second;
- frames rendered were 4,724 against 4,703, and the command processor's work 4.5 against 4.8 ms a
  frame, both within run-to-run noise.

## Texture write watch
Finding out whether a texture changed used to mean reading all of its bytes every frame it was
used: 1.3 GB a second in a match, about a third of the renderer's time (issue #73). Now, before the
renderer reads a texture's guest memory, it write-protects those pages (`mem::watch`,
`runtime/memory.cpp`), in all three physical views (0xA0000000, 0xC0000000, 0xE0000000), since
any of them can write the same RAM. A write afterwards - by the game, a file read, the GPU results
the runtime copies back - faults once: the SIGSEGV hook in `main.cpp` stamps the page with the next
value of a global counter and makes it writable again, and the store is retried. A texture is
unchanged if every page it reads is still protected and carries a stamp older than the one taken
when the renderer last read it; the stamps keep two textures that share a page apart. File reads
into physical memory go through a host buffer (`mem::readFile`), because `pread` into a
protected page would fail with EFAULT instead of faulting. A texture that changed four times in a
row (a movie frame, an image the CPU draws) is left unwatched for 300 frames and hashed every frame
instead, so it does not fault on every write. The geometry cache (#146, see "Renderer") watches the
indices and vertices that stay the same the same way. Each protected run splits a memory mapping,
and Linux limits a process's mappings (`vm.max_map_count`, 65,530 on some distributions). In a match
the game holds about 1,500, so it's far from the limit. If `mprotect` fails anyway, the watch says so
once and stops protecting, and pages it couldn't protect never read as unchanged.
`tests/memory_watch_test.cpp` checks all of this on
the real memory layout, including the race between a fault and the renderer re-protecting a page.

Resolve images use the same watch (#63, #114, #119). A texture at a resolve destination samples
the resolve image (render to texture), but the game can load something else into that memory later:
in a match, the pause menu's Controls screen loads its controller picture where the team-coloured
jersey font was rendered. #65's check is a fingerprint, 256 bytes at the start of each of the first
16 pages, taken after each resolve (or once its writeback has landed). The new picture could match it
by chance, since both images are mostly empty, so the font sheet stayed in some sessions (#114). So
a lookup also watches a *stale* image: once its last resolve is 30 frames ago, its pages are
protected, all but a last one that another allocation may share. A later lookup that finds one of
them written drops the image, and the texture reads the guest's memory. Images resolved (nearly)
every frame are never watched: they are new each time, and a write fault costs the game's thread
about 90 µs. Watching every image used as a texture (#117) took 4,800 faults a second in a menu and
caused dips to 40 fps in matches at 60 fps (#119). The jersey font sheet is rendered once, when the
match loads. Like a texture that keeps changing, an image whose memory the game writes between one
resolve and the next, four times in a row, goes back to the fingerprint for 300 frames, then 600,
and so on. `release()`, used when a writeback lands over watched pages, unprotects runs of pages
with one `mprotect` per view instead of one per page.

## Shader disassembler
`./build/xenos-disasm captures/shaders` (files or directories, searched recursively) prints a
listing of each shader - control flow, vertex/texture fetches, paired vector+scalar ALU
instructions, exports - followed by a coverage summary (which opcodes, export targets, vertex
formats, texture dimensions and features appear, and how often). `--quiet` prints only the
summary. Texture fetches show the filters an instruction sets itself (`mag=`, `min=`, `mip=`,
`aniso=`); ones left to the fetch constant aren't printed (none of the match's shaders set any).
The decoder (`runtime/gpu/ucode.h`) follows Xenia's `ucode.h`/`shader_translator.cc` (BSD) and
will be shared with the shader translator.

## Shader translator
`runtime/gpu/shader_translator.cpp` translates Xenos microcode to GLSL 4.50 for Vulkan (resource
layout documented in `shader_translator.h`: guest memory as a storage buffer for vertex fetch,
float/bool/loop/fetch constants as uniform buffers, one texture binding per fetch slot, 16 vec4
interpolators). Check it over a shader dump:

    ./build/xenos-translate /tmp/glsl captures/shaders
    for f in /tmp/glsl/*; do glslc --target-env=vulkan1.3 -o "$f.spv" "$f" && spirv-val "$f.spv"; done

Unsupported features (loops, calls, LOD/gradient fetch ops)
make translation fail with a reason instead of producing wrong code.

**Centroid interpolation** (#166). With MSAA, the game chooses per interpolator whether a pixel
that a primitive only partly covers interpolates at the pixel's center or at the centroid of its
covered samples: `SQ_CONTEXT_MISC` `sc_sample_cntl` (centroids only, centers only, or per
interpolator) and `SQ_INTERPOLATOR_CNTL` `sampling_pattern` (a bit per interpolator, 0 = centroid).
The renderer works the set out as Xenia does (`xenos::GetInterpolatorSamplingPattern`):
`centroidInterpolators` in `renderer.cpp`, none without MSAA, only the pixel shader's registers.
The translated pixel shader reads those with `interpolateAtCentroid` (`BB_CENTROID`, a variant per
mask, keyed in the pipeline and the SPIR-V cache). The interpolators stay one `vec4 v[16]` block in
every stage: a block of separate members, or separate variables, trips the validation layer's
component count for the rectangle-list geometry shader and its location matching against the
array. `interpolateAtCentroid` needs `sampleRateShading`; without it, edges interpolate at centers
(a warning says so). Before this, everything was read at the center: the grass detail layer
(`bb_grass.fx`, `2bf5593d`) asks for its clip-space position at the centroid, and its blades
squeezed into slivers around the controlled player read it extrapolated past the triangle, where
W crossed 0, the screen-space lookup it divides by W for went to infinity, and the blade came out
black: a flickering row of black pixels beside the player, down the field, most visible at
resolution scale 1.

Memory export (`eA`/`eM0-4`, used by the game's GPU skinning) writes guest memory from the shader
through set 0 binding 4, flushed at each `alloc` and at the end as Xenia describes (xenos.h). The
renderer runs such draws with rasterization discarded when they have no render target. Guest
physical memory is imported into Vulkan when the driver allows it (VK_EXT_external_memory_host);
RADV refuses the runtime's shared-memory mapping, so a 512 MB host-visible staging buffer at the
same addresses is used and the stream ranges (from the `mad eA, r#, const0100, c#` stream
constants) are copied in when the draw is recorded and out when they are synced. An export draw
does not wait for the GPU (issue #73: the match records about 130 of them per frame, and a submit
and wait for each one was most of the renderer's GPU waiting). Nor does the GPU wait between them
(#121): export draws that write separate ranges follow each other without a barrier, and one
barrier goes in before anything else is recorded, before an export draw that writes bytes a
pending one wrote, and before the command buffer ends (the host reads the ranges after that). A
barrier after each one cost 3.5 ms of GPU time a frame at resolution scale 2. A vertex shader in
export mode 7 (multipass) is not rasterized at all, as in Xenia, whatever render targets are
bound: the game's skinning draws are such point lists, and they used to be drawn into a 1280-wide
color target, with the EDRAM transfers that came with it. Its ranges are pending like resolve
writebacks: they reach guest memory before any fence after them does (see "GPU fences"). A later draw that fetches vertices from a pending range gets them copied GPU to
GPU from that buffer, and a draw whose textures or indices come from one syncs first and is
recorded again. `BB_EXPORT_WAIT=1` brings back the wait after every export draw, for comparisons.

Register field layouts come from `runtime/gpu/generated/registers.h`, generated by
`tools/gen_gpu_registers.py` from Xenia's `registers.h`, `xenos.h` and `register_table.inc` (it
checks that every layout covers 32 bits and matches Xenia's bit-offset comments).
Register names come from `runtime/gpu/generated/register_names.cpp`, generated by
`tools/gen_register_names.py` from Xenia's `register_table.inc` (BSD, `docs/licenses/xenia-LICENSE.txt`).

## Online play: the LAN proof (phase 12)

The Title Update 2 build only (docs/multiplayer.md, "The LAN proof").

    cmake -B build-tu2 -DBB_ONLINE=ON && ninja -C build-tu2  # ON is the default (The build switch)
    tools/session_service.py                               # the session service and relay, on 127.0.0.1:31000; prints its public key
    build-tu2/backbreaker --online 127.0.0.1 --online-key THAT_KEY --online-name Hosty

**The build switch.** `BB_ONLINE` is on unless a build turns it off, and the installer's build
scripts pass `-DBB_ONLINE=ON` by name. Until 2026-12-05 it was the other way round, while the
sandbox, the fuzzing and the rest of docs/multiplayer.md's "Security" were not in place, and a
build folder configured before then keeps OFF in its cache until it is configured with
`-DBB_ONLINE=ON` once. The code is compiled either way; with OFF, `online::built()` is false,
`online::start()` opens no socket, and the game answers `--online`, `--online-join` and
`online=1` with one line that says why. The test installers' own switch is
`BB_INSTALLER_ONLINE_TEST` (docs/test-match.md).

`--online HOST[:PORT]` connects to a session service before the game starts (three seconds at
most; without an answer the game runs as it does offline, and the log says so). `--online-key` is
the service's public key, 64 hexadecimal characters, as the service prints it when it starts:
the game makes its handshake against that key and believes nobody who doesn't hold the secret
half, so without it there is no online play. `--online-name` is
the name other players see, 15 printable ASCII characters at most; without it, the one in
`settings.ini`, and without that the game asks (below).
`--online-join CODE` joins the match with that friend code once the game is up (below). For
tests, `CODE@SECONDS` gives the game the code that many seconds after its start instead (a
player typing it at the main menu), and `ask@SECONDS` opens the code's panel then, as F2 does.

**Friend codes on screen** (windowed). The host: Invite Friends in the match lobby (X) is the
game's `XamShowFriendsUI`; the runtime answers it with a notice at the top of the picture,
`FRIEND CODE  K7M-2QX`, for twelve seconds, and puts the code on the clipboard. The friend: F2,
View held with Y pressed (a PlayStation controller's Share or Create with Triangle), or Y while
the achievements list is open, opens the text-entry panel ("On-screen keyboard") with the title JOIN A FRIEND'S MATCH; the code
is typed on a keyboard or picked with the D-pad and A, with or without the dash, either case. A
notice then says that the match was found, or why not (no match has the code, too many wrong
codes, the host's game is not the same one, no answer). The keys do nothing while online play
is not connected, nor while a match or a practice is being played (the game manager's stage is
past IDLE: `kernel::canJoinByCode`). Not the Guide button: Steam and the system take it too, and
opened their own overlay over the panel. The game doesn't see the chord: while it can open the
panel, a press of View waits up to half a second for Y before the game gets it (a tap of View
reaches the game when it is let go), and after the chord the game sees neither button until it
is let go. Y pressed later, while View is still held, opens the panel all the same (the game has
seen View by then, not Y). Y first and View after is no chord (`runtime/hid/code_chord.h`). The
window was 0.1 s at first, too short for a person, and on Windows the panel never opened. `--overlay-preview-friend-code <file.png>[@WxH]` draws the notice and the panel
into a PNG and exits. Notices are `kernel::postNotice` (`runtime/kernel/xam_keyboard.cpp`),
which the overlay polls as it does the game's keyboard requests; the runtime's own question is
`kernel::askText`, and the friend code's is `kernel::askFriendCode` (`runtime/kernel/xsession.cpp`).

**The online name** (`runtime/kernel/online_name.cpp`). A game that connects without a name
(no `--online-name`, no `online_name` in `settings.ini`) plays as `Player` and four digits made
from its XUID, and once the window is up its player is asked, in the friend code's text-entry
panel: CHOOSE YOUR ONLINE NAME, up to 15 letters, digits, spaces and signs. A name the service
refuses (its word list, docs/online-protocol.md, "Names") opens the panel again with
`"…" isn't allowed`; so does one with a character outside printable ASCII, since other games
show only those. The same name twice ends it, with a notice: `--keyboard-text` gives the same
answer every time. A name the service takes goes to `settings.ini` (`online_name`, and every later
save of the file in that run keeps it: `settings::chooseOnlineName`), and the next start uses it
without asking. A name in `settings.ini` that the service refuses at the start is set aside the
same way: the game connects as `Player` and four digits and asks. Cancel leaves the player
unnamed for that run, says how to choose one, and the next start asks again. At the menus F3,
or View held with X pressed (the friend code's chord with X, `runtime/hid/code_chord.h`), opens
the panel again to change the name; not in a match lobby, where the old connection's end would
take the session with it (F3 says so there; View with X is the game's). A change is a new
handshake under the new name (`online::rename`, `runtime/online/client.cpp`): the service checks
it as it does at the start, and the old name stays if it refuses. The game reads its name with
`XamUserGetName` when it searches for or hosts a match, each time, so a new name is the one the
next match shows. Headless runs ask too, answered with `--keyboard-text` (`--online-name` takes
the question away), and write nothing to `settings.ini`, which they don't read. With
`--user-dir` the sandbox lets the game write `settings.ini` only where the file was there at the
start: a fresh folder keeps the name for that run only, and the notice says so.

**The list of hosted matches** is the game's own: Xbox LIVE, Exhibition, Player Match, Custom
Match, then Search (A) shows AVAILABLE MATCHES, with every open public match of the same game
that the service knows; A joins the one under the cursor. The runtime's part is small: a search
result now carries its host's name, which `writeResults` (`runtime/kernel/xsession.cpp`) hands
to the game as the result's one property, `X_PROPERTY_GAMER_HOSTNAME`, a wide string in the
game's own result buffer after the contexts. Without it the HOST column is empty. View Gamer
Card (Y, `XamShowGamerCardUIForXUID`) gets a notice that there are none. The same matches
outside the game: docs/online-protocol.md, "The 'who's hosting' list".

**Reports.** The game's Player Review (`XamShowPlayerReviewUI`, which the game calls with the other
player's XUID from a Feedback button on what looks like the online results screen) opens the
text-entry panel: the player says in a few words what happened, the runtime sends it to the
service as a report, and a notice says whether it was kept. The game offers that only after a
whole match: one the other player left goes back to the menus without it. So at the menus F4, or
View held with B pressed, opens the same panel about the other player this game was last in a
session with (`kernel::askReport`; the chord counts only once there is one, and B is the game's
otherwise). A notice, MATCH OVER, says so once a match: when it ends (the game's `XSessionEnd`,
which a host's game calls when the other player quits to their menus, and at the end of a whole
match) or when the other player is gone from it first (the connection to the host was lost). Not
when the game leaves the session: until then it keeps a player who quit to the menus in it. The service takes it as it takes Player Review's: about a player of a session on
this connection. The runtime also reports by itself a
datagram from another player that opens with the key the two share and is not in the game's
framing, once a player a connection, with the line `a datagram from ... is not in the game's
framing: it is dropped, and reported`. docs/online-protocol.md, "Reports", has what the service
checks and keeps.

In `settings.ini` (windowed runs; the flags win for one run): `online=1` with
`online_server=HOST[:PORT]` does what `--online` does, `online_server_key=` what `--online-key`
does, and `online_name=` what `--online-name` does (the game asks for it, above). `online` is 0
unless the player sets it (RecompLauncher's Online Play does), because 1 means every start of the
game contacts that server. With `online_server` empty it is the project's service,
`play.owmybackbreaker.com` (`settings::kProjectServer`), and with `online_server_key` empty the key
is that service's, built in. The built-in key goes with that name only (`settings::isProjectServer`,
which `--online` goes through too): another server named without a key gets none. A saved file
keeps both empty, so a release that moves the service moves every game. An IPv6
address goes in brackets (`[2001:db8::7]:31000`). `runtime/settings.cpp` drops a name, a server
or a key with any other character in it. `online_record=1` (or `--online-record` for one run)
writes every match datagram the game receives from the other player to a file in the logs
folder, `online-record-YYYYMMDD-HHMMSS.bin` (UTC; on Linux readable by its owner only): for a test match
between people, whose traffic is then checked offline (docs/testing.md, "A match's datagrams").
The launcher's settings page has `online` only (Online Play); the other keys are for people
running their own service.
The disc's build refuses `--online` with a message, and so does a system where the address space
after the guest's window could not be kept inaccessible (#212).

- `runtime/online/crypto.cpp` is the only file that calls the cryptography library (Monocypher
  4.0.2, vendored unchanged in `runtime/online/monocypher/`, whose README says where it came
  from and how it is checked): X25519, ChaCha20-Poly1305 and BLAKE2b, and nothing else of it.
  `runtime/online/noise.cpp` is the handshake's initiator (`Noise_IK_25519_ChaChaPoly_BLAKE2b`,
  as specified) and the window that takes each packet number once. Neither touches a socket or
  guest memory; `tests/noise_test.cpp` runs both without a game.
- `runtime/online/game_tag.cpp` makes the 16 bytes that say which game this is, from the
  executable and the update's archive (`main.cpp` computes it when online play starts, and
  keeps a game with files in its mods folder offline).
- `runtime/online/client.cpp` is the connection: one UDP socket connected to the service, and one
  thread that makes the handshake, receives, pings, sends each request again until it is answered
  and notices when the service has gone quiet (it then drops the keys and makes a new handshake).
  Nothing that arrives is acted on before its tag and its number are checked, except the three
  packets of the way in, which can do no more than a lost packet can (the file's first comment).
  Match traffic is sealed a second time, for the player it goes to (`sendTo`, with that player's
  key from the service's request 12), and a datagram reaches the game's socket only when it opens
  with the key the two share: the game's packet handlers are given nothing a relay changed,
  repeated or made up. The log counts what was dropped that way (`[online] N datagram(s) of
  match traffic did not open...`, at 1, 10, 100 and so on). `online.h` is all the rest of the runtime sees of it: `request()` (a
  reply callback on that thread), `sendTo()` and `receive()` for match traffic, and the set of
  peers this game was told of or heard from. The protocol is docs/online-protocol.md.
- `runtime/online/guest.h` makes the game's `XNADDR` from a virtual address (10.x.y.z, the same
  number as both of its addresses, port 1000, a MAC address and machine ID derived from it).
- `runtime/kernel/xsession.cpp` answers the XGI messages (`XMsgStartIORequest`, app 0xFB) for
  sessions: each becomes a request, and the game's overlapped structure is completed when the
  reply arrives, so the game's own "pending" handling runs as on the console. The session object
  behind `XamSessionCreateHandle` is a kernel object of its own type (#211). Contexts set with
  `XUserSetContext` are remembered and sent with a session's creation; a search returns them in
  each `XSESSION_SEARCHRESULT`. Offline, every session message fails as "not logged on", as before.
- `runtime/kernel/xnet.cpp`: the match socket (UDP, protocol 254) reads from and writes to the
  connection. A send goes out only to a virtual address that is a known peer, anything else is
  logged and dropped; the buffers of one send are gathered up to 1276 bytes (1300 less the number and the tag the datagram travels with). `XNetXnAddrToInAddr`,
  `XNetInAddrToXnAddr`, `XNetXnAddrToMachineId`, `XNetInAddrToString`, `XNetGetTitleXnAddr`,
  `XNetQosListen` (the payload goes to the service), `XNetQosLookup` (asks the service, fills an
  `XNQOS` allocated in guest memory, sets the game's event) and `XNetQosRelease`.
- `runtime/kernel/xam.cpp`: connected, the profile is signed in to LIVE (state 2) with an online
  XUID and the online name, and notification listeners get "connection established" and the link
  state; a lost connection sends "connection lost" and a sign-in change.
- Friend codes (`xsession.cpp`, `kernel::joinByCode`): hosting a session, public or private,
  asks the service for its code and logs it (`[session] this session's friend code: ...`).
  `--online-join` resolves a code before the game starts, keeps the session it names as an
  accepted invitation and sends `XN_LIVE_INVITE_ACCEPTED` to the game's first listener for LIVE
  notifications; `XInviteGetAcceptedInfo` (`XMsgInProcessCall`, app 0xFC, message 0x00058023)
  then gets an `XINVITE_INFO` made from it, and the game searches by ID and joins.
- Leaving: every way the process ends says goodbye to the service first (`online::goodbye()`
  from the exit summary, a fatal signal's included), so the other player's game is told the
  session is over at once and not after the service's 20 seconds of silence.
- The identity: `online_identity` in the user folder, an X25519 secret key (32 random bytes as
  hexadecimal, readable by the player only), made on the first run with online play. The
  handshake proves to the service that this game holds it, and the XUID is a hash of the public
  half, computed by the game and by the service: when the two differ the game stays offline.
  Whoever copies the file is that player to the service, so it is not for sharing; deleting it
  makes a new identity. A file that holds no key (damaged, or edited) is never written over: it
  is moved aside to `online_identity.bad`, readable by the player only, the log says so in a
  warning, and the game makes a new identity. If it can't be moved, that run plays under a key it
  keeps nowhere and leaves the file as it is.
- All guest pointers in these calls go through the checked helpers (#113), and every length the
  service sends is checked against the reply's own size before it is used.

`scripts/online_test.sh` plays two copies against each other (docs/testing.md).

## Debugging aids
- `--game-log`: prints the game's own debug text, `[game:N] text`, N being the game's channel
  (4 and 7 are the network code's sessions and searches). The Title Update 2 build only: there the
  game's print function, compiled to nothing, is the same empty function as its profiler markers
  (`runtime/kernel/scopes.cpp`), and every call still passes its format string and arguments.
  Thousands of lines a minute.
- `--sample-threads N`: N seconds after launch, every running guest thread is sampled 50 times
  (20 ms apart) and the most frequent guest call stacks are printed per thread, innermost first,
  with the host function it was in (e.g. `[pthread_cond_wait]` = parked in a wait). A thread
  stuck in a polling loop shows one stack at ~100% with no host function. Use it on hangs.
- `tools/fninfo.py default.pe ppc ADDR...` - string references, imports and callees of guest functions
- `tools/fps_report.py LOG` - a run log is already a frame trace, one `[gpu] N fps` line per second:
  this prints its mean and worst seconds, the share below 25 and below 20, and for every dip second
  below `--threshold` (25) what else was logged in it - first-use shader work, new pipelines, new
  resolve destinations, screenshots and captures (those two cost frames themselves, and are marked
  as overhead). `--from S --to S` narrows the seconds, `--compare OTHER.log` lines two runs up and
  ends with the ratio of frames rendered, which is the frame-rate number a headless A/B run is after.
  For logs that carry the speed (#146), it also prints the mean speed and the game time lost, and
  lists the seconds below `--slower-than` (95%) that aren't fps dips: long single frames.
  Fixtures it is checked against: `tests/data/fps_report_sample*.log`, `tests/data/fps_report_speed.log`.
- Sampling a busy thread: `eu-stack -1 -p <tid>` (recompiled frames are named sub_XXXXXXXX)
- Crash report: host backtrace, all the guest registers, recent profiler scopes and import calls of
  the crashing thread. Indirect calls to addresses without a recompiled function are reported with
  the target and caller.
- `--timeout N`: after N seconds print every thread's recent scopes and calls, then exit with 124.
  `kill <pid>` (SIGTERM) and Ctrl+C (SIGINT) end a run the same way, headless or windowed, with
  `==== SIGTERM received ====` (or `SIGINT`) and exit code 143 (130). A second signal while the
  report prints ends the process at once.

## Known shortcuts
- Kernel objects (KTHREAD, PCR, TLS slots, events) are never freed; only a thread's stack is
- NtSuspendThread only works before a thread starts; decommits are ignored (memory stays backed)
- Timer APC routines are not delivered
- Networking carries no data unless the game was started with `--online` (socket objects exist, nothing is
  ever connected; "Online play: the LAN proof"); XMA plays as silence
  in a build without the decoder (`scripts/build_xma_decoder.sh`); the XMA "interrupt when done" and
  "stop when done" bits are ignored
- File reads and writes complete before the call returns, also on handles opened for overlapped I/O
  (the console returns `STATUS_PENDING` there and completes later); the result is in the I/O status
  block and the event either way
- WAIT_REG_MEM spins with yield
- Renderer: resolve destination images are never freed (one per guest address; ~375 during the
  first load). One that is replaced, because a resolve to its address has another size or format,
  waits for the next resolve of its size and format and is used again from the frame after
  (`runtime/gpu/spare_images.h`, #189: My Teams' uniform editor resolves 512x512 and 1024x1024 to
  one address in turn, and took 21 MB of graphics memory for each change of a colour). Resolves to
  formats other
  than 8_8_8_8, 2_10_10_10 and D24S8 depth are not written back to guest memory (depth stencil is
  written as 0), nor are destinations resolved every frame; a resolve's own format conversion is
  skipped on the GPU side (textures sample the resolve image in the render target's format); 1D/3D
  textures and some formats are placeholders; signed texture formats are read unsigned; textures
  are re-uploaded only when their bytes changed, which is known from the write watch below or,
  for textures whose bytes change all the time, from hashing them once per frame; depth is 32-bit float instead of 24-bit
