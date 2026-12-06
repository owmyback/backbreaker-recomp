# Tests

No game files needed; CI runs these on every push (`.github/workflows/ci.yml`). Run them from the
repo root. The first one reads headers from the XenonRecomp clone (README, "XenonRecomp setup"):

    X=third_party/XenonRecomp
    mkdir -p build && clang++ -std=c++20 -O2 -march=x86-64-v3 -I tests/ppc_config_stub -I $X/XenonUtils -I $X/thirdparty/simde tests/instr_semantics.cpp -o build/instr_semantics && build/instr_semantics

Tiled 2D addressing (`runtime/gpu/tiling.h`, issue #12) is header-only, so nothing else is needed.
Build both translation units - `tests/tiling_test_odr.cpp` is what catches a definition in the
header that is not inline:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/tiling_test.cpp tests/tiling_test_odr.cpp -o build/tiling_test && build/tiling_test

The mip level layout (`runtime/gpu/mip_layout.h`, issue #46) is header-only too:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/mip_layout_test.cpp -o build/mip_layout_test && build/mip_layout_test

So are the resolve clear values per render target format (`runtime/gpu/clear_value.h`, issue #43):

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/clear_value_test.cpp -o build/clear_value_test && build/clear_value_test

And the audio frame conversion (`runtime/apu/frame_convert.h`, issue #90: the game's planar
big-endian 5.1 frames to interleaved 5.1 and to the stereo downmix):

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/audio_convert_test.cpp -o build/audio_convert_test && build/audio_convert_test

The XMA hardware context's packet and frame walk (`runtime/apu/xma_context.h`, issue #93) runs on
synthetic XMA2 packets with a fake frame decoder (no FFmpeg, no game data): frames split across
packets and input buffers, a split frame header, loops with subframe precision, a ring that is
not a multiple of a frame, and a frame the decoder rejects:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/xma_context_test.cpp -o build/xma_context_test && build/xma_context_test

The achievement database parser (`runtime/kernel/spa.h`, issue #97) reads hand-built XDBF blobs:
achievements, their strings per language with the fallback to the title's default, the image
table, UTF-8 to UTF-16, and blobs that are cut short or claim more than they hold:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/spa_test.cpp -o build/spa_test && build/spa_test

The unlock sound (`runtime/apu/system_sound.h`, issue #105) is synthesized, so its length, peak,
silent ends and note order are checked directly:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/system_sound_test.cpp -o build/system_sound_test && build/system_sound_test

The PNG writer (`runtime/debug/png.cpp`, issue #76) is checked by writing images and reading them
back: chunk framing and CRC-32, the IHDR fields, the IDAT zlib stream and its Adler-32, and every
pixel. It links zlib to do the inflating (`zlib1g-dev` on Ubuntu, `zlib-devel` on Fedora), so it
covers IDAT however it is encoded - stored blocks today, real deflate if the writer changes:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/png_test.cpp runtime/debug/png.cpp -lz -o build/png_test && build/png_test

It writes its test images to a temporary directory and removes them again; `PNG_TEST_VERBOSE=1`
prints one line per image (file size, IDAT bytes, which row filters it met).

The texture write watch (`runtime/memory.cpp`, #73) is tested on the real memory layout: writes
through each physical view, two textures sharing a page, file reads into protected pages, and many
threads writing while the pages are re-protected:

    mkdir -p build && clang++ -std=c++20 -O2 -pthread -I runtime tests/memory_watch_test.cpp runtime/memory.cpp -o build/memory_watch_test && build/memory_watch_test

The runtime kit's headers have to compile with nothing else of `runtime/` beside them: the installer
builds the game against the kit on the player's machine, and the kit holds only the headers
`CMakeLists.txt` installs (`ppc_hooks.h`, `memory.h`, `kernel/import_support.h`). A kit header that
includes another runtime header builds everywhere here and on no player's machine; v0.4.2's first
draft did that. `tests/kit_headers.sh` lays those headers out as the kit does, in an empty folder,
and compiles the import glue and a recompiled function with an indirect call against them (it
needs the XenonRecomp clone):

    tests/kit_headers.sh

The guard after the guest's window (`runtime/memory.cpp`, #212) is tested on the real layout as
well: the 4 GB after the window are one inaccessible mapping; reads and writes fault at its first
byte, inside it and at its last; so do a 4-byte store at 0xFFFFFFFE, a copy of 0x2000 bytes to
0xFFFFF000 and a clear of 0xFFFFFFFF bytes; a file read of 0x2000 bytes into 0xFFFFF000 comes back
short or with `EFAULT`; and with the address space limited so that only the window fits, `init`
goes on without the guard and reports it. Each access that must fault runs in a child process:

    mkdir -p build && clang++ -std=c++20 -O2 -Wall -Wextra -pthread -I runtime tests/guest_window_guard_test.cpp runtime/memory.cpp -o build/guest_window_guard_test && build/guest_window_guard_test

That host code doesn't follow a guest buffer out of guest memory (`runtime/memory.h`, #113) is
tested with the helpers themselves (`span`, `physicalSpan`, `copyIn`, `copyOut`, `fill`, `cstring`:
at the window's last byte, one past it, in the null guard, with lengths up to 64 bits) and with the
real imports given a buffer in the window's last page: `NtReadFile` and `NtWriteFile` of 0x2000
bytes at 0xFFFFF000 are access violations that read and write nothing, `sprintf` and `_vsnprintf`
fail without writing, a format or a `%s` argument with no zero before the window's end is read to
the end and no further, a path string or content data that ends past the window opens and creates
nothing. The guard of #212 lies after the window, so anything that ran past the end would crash
the test (like the first test, it needs the XenonRecomp clone):

    X=third_party/XenonRecomp
    mkdir -p build && clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -pthread -I runtime/sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde tests/guest_buffer_test.cpp runtime/kernel/objects.cpp runtime/kernel/files.cpp runtime/kernel/pack_overlay.cpp runtime/kernel/xam_content.cpp runtime/kernel/strings.cpp runtime/memory.cpp -o build/guest_buffer_test && build/guest_buffer_test

That a guest path stays inside the host folder its mount stands for (`runtime/kernel/guest_path.h`,
#112) is tested in two parts. The rules as text, the same on every host: which names are one file
or folder (no drive name, data stream, Windows device name, or name Windows would change), and how
a path splits, with `..` stopping at the root. Then the real file imports and saved-content calls
against folders and links in a temporary directory, with a folder beside the mounts that nothing
may read, change or add to: `..` from the disc, the update, the cache and an open save; refused
components; links that lead out of a mount (not followed) and one that stays inside (followed); a
mount whose own folder is a link; the mods folder, where a link is followed; and content names
that are not one plain component (like the first test, it needs the XenonRecomp clone):

    X=third_party/XenonRecomp
    mkdir -p build && clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -pthread -I runtime/sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde tests/guest_path_test.cpp runtime/kernel/objects.cpp runtime/kernel/files.cpp runtime/kernel/pack_overlay.cpp runtime/kernel/xam_content.cpp runtime/memory.cpp -o build/guest_path_test && build/guest_path_test

That a handle is only used as the kind of object it names (`runtime/kernel/objects.h`, #211) is
tested with the real handle table, dispatcher objects and file imports on the real memory layout,
and stand-ins for the little around them. An event, a semaphore, a timer, a thread, an enumerator
and a file opened with `NtCreateFile` are each passed to the imports of the other kinds, by handle
and, for the `Ke*` calls, by the guest address of their header: the call has to answer
`STATUS_OBJECT_TYPE_MISMATCH` (`STATUS_INVALID_HANDLE` from the file imports, nothing from a `Ke*`
call) and leave the object as it was, down to the file still reading its contents. The right kind
still works, a timer counts as an event, and waits take any kind as before (like the first test,
it needs the XenonRecomp clone):

    X=third_party/XenonRecomp
    mkdir -p build && clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -pthread -I runtime/sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde tests/handle_type_test.cpp runtime/kernel/objects.cpp runtime/kernel/files.cpp runtime/kernel/pack_overlay.cpp runtime/memory.cpp -o build/handle_type_test && build/handle_type_test

The list of notification listeners xam keeps (`runtime/kernel/listener_list.h`, #223): the handles of
listeners the title closed leave it and the ones it still holds stay in order; a closed handle goes even
while the listener lives on behind a second handle made by `kernel::duplicateHandle`, because the rule
asks about the handle and not about the object; and a title that makes a listener, notifies and closes
it in a loop, with the list touched at the create and at the notification, never holds more than the
listeners still open. The object table is stand-in here, since the rule only asks whether a handle
resolves:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/listener_list_test.cpp -o build/listener_list_test && build/listener_list_test

What an indirect call goes through is tested with both executables' real layouts (`runtime/sdk` for
the disc, `runtime/sdk/tu2` for Title Update 2) and `runtime/ppc_hooks.h` force-included as it is
into the recompiled files:
- **The check in front of the call (#210).** Targets below the code, after it, not a multiple of 4,
  and the ones whose slot in XenonRecomp's own table would be in the guest heap or outside the 4 GB
  window must end in the bad-call report with nothing looked up: where that lookup would have read
  guest memory the test plants a function that must not run.
- **The table (`runtime/function_table.cpp`, #111).** It lies outside the guest's window, in whole
  pages; calls land in the same functions when the range the old table took in guest memory is
  filled with other pointers; a mapping that isn't an instruction of the code is fatal; and once
  the table is protected, a write to its first, a middle and its last slot faults (each tried in a
  child process), while calls work as before.

Run it once for each layout (like the first test, it needs the XenonRecomp clone):

    X=third_party/XenonRecomp
    for sdk in runtime/sdk runtime/sdk/tu2; do clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -Wextra -I $sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde -include runtime/ppc_hooks.h tests/indirect_call_test.cpp runtime/function_table.cpp -o build/indirect_call_test && build/indirect_call_test; done

The settings file (`runtime/settings.cpp`, #115) is read and written in a temporary directory:
defaults, a file from before `resolution_scale` existed, save-then-load of every key, hand-edited
lines, and out-of-range or non-numeric scales:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 -I runtime tests/settings_test.cpp runtime/settings.cpp -o build/settings_test && build/settings_test

NTSTATUS to Win32 error codes (`runtime/kernel/ntstatus.h`, #132), what the game's own file calls
see when one fails:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/ntstatus_test.cpp -o build/ntstatus_test && build/ntstatus_test

Archive entries replaced from the mods folder (`runtime/kernel/pack_overlay.cpp`, #169), on archives
the test makes up: the rewritten index, the appended data and reads across it, case-insensitive
names, both byte orders, an index that doesn't parse, and one entry read back with and without a
replacement:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/pack_overlay_test.cpp runtime/kernel/pack_overlay.cpp -o build/pack_overlay_test && build/pack_overlay_test

Play numbers (`runtime/play_numbers.cpp`): a league save keeps each team's audibles as play numbers,
which mean other plays in Title Update 2 than on the disc. On play lists the test makes up: reading
a list, the same play's number in the other version, telling a save from the other version, and
renumbering its audibles, with plays only one version has:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/play_numbers_test.cpp runtime/play_numbers.cpp -o build/play_numbers_test && build/play_numbers_test

The text-entry panel that stands in for the console's on-screen keyboard
(`runtime/video/text_entry.h`): its grid of keys, the selection going around the edges, the game's
length limit, and typed UTF-8:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/text_entry_test.cpp -o build/text_entry_test && build/text_entry_test

The `--press` script (`runtime/hid/press_script.h`, #110): what parses, and which pad each item
lands on once it names one (`2:a@20`); the keystroke pairs a press makes and the time they are read
at; stick holds with and without a duration and a pad; and the items that are refused - no
`@seconds`, an empty item, a name that is neither a button nor a stick direction, a pad that is not
0-3 or not a number:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/press_script_test.cpp -o build/press_script_test && build/press_script_test

The check the runtime makes of a session's QoS payload before the game reads it
(`runtime/online/qos_payload.h`, #214; the session service makes the same one): what a game
publishes passes, and so does every other shape the game reads as its own writer makes it, while
anything else, a payload cut short or one with something left over among them, is refused:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/qos_payload_test.cpp -o build/qos_payload_test && build/qos_payload_test

The images the renderer has taken out of use and gives to the next request of the same kind
(`runtime/gpu/spare_images.h`, #189): not in the frame they were replaced in, not the one on screen,
and My Teams' uniform editor, which replaces one image eight times for each change of a colour,
making no new image after the first changes:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/spare_images_test.cpp -o build/spare_images_test && build/spare_images_test

Which resolve destination a resolve is a tile of (`runtime/gpu/resolve_tiles.h`, #198): the four strips
of the match's 1280x720 scene with the report's ten older destinations between them, the rows of
the crowd's atlas (#55), an image last resolved long ago (#140), and how far below it looks:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/resolve_tiles_test.cpp -o build/resolve_tiles_test && build/resolve_tiles_test

The run on one log line (`runtime/run_info.cpp`, #185): a CPU's name tidied, its cores and threads in
words, every piece on the line, and the line due every five minutes:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 -pthread tests/run_info_test.cpp runtime/run_info.cpp -o build/run_info_test && build/run_info_test

The timing reports' switches (`runtime/timing_reports.h`, #185): what `BB_PERF`, `BB_CP_TIME` and
`BB_GPU_TIME` ask for, and what the `timing_reports` setting adds:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 tests/timing_reports_test.cpp -o build/timing_reports_test && build/timing_reports_test

The channel to RecompLauncher (`runtime/recomp_achievements.h` and `.cpp`, #178): every line the
runtime sends, what it reads of the launcher's, and a whole session against a socket the test
listens on, with and without a launcher behind `RL_SESSION`:

    mkdir -p build && clang++ -std=c++20 -Wall -Wextra -O2 -pthread tests/recomp_achievements_test.cpp runtime/recomp_achievements.cpp -o build/recomp_achievements_test && build/recomp_achievements_test

With game files, `tools/launcher_stand_in.py build/backbreaker --headless --timeout 60 --press "a@20,a@26"`
plays the launcher's side for a real run and prints what the game sends: `hello`, the list of 26,
an earlier unlock for each one in the store, and a `save_loaded` for each save the game opens.

The tools' own tests (`tests/test_*.py`; `tests/test_pkd.py` for `tools/pkd.py`) need no game files either:

    python3 -m unittest discover -s tests -p 'test_*.py'

The online protocol's cryptography on the game's side (`runtime/online/crypto.cpp`, `noise.cpp`,
#223): the vendored Monocypher against the RFCs' examples and all of Project Wycheproof's tests
for X25519 and ChaCha20-Poly1305, the handshake against the published vector of two other Noise
implementations, forged and damaged answers, and the replay window against a model of it. The
vectors are in `tests/data/online/` (its README says where each is from):

    clang -c -O2 runtime/online/monocypher/monocypher.c -o build/monocypher.o
    clang++ -std=c++20 -Wall -Wextra -O2 -I runtime tests/noise_test.cpp runtime/online/noise.cpp \
        runtime/online/crypto.cpp runtime/online/game_tag.cpp build/monocypher.o -o build/noise_test && build/noise_test

The session service's tests need Python's `cryptography` package, as the service does (`pip
install cryptography`, in a virtual environment where the system's Python is managed by its
packages); without it they are skipped, and CI checks that none of them was. With the
`noiseprotocol` package too, `tests/test_online_noise.py` runs the service's handshake against a
third implementation, and with `build/noise_test` built, against the game's side: fifty
handshakes with random keys, a forged answer before the real one each time.

Among them, `tests/test_session_service.py` runs the online session service
(`tools/session_service.py`, docs/online-protocol.md) with made-up clients, a recorded socket and a
clock the test moves: the way in (the cookie, the handshake, the first packet), what nobody gets
without a game's keys, recorded packets, a game that changes address, who gets an answer, what a
search finds, what the "who's hosting" list holds and leaves out, the round trip the service measures, its
limits per address and for everyone together, three runs of made-up packets (a stranger's, a
handshake's insides, a connected game's) that must leave it standing and its tables whole, who may change a session, friend codes and the wait that wrong ones earn an
address, who is given a player's key, the relay's rules (a packet passes only between two members of one session; nothing the
service sends holds a player's real address), and bans: the refusal and the days it tells, a ban
from strangers in search and the list both ways while friend codes go on working, a changed file
reaching the games already connected, a file that went wrong leaving the bans as they were, the
file's format, and `tools/ban.py`.

With game files and the Title Update 2 build (with online play, as every build has unless it is
configured with `-DBB_ONLINE=OFF`: docs/runtime.md), `scripts/online_test.sh` starts that service
and two headless copies of the game, each with its own user folder and a copy of `game/saves`, and
takes them through Quick Match to a kickoff (about four minutes); with `--code` the first copy
creates a private match and the second joins by its friend code (about five), and with
`--code-public` the second joins a match the first hosted by Quick Match the same way, and with
`--code-late` it is given the code ten seconds after its Start press, at the main menu, as a player
is who types it with the game running. With `--list` the first copy hosts by Quick Match, the test
waits until the service's "who's hosting" file names it, and the second goes through Custom Match
and joins it from the game's Hosted Games table (about six minutes). With `--tamper` the service is
`tests/tampering_service.py`, whose relay sends every match packet twice, changes one in seven and
adds packets of its own: the run passes when both games' logs count those as dropped before the game
saw them and the match reached its kickoff all the same. With `--crash` (Quick Match, about four
minutes) the test crashes the second copy 20 seconds into the match (`SIGSEGV`) and starts it again
with `--keyboard-text`, which answers the question its next start asks: the run passes when the
crash left its note and the service kept a report after the crash (docs/online-protocol.md,
"Reports"). With `--fault` (about four minutes) the second copy's online update faults 45 seconds
after the two meet, holding a guest lock, as a message the game can't take makes it
(`BB_TEST_PEER_FAULT=SECONDS`), and with `--hang` the first copy's goes round without end from then
(`BB_TEST_PEER_HANG=SECONDS`): each run passes when that game ended the match and not itself
(`runtime/online/peer_guards.h`), let go of the lock, cut the other player off, both games left the
session and ran to the end, and the question about a report, answered with `--keyboard-text`, was
kept by the service. `ONLINE_TEST_PYTHON` names a Python that has the `cryptography` package when the
system's doesn't. Both copies start at 30 frames a second, a headless run's default, and must step
at 60 in the session; `ONLINE_TEST_HOST_FPS=60` and `ONLINE_TEST_CLIENT_FPS=60` start either copy at
60, and `ONLINE_TEST_CLIENT_FLAGS` gives the second copy more options (`--online-catch-up 0` for the
game's own catch-up rule). It prints one line per check (hosted, found, joined, started, match
traffic heard on both sides, both ran to the end) and leaves the logs, the game's own network trace
(`--game-log`) and two screenshots of each copy in the folder it names. BUILD_DIR may also be the
`bin` folder of a game an online test installer built (docs/test-match.md), which has no CMake
cache: its program is checked for online play instead.

**A slow machine.** `BB_TEST_PRESENT_INTERVAL=3` (or `4`) holds every frame for three (four)
vblanks of the guest's 60 Hz, so the game makes 20 (15) frames a second on any machine. Every ten
seconds the log then says how many gameplay steps the game took, from its own count (the game
object's +164): `[game] test: 300 gameplay steps in 10.0 s of 1/30 s each: 100% speed`. Run once
as it is and once with `--console-frame-clamp` to see what the game clock's 1/15 s does
(docs/runtime.md, "Frame rate").

**The sandbox** the game runs in at every start (#213, docs/multiplayer.md, "The sandbox"): each
copy in `scripts/online_test.sh` is in it, and the script checks that both logs say so. `--sandbox-check`
makes a game act, once the sandbox is complete, as one a packet took over would: read a file in the
home folder and list it, write one there, write in the player's `mods` folder (or make it), start a
program two ways, open an internet socket, send to another address over its socket two ways, and
connect to the D-Bus session bus. A `[sandbox] check:` line names what refused each, or says
`NOT REFUSED`; with `--sandbox-check` the log also lists every file rule. Before the window is up
it also tries the local sockets the game doesn't use (the session and system buses, the X
server's abstract name), which on Linux stay open until the first frame where Landlock is older
than version 9 (the abstract name on every kernel: the X library needs it), and says which. `--sandbox-abi N` uses no newer Landlock than version N and doesn't add
running threads, as on an older kernel (the Steam Deck's, Ubuntu's); `--no-sandbox` leaves it out:

    build-tu2/backbreaker --headless --timeout 20 --sandbox-check
    build-tu2/backbreaker --headless --online HOST:PORT --online-key KEY --timeout 20 --sandbox-check
    build-tu2/backbreaker --headless --online HOST:PORT --online-key KEY --timeout 20 --sandbox-check --sandbox-abi 4

Checked 2026-12-03 on Linux 7.3 (Landlock version 11) as it is and held back to versions 6, 4
and 1, headless and windowed under gamescope (window, audio, the check), online and offline:
everything refused, except that before version 10 nothing refuses `sendmsg` to another address
(the log says so). Offline the two sends over the game's socket aren't tried: there is none.
On Windows the check also tries the user's registry, opening the desktop's process and reading
the clipboard, and says `allowed (not covered on Windows yet)` for reading the user's files and
opening a socket. Then what has to keep working at low integrity: writing in each folder the game
writes in and opening `settings.ini` for writing (a `REFUSED` there is a warning: saving would
fail), the controllers SDL lists and XInput's four users, writing in each graphics driver's cache
under `%LOCALAPPDATA%` that exists (refused means the driver compiles those shaders again at the
next start), every folder there named for a cache, and whether RecompLauncher's connection is
open. The Windows build has run it only under GE-Proton, which enforces none of the limits
(Wine has no integrity levels and ignores the job's limits): not yet tried on Windows.

A match between two people (docs/test-match.md) is read by `tools/online_test_check.py`, whose
own test, `tests/test_online_test_check.py`, gives it made-up logs, a service log and recordings:
a good match leaves nothing to look at, and each kind of trouble it knows (a `-dirty` build, sealed
traffic that did not open, framing drops, a lost service, a crash, no session started, two game
builds at the service, a long silence in a recording) is named.

**Fuzzing the game's own code** (#214). The programs in `tests/fuzz` call the Title Update 2
build's recompiled functions directly, without a window, audio or a GPU and on one guest thread
of the harness's own, with made-up input: what a peer, or the host of a session the game looks
at, can send it online. They are built in
a configuration of their own, with clang, in a build folder of their own, where the recompiled
code and the runtime are compiled with coverage for libFuzzer and the game's executable is not
built:

    cmake -B build-fuzz -G Ninja -DBB_EXECUTABLE=tu2 -DBB_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang
    ninja -C build-fuzz fuzz_selftest fuzz_unpack fuzz_qos fuzz_receive

They read the extracted Title Update 2 image (`game/extracted/tu2/default.pe`, or the folder
`BB_FUZZ_DATA` names, or the file `BB_FUZZ_IMAGE` names) and run where the game's files are, never
in CI. The harness (`tests/fuzz/harness.cpp`) loads the image, runs the setup the game would have
run before a session exists, and before each input puts back the image's writable data, the heap
and the stack as they were after it, so each run starts from the same state. An input goes into a
buffer whose end is the start of an inaccessible page, and so does each block of the heap the
harness gives the game (`tests/fuzz/game_heap.cpp` puts it in place of the game's own allocation
and free, and zlib's), whose freed blocks become inaccessible too: reading or writing past them,
or using them after they are freed, stops the run there, and a write into the bytes a block was
rounded up with is found when it is freed or the run ends. An indirect call to something that isn't
a function is a finding as well. When the game stops itself on input it won't take (its own
deliberate store to address 0), the harness tells it from a fault and goes on.

`fuzz_selftest` proves those detectors work, with the game's own code doing the touching: it must
fault on one byte past a buffer and one before it, past a heap block, into a freed block, on a
block freed twice and on a write into a block's rounding, must not on the same accesses kept
inside or on the game's own allocation and free, must unpack a packed stream, must tell the game
stopping itself from a fault, and the same input must give the same output after a run that failed
part way. Each check runs in a child process:

    build-fuzz/fuzz_selftest

The others are libFuzzer's. `fuzz_unpack` is the unpacking of a packed match datagram, called as
the game's receive path calls it. `fuzz_qos` is a session's QoS payload, as the game reads it after
a search by friend code and then frees it, once the runtime's check of it (above) has taken it;
it also compares the search entry and result the game reads it into, before and after, outside
the fields the reading fills (a write inside a block, which no inaccessible page shows).
`BB_FUZZ_QOS_UNCHECKED=1` runs what the check refuses as well. Keep their corpora and what they
find under `.local/fuzz/` (`-artifact_prefix=`), not in the repository: a finding stays private
until its fix is released (SECURITY.md), and `.gitignore` leaves out libFuzzer's file names for it.

    mkdir -p .local/fuzz/unpack .local/fuzz/qos .local/fuzz/findings
    build-fuzz/fuzz_unpack -max_len=1209 -artifact_prefix=.local/fuzz/findings/ .local/fuzz/unpack
    build-fuzz/fuzz_qos -max_len=512 -artifact_prefix=.local/fuzz/findings/qos- .local/fuzz/qos

`fuzz_receive` starts from a game in a match instead of from the image: a datagram from the other
player, given as the one datagram that has arrived when the game's online update reads the match
socket and goes on with what came. The match comes from a capture. An online test build of Title
Update 2 on Linux writes one with `--fuzz-capture FILE[@SECONDS]`, at its first online update
SECONDS after the start once the other player has been heard from, and keeps the datagrams it is
given after that in `FILE.seeds/`, the corpus to start from; `scripts/online_test.sh` gives each of
its two copies one when `ONLINE_TEST_CAPTURE` names a folder. A capture holds the game's memory,
both players' names among it, so it stays under `.local/` and is never shared. It also holds the
registers of the thread at that function's entry and what the runtime keeps outside guest memory
that the game's code reaches: the heaps' bookkeeping, the memory imports' records, the online
client's address and the peers it knows, the session's ID and the clock. The harness loads it on its
one guest thread, with the clock stopped at the capture's time, without the game's other threads,
and with the views of physical memory above 0xC0000000 inaccessible. Nor is there a GPU, so D3D's
wait for the GPU to pass a fence returns at once there (`runtime/debug/thread_times.cpp`): it used
to spin until libFuzzer's timeout, which made every input that reaches a GPU wait look like a hang.
`BB_FUZZ_WATCHDOG=1` starts the game's watch on a stuck update (`runtime/online/peer_guards.cpp`)
for a run of one input, which it then stops after 5 s as the game would. `BB_FUZZ_RECOVER=1` runs
the update under the guard a match has (`runtime/online/peer_guards.h`): a fault in guest memory, or
a stuck update with `BB_FUZZ_WATCHDOG=1`, ends the update as it does in a match, and is no finding;
`BB_FUZZ_AFTER=N` then runs N more updates with nothing more arriving, as the game goes on with the
other player cut off, and one of those that faults or is ended again is a finding. That is how the
places the long runs found are checked: every crash input they kept, run with both, must pass. `BB_FUZZ_NULL=stop` takes
a fault in the first 64 KB, which the game has as well (`mem::kNullGuardEnd`), as the game's own
stop instead of a finding: for long runs once those places are sorted, since otherwise most jobs end
at the first of them. Before each run the harness puts back only the pages the run before wrote
(`tests/fuzz/dirty_pages.cpp`, whose own test runs in CI): the captured memory is kept read-only,
and the first write to a page records it. `BB_FUZZ_RESTORE=all` puts everything back instead, the
slow way, and `BB_FUZZ_CHECK_RESTORE=N` compares every Nth reset with the capture, page by page.
`BB_FUZZ_VERBOSE=1` says what each run did. The harness refuses a capture whose format or registers
don't match its runtime: after such a change, take a new one.

    mkdir -p .local/fuzz/captures .local/fuzz/receive && chmod 700 .local/fuzz/captures
    ONLINE_TEST_CAPTURE=.local/fuzz/captures scripts/online_test.sh build-tu2
    BB_FUZZ_CAPTURE=.local/fuzz/captures/client.capture build-fuzz/fuzz_receive -max_len=1276 \
        -artifact_prefix=.local/fuzz/findings/receive- \
        .local/fuzz/receive .local/fuzz/captures/client.capture.seeds

The runtime hands the game only a datagram whose packets are what the other side's game sends
this one: `online::prepareDatagram` (`runtime/online/packet_check.h`, header-only, standard C++)
checks a received match datagram in `NetDll_WSARecvFrom`, as the side the game's own flags say it
is, and drops one that does not conform, so the game reads it as nothing arriving that frame. It
checks the game's framing (`datagram_check.h`), unpacks packed game data itself (`inflate.h`) so
the game is handed it plain, and checks each packet's kind, reliable bit and length. It mirrors the
QoS payload check (`qos_payload.h`). `fuzz_receive` applies the same checks to its input, as the
side the capture's game is, and hands the game what the runtime would: the fuzzer explores only
that. `BB_FUZZ_UNCHECKED=1` hands the game the input as it is, to find what the checks should catch.
`tests/fuzz/datagram_check_test.cpp` runs the checks over a capture's seeds (all must pass) and,
with `--reject`, the fuzzer's findings (each must be refused); `--side host` or `--side joined`
checks files that aren't recordings as that side, and `--framing` checks the framing alone (the
session service's copy of it, `framing_problem`, is held to that by `tests/test_session_service.py`). It reads files, so it runs where the captures
are, not in CI:

    clang++ -std=c++20 -Wall -Wextra -O2 -I runtime \
        tests/fuzz/datagram_check_test.cpp -o build/datagram_check_test
    build/datagram_check_test --side joined .local/fuzz/captures/client.capture.seeds \
        --reject .local/fuzz/findings/receive-*

`tests/packet_check_test.cpp` (in CI) checks the same without files: the unpacker against streams
of each kind of block and against streams it must refuse, and the packets each side takes.
`tests/fuzz/fuzz_packets.cpp` fuzzes the checks alone, without the game, under the sanitizers: what
passes must be a plain datagram that passes again unchanged.

    clang++ -std=c++20 -O1 -g -fsanitize=fuzzer,address,undefined -I runtime \
        tests/fuzz/fuzz_packets.cpp -o build/fuzz_packets
    build/datagram_check_test host.bin client.bin --export .local/fuzz/match-seeds
    build/fuzz_packets -max_len=1276 .local/fuzz/packets .local/fuzz/match-seeds

### A match's datagrams

A game started with `--online-record` (or `online_record=1` in its settings) writes every match
datagram it receives from the other player to `<user>/logs/online-record-YYYYMMDD-HHMMSS.bin`,
whether the checks handed it to the game or dropped it (`runtime/online/record.h`).
`scripts/online_test.sh` records in every run and fails if either copy's checks dropped anything.
For a test match between two people, each player's recording holds the other's half of the
match, so the two together are all of it. The format, every number big-endian:

| Where | What |
|---|---|
| 0 | `BBONLREC` |
| 8 | u16 the format's version (2; 1 before the records said the side), u16 the protocol, u16 the runtime's online revision, u16 0 |
| 16 | 16 bytes the game tag (docs/online-protocol.md) |
| 32 | records to the end: u32 milliseconds since the recording began, u32 the sender's virtual address, u8 1 if the game was handed the datagram and 0 if the checks dropped it, u8 which side of the match the game was (0 not known, 1 the host, 2 the game that joined; 0 in version 1), u16 the datagram's size, then the datagram as it came |

A game that stops in the middle of a record leaves it short: readers stop at the last whole one.
A recording stops at 256 MB (a match is about 7). It holds the match as the game saw it, both
players' names among it, so on Linux it is readable by its owner only (on Windows the logs folder
is in the player's own profile); a player who sends one sends that.
`datagram_check_test` takes recordings where it takes seeds, checks every datagram in them with
the checks as they are now (whatever the recording game's said), as the side that received it (a
version 1 recording's side is the one its game types say: frames go only to the game that joined,
controllers only to the host), and with `--export DIR` writes each different datagram once to
DIR, as inputs for the fuzzer:

    build/datagram_check_test host.bin client.bin --export .local/fuzz/match-seeds

To test against a recompile of the real game, replace `-I tests/ppc_config_stub` with `-I ppc`.

`scripts/setup.sh` is linted as well, with shellcheck (same CI file; `apt-get install shellcheck`
if your distro does not ship it):

    shellcheck scripts/setup.sh
