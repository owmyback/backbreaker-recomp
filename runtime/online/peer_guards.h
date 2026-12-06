#pragma once
// What the other player sends, where the game trusts it (#214; peer_guards.cpp). In a match with
// another player the game's online update runs inside a guard: a fault in the guest's guard pages
// while it reads what came from the other player (a pointer it looked up from their message and
// found nothing behind, the game's own stop on a message it won't take), or a comms update that
// is stuck (still going after 5 s), ends the match instead of the game. The update returns as if
// it had done nothing, the locks it took are let go, the other player's traffic is cut both ways
// (online::cutPeers), and both games then find the other gone, the way they do when a game
// disappears (about fifteen seconds; docs/multiplayer.md): back to the menus. The player is asked
// whether to report it (crash_note.h).
//
// The fault handlers (main.cpp, and the fuzz harness) ask takeFault() first. It says yes only on
// the thread that runs the update, inside the guard, for a fault in guest memory, and not while
// the runtime is in one of its own imports (which may hold a lock of the host's): then the
// handler resumes the thread at land(), which goes back to where the guard began. Anything else
// is a crash, as before.
#include <cstdint>

#include <ppc_config.h>
#include <ppc_context.h>

namespace online::peer_guard
{
#if BB_TU2
    // Runs `fn` under the guard when a match with another player is on (or `always`, for the fuzz
    // harness). False when it was ended early: then ctx is as it was before the call.
    bool run(PPCFunc* fn, PPCContext& ctx, uint8_t* base, bool always = false);

    // For a fault handler: true when this fault ends the match and the thread should go on at
    // land() (with a stack below the fault's). `address`: the host address it faulted at.
    bool takeFault(uintptr_t address, bool write);
    [[noreturn]] void land();

    // How many updates were ended early this run (for the tests)
    uint64_t ended();
    // True once after a match was ended this way and its note written (crash_note.h): the player
    // is asked whether to report it once the session is left (kernel/xsession.cpp)
    bool takeEndedMatch();
    bool endedMatchPending(); // the same, without taking it
#else
    inline bool run(PPCFunc* fn, PPCContext& ctx, uint8_t* base, bool = false)
    {
        fn(ctx, base);
        return true;
    }
    inline bool takeFault(uintptr_t, bool) { return false; }
    [[noreturn]] inline void land() { __builtin_trap(); }
    inline uint64_t ended() { return 0; }
    inline bool takeEndedMatch() { return false; }
    inline bool endedMatchPending() { return false; }
#endif
}
