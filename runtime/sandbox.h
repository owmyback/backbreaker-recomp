// The sandbox the game runs in (#213). The other security work closes the holes we know of in how
// the game takes a packet; this is for the ones we don't. If a peer's packet does take over the
// process, the process should reach its own files, its one socket to the session service and the
// window, audio and controllers, and nothing else: not the rest of the home folder, not other
// programs, not other computers.
//
// Every start, offline too: what a game taken over online writes (saves, caches) is read by the next
// start, which would otherwise be outside it (the maintainer, 2026-12-03). Where it can't be set up
// (a kernel without Landlock), the game goes on with a warning in the log, and online on the screen
// too.
//
// Linux, in two steps (docs/multiplayer.md, "The sandbox"):
// 1. lockDown(), once online play has its socket and before anything is read from it (offline, at
//    the same point of the start), and before the runtime starts its own threads: Landlock limits files (read the game's, write the player's) and,
//    on kernels new enough, network ports and local sockets; a seccomp filter refuses starting a
//    program, new internet sockets, sending to an address of its choosing, debugging another
//    process and the like, for every thread. The game is also kept off D-Bus, whose session bus can
//    start programs outside the sandbox.
// 2. windowUp(), once the first frame is on the screen (the window, audio and the GPU's swapchain
//    have their connections by then): no new local connections either.
//
// Windows (sandbox_windows.cpp): a job object at step 1 (no other programs, no reading the
// clipboard), low integrity at step 2 (no writing outside the game's folders, no other programs'
// processes or windows). It doesn't limit reading the user's files or the network yet.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace sandbox
{
    struct Plan
    {
        std::vector<std::string> read;       // the game's files, the update, the player's folder as a whole: read only
        std::vector<std::string> write;      // folders the game writes in: saves, logs, the shader cache (created if missing)
        std::vector<std::string> writeFiles; // files written in place in a folder that is not writable (settings.ini)
        std::vector<std::string> outputs;    // written through a temporary file beside them (--fuzz-capture): the folder (Linux),
                                             // unless it holds the player's mods folder
        std::string launcherSocket;     // RecompLauncher's (#178), when it started the game
        std::string mods;               // the player's mods folder: what its links lead to is read (Linux), and the
                                        // check makes sure the folder itself isn't writable
        int64_t onlineSocket = -1;      // the one socket to the session service; -1 offline
        int abiLimit = 0;               // --sandbox-abi N: use no newer Landlock than N (tests); 0: the kernel's
        bool check = false;             // --sandbox-check: act as a hijacked game would, once it is all in place
    };

    // Step 1. False when part of it could not be set up: the log and a notice say what.
    bool lockDown(const Plan& plan);
    // Step 2; nothing when lockDown() was not called. Then the --sandbox-check, if asked for.
    void windowUp();
    bool active();
    // For a thread that started before lockDown() (the log's mirror, which runs from the first line):
    // call it now and then. On a kernel that can't add running threads to the file rules, the thread
    // adds itself here, and lockDown() waits a moment for it.
    void joinIfAsked();
}
