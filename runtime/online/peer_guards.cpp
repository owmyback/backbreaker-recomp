// The other player's messages where the game takes a number on trust (#214; peer_guards.h). The
// game reads what the other player sends with its own bit reader (title update: sub_82656860),
// and in a few places fills its own memory as far as a number read that way says, with no limit.
// The fuzzing (tests/fuzz, fuzz_receive) finds those places. Each one is held here to the limit
// the game's own code keeps, told apart by the read's return address; the rest of the message
// reads on as the game would.
//
//   0x823C95C4  a finished play's events (sub_823C9518): the count, 8 bits, for an array of 96
//               (sub_823C3DC0, the game's own add, stops there). More than 96 is read as none.
//   0x823C9640  an event's player: 6 bits (10 for kind 37, which isn't a player) for a roster of
//               58, which the game's stat records are made for (sub_823C50D0 and the others that
//               book a play). A number past the roster is read as the team's first player.
//
// The rest of what the fuzzing found are places where the game, reading a message, looks
// something up from what it says and uses what it found without asking whether it found anything:
// a read or write in the first 64 KB of guest memory, which the runtime keeps inaccessible (the
// console's own address space has nothing there either), so a fault and no more. With the game's
// own stop on a message it won't take (a store to guest address 0), those stop the game's online
// update. In a match with another player that update runs under a guard (run(), peer_guards.h):
// such a fault ends the match instead of the game.
//
// And a net under the rest: the comms layer's update (sub_82676AF8, within the online update)
// takes milliseconds. One still going after
// kStuckSeconds is stuck on something the other player sent. The watch counts its own
// half-second looks at the same update, not the clock, so time the computer spends asleep doesn't
// count. In a match the update is then ended at its next check (the functions it loops through
// when it is stuck, below), and the match with it; if it can't be within kEndSeconds more, or
// there is no match, the game stops the way a crash does: the note it leaves says why, and the
// next start asks whether to report it (crash_note.h).
#include "peer_guards.h"
#include "../log.h"

#if BB_TU2
#include "capture.h"
#include "crash_note.h"
#include "online.h"
#include "../build_id.h"
#include "../kernel/import_support.h"
#include "../kernel/kernel.h"
#include "../memory.h"

#include <ppc_config.h>
#include <ppc_context.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <setjmp.h>
#include <windows.h>
#else
#include <csignal>
#endif

// Where an early end goes back to (run()). Linux: the compiler's own, which saves only what it
// needs. Windows: the CRT's, with no frame to unwind (mingw's own setjmp outside SEH code): LLVM's
// __builtin_setjmp keeps there the frame's canonical address rather than the frame pointer the
// function goes on using, so after __builtin_longjmp run()'s epilogue took its saved registers
// from the wrong place and returned into nothing (found under GE-Proton). The CRT's saves and
// restores every register the Windows x64 ABI keeps across a call, the stack and frame pointers
// and XMM6-15 among them.
#ifdef _WIN32
using GuardJump = jmp_buf;
#define GUARD_SETJMP(jump) _setjmp((jump), nullptr)
#define GUARD_LONGJMP(jump) longjmp((jump), 1)
#else
using GuardJump = void* [5];
#define GUARD_SETJMP(jump) __builtin_setjmp(jump)
#define GUARD_LONGJMP(jump) __builtin_longjmp((jump), 1)
#endif

extern "C" PPC_FUNC(__imp__sub_8266BD28); // the comms layer's first connection
extern "C" PPC_FUNC(__imp__sub_8266BD68); // and the one after r3
PPC_FUNC(__imp__RtlInitializeCriticalSection); // the runtime's (kernel/sync.cpp)
PPC_FUNC(__imp__RtlEnterCriticalSection);

namespace
{
    constexpr uint32_t kPlayEventsCount = 0x823C95C4; // the return address of the count's read
    constexpr uint32_t kPlayEventsMax = 96;
    constexpr uint32_t kEventPlayer = 0x823C9640; // the return address of an event's player's read
    constexpr uint32_t kRosterSize = 58;
    std::atomic<uint32_t> g_heldBack{ 0 };

    // ---- the guard ----
    // Per thread, a stack of places to go back to (run() calls inside each other: the whole
    // update, the comms layer's tick, each message): a fault ends the innermost, a stuck update
    // the outermost. Everything an early end needs is here rather than in run()'s locals, which
    // a longjmp does not promise to keep.
    constexpr int kFrames = 4;
    struct Frame
    {
        GuardJump jump = {};   // GUARD_SETJMP's
        PPCContext* ctx = nullptr;
        PPCContext saved{};    // the registers when it began
        kernel::LockLogMark locks;
        int updateDepth = 0;   // how deep this thread was in the comms update (t_updateDepth)
    };
    struct Guard
    {
        int depth = 0;
        int landAt = 0;        // the frame land() goes back to
        bool always = false;   // the fuzz harness's: nothing is cut, no note
        bool landing = false;  // takeFault() said yes: on the way to land()
        uint64_t faultAt = 0;  // the guest address of the fault that ended it (past 4 GB: past the window)
        bool faulted = false;  // false: ended because it was stuck
        bool write = false;
        uint32_t lr = 0;       // the guest's lr then
        Frame frames[kFrames];
    };
    thread_local Guard t_guard;
    std::atomic<uint64_t> g_ended{ 0 };
    std::atomic<bool> g_offerReport{ false };
    std::chrono::steady_clock::time_point g_matchSince; // the first guarded update of this match (the tests')
    std::atomic<bool> g_matchSeen{ false };
    std::atomic<uint32_t> g_endedThisMatch{ 0 }; // only the first few say so in the log
    uint32_t g_testLock = 0; // BB_TEST_PEER_FAULT's

    // ---- the watch ----
    constexpr int kStuckSeconds = 5; // an update still going after this is stuck
    constexpr int kEndSeconds = 5;   // and one that can't be ended early within this more stops the game
    std::atomic<uint64_t> g_updates{ 0 };       // updates begun so far
    std::atomic<uint64_t> g_updateRunning{ 0 }; // the one running now (its number), 0: none
    std::atomic<uint64_t> g_endUpdate{ 0 };     // the watch asks this update to end at its next check
    std::atomic<bool> g_guardOn{ false };       // the update running now is guarded
    thread_local int t_updateDepth = 0;
    std::once_flag g_watchStarted;

    void stopTheGame(const char* why)
    {
        online::crash_note::write(why);
        // The crash handlers (main.cpp) then say where every thread is and end the run
#ifdef _WIN32
        RaiseException(0xE0B80001, EXCEPTION_NONCONTINUABLE, 0, nullptr);
#else
        std::raise(SIGABRT);
#endif
    }

    void watch()
    {
        uint64_t seen = 0;
        int looks = 0;
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const uint64_t running = g_updateRunning.load(std::memory_order_relaxed);
            if (!running || running != seen)
            {
                seen = running;
                looks = 0;
                continue;
            }
            ++looks;
            if (looks == kStuckSeconds * 2 && g_guardOn.load())
            {
                warn("[online] the game's online update has been stuck for %d s on what the other player sent: ending the match",
                     kStuckSeconds);
                g_endUpdate.store(running);
                continue;
            }
            if (looks < kStuckSeconds * 2 || (g_endUpdate.load() == running && looks < (kStuckSeconds + kEndSeconds) * 2))
                continue;
            char why[96];
            std::snprintf(why, sizeof why, "stuck %d s on what the other player sent, build %s", looks / 2, build_id::revision());
            err("[online] the game has been stuck for %d s on what the other player sent: stopping it", looks / 2);
            stopTheGame(why);
            return;
        }
    }

    // An update of the game's online code begins and ends (nested ones count as the one)
    void beginUpdate()
    {
#if BB_FUZZ
        // Under the fuzz harness only when asked (BB_FUZZ_WATCHDOG=1, one input at a time): the
        // harness can leave a call midway, and libFuzzer has a timeout of its own
        static const bool watching = std::getenv("BB_FUZZ_WATCHDOG") != nullptr;
        if (watching)
#endif
        std::call_once(g_watchStarted, [] { std::thread(watch).detach(); });
        if (t_updateDepth++ == 0) g_updateRunning.store(g_updates.fetch_add(1) + 1, std::memory_order_relaxed);
    }

    void endUpdate()
    {
        if (--t_updateDepth == 0) g_updateRunning.store(0, std::memory_order_relaxed);
    }

    // Where a stuck update is ended: the entries of the functions it goes round through. Back to the
    // outermost frame: an inner one would only go round again.
    inline void endIfAsked()
    {
        const uint64_t asked = g_endUpdate.load(std::memory_order_relaxed);
        Guard& g = t_guard;
        if (!asked || !g.depth || g.landing || g_importDepth || asked != g_updateRunning.load(std::memory_order_relaxed))
            return;
        g.faulted = false;
        g.lr = uint32_t(g.frames[g.depth - 1].ctx->lr);
        g.landAt = 0;
        GUARD_LONGJMP(g.frames[0].jump);
    }

    // Every connection of the comms layer marked as one the game won't read from (its +55, what the
    // game's message loop sets for a message it won't take, sub_822FDA28): the comms layer's next
    // tick ends them (sub_82667E60, before its update, sub_82676AF8, can go round again on what is
    // left of what they sent). Walked with the game's own first and next (sub_8266BD28,
    // sub_8266BD68), on the stack of the frame that ended. How many were marked.
    size_t markConnections(const PPCContext& from)
    {
        PPCContext c = from;
        size_t n = 0;
        __imp__sub_8266BD28(c, mem::base);
        for (uint32_t conn = c.r3.u32; conn && n < 64; n++)
        {
            if (!mem::span(conn, 56)) break;
            mem::write8(conn + 55, 1);
            c.r3.u64 = conn;
            __imp__sub_8266BD68(c, mem::base);
            conn = c.r3.u32 == conn ? 0 : c.r3.u32;
        }
        return n;
    }

    // After the update was ended early: the match goes, the game stays
    void endMatch(Guard& g, size_t locks, size_t marked)
    {
        const uint64_t n = g_ended.fetch_add(1) + 1;
        char what[online::crash_note::kMaxText + 1];
        if (!g.faulted)
            std::snprintf(what, sizeof what, "match ended: stuck %d s on what the other player sent, build %s", kStuckSeconds,
                          build_id::revision());
        else if (g.faultAt < mem::kWindowSize)
            std::snprintf(what, sizeof what, "match ended: a %s at guest %08X (lr %08X), build %s", g.write ? "write" : "read",
                          uint32_t(g.faultAt), g.lr, build_id::revision());
        else
            std::snprintf(what, sizeof what, "match ended: a %s past the guest's 4 GB (lr %08X), build %s", g.write ? "write" : "read",
                          g.lr, build_id::revision());
        if (g_testLock)
            info("[online] BB_TEST_PEER_FAULT: the lock at %08X is %s", g_testLock,
                 mem::read32(g_testLock + 0x18) == 0 ? "free again" : "STILL HELD");
        if (g.always)
        {
            if (n <= 3) info("[online] the update was ended early (%s); %zu lock(s) let go, %zu connection(s) marked", what, locks, marked);
            return;
        }
        const bool say = g_endedThisMatch.fetch_add(1) < 3;
        if (say)
            warn("[online] what the other player sent stopped the game's online update (%s): the match is ended, not the "
                 "game; %zu lock(s) let go, %zu connection(s) marked for the game to end", what, locks, marked);
        const bool noted = online::crash_note::write(what);
        g_offerReport.store(noted);
        const size_t cut = online::cutPeers();
        if (say)
            info("[online] %zu player(s) cut off: both games find the other gone within about fifteen seconds and go back to "
                 "the menus", cut);
    }

    // ---- tests (docs/testing.md): what a message the game can't take would do, at a set time ----
    // BB_TEST_PEER_FAULT=SECONDS: a fault in the online update that many seconds into the match,
    // with a guest lock held (it must be let go). BB_TEST_PEER_HANG=SECONDS: the update goes round
    // without end from then, as the one the fuzzing found does.
    double testSeconds(const char* name)
    {
        const char* v = std::getenv(name);
        return v && *v ? std::atof(v) : 0;
    }

    void testInUpdate(PPCContext& ctx, uint8_t* base)
    {
        static const double fault = testSeconds("BB_TEST_PEER_FAULT"), hang = testSeconds("BB_TEST_PEER_HANG");
        static std::atomic<bool> done{ false };
        if ((fault <= 0 && hang <= 0) || !t_guard.depth || t_guard.always || done.load()) return;
        const double into = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_matchSince).count();
        if (fault > 0 && into >= fault && !done.exchange(true))
        {
            if (!g_testLock) g_testLock = mem::kernelAlloc(0x20);
            const uint32_t lock = g_testLock;
            PPCContext c = ctx;
            c.r3.u64 = lock;
            __imp__RtlInitializeCriticalSection(c, base);
            c.r3.u64 = lock;
            __imp__RtlEnterCriticalSection(c, base);
            warn("[online] BB_TEST_PEER_FAULT: a fault in the online update %.0f s into the match, holding the lock at %08X", into,
                 lock);
            *(volatile uint32_t*)(base + 0x14) = 0; // the first 64 KB: a fault
        }
        if (hang > 0 && into >= hang && !done.exchange(true))
        {
            warn("[online] BB_TEST_PEER_HANG: the online update goes round without end from %.0f s into the match", into);
            for (;;)
            {
                endIfAsked();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    }
}

namespace online::peer_guard
{
    bool run(PPCFunc* fn, PPCContext& ctx, uint8_t* base, bool always)
    {
        Guard& g = t_guard;
        if (!g.depth)
        {
            const bool match = always || online::crash_note::armed();
            if (!match && g_matchSeen.load())
            {
                g_matchSeen.store(false);
                g_endedThisMatch.store(0);
            }
            if (!match || g_importDepth)
            {
                fn(ctx, base);
                return true;
            }
            if (!always && !g_matchSeen.exchange(true)) g_matchSince = std::chrono::steady_clock::now();
            g.always = always;
            g.landing = false;
            g_guardOn.store(true);
        }
        else if (g.depth == kFrames || g_importDepth)
        {
            fn(ctx, base);
            return true;
        }
        Frame& f = g.frames[g.depth];
        f.ctx = &ctx;
        f.saved = ctx;
        f.locks = kernel::beginLockLog();
        f.updateDepth = t_updateDepth;
        g.depth++;
        if (GUARD_SETJMP(f.jump) == 0)
        {
            fn(ctx, base);
            Guard& done = t_guard;
            done.depth--;
            kernel::endLockLog(done.frames[done.depth].locks);
            if (!done.depth) g_guardOn.store(false);
            return true;
        }
        // Ended early: by a fault (takeFault, then land) or because it was stuck (endIfAsked).
        // As if the call had returned at once: the registers it began with, its locks let go.
        // The frames inside it are gone with it.
        Guard& h = t_guard;
        Frame& at = h.frames[h.landAt];
        h.depth = h.landAt;
        h.landing = false;
        *at.ctx = at.saved;
        const size_t locks = kernel::releaseLoggedLocks(at.locks);
        if (!h.depth) g_guardOn.store(false);
        // The comms layer's update (sub_82676AF8) may have been in it, and never got to say it
        // ended: as deep as when this frame began
        t_updateDepth = at.updateDepth;
        if (!t_updateDepth) g_updateRunning.store(0, std::memory_order_relaxed);
        g_endUpdate.store(0);
        const size_t marked = markConnections(*at.ctx);
        endMatch(h, locks, marked);
        return false;
    }

    bool takeFault(uintptr_t address, bool write)
    {
        Guard& g = t_guard;
        const uintptr_t from = (uintptr_t)mem::base;
        // Guest memory, or the 4 GB after it that an address past the window's end reaches (#212)
        if (!g.depth || g.landing || g_importDepth || address < from || address - from >= mem::kWindowSize + mem::kGuardAfter)
            return false;
        g.landing = true;
        g.landAt = g.depth - 1;
        g.faulted = true;
        g.faultAt = address - from;
        g.write = write;
        g.lr = uint32_t(g.frames[g.depth - 1].ctx->lr);
        return true;
    }

    void land() { GUARD_LONGJMP(t_guard.frames[t_guard.landAt].jump); }

    uint64_t ended() { return g_ended.load(); }

    bool takeEndedMatch() { return g_offerReport.exchange(false); }

    bool endedMatchPending() { return g_offerReport.load(); }
}

extern "C" PPC_FUNC(__imp__sub_82656860);
PPC_FUNC(sub_82656860)
{
    const uint32_t from = uint32_t(ctx.lr), bits = ctx.r4.u32;
    __imp__sub_82656860(ctx, base);
    if (from == kPlayEventsCount && ctx.r3.u32 > kPlayEventsMax)
    {
        if (g_heldBack.fetch_add(1) < 10)
            warn("[online] the other player's play has %u events, more than the game holds (%u): read as none",
                 ctx.r3.u32, kPlayEventsMax);
        ctx.r3.u64 = 0;
    }
    else if (from == kEventPlayer && bits == 6 && ctx.r3.u32 >= kRosterSize)
    {
        if (g_heldBack.fetch_add(1) < 10)
            warn("[online] the other player's play names player %u of a roster of %u: read as the first",
                 ctx.r3.u32, kRosterSize);
        ctx.r3.u64 = 0;
    }
}

// The game's online update, every frame of a session: the comms layer's tick (sub_8266C3E8), then
// what came from the other player (sub_822FDA28, the game's messages)
extern "C" PPC_FUNC(__imp__sub_822FDBA8);
PPC_FUNC(sub_822FDBA8)
{
    online::capture::beforeUpdate(ctx);
    online::peer_guard::run(__imp__sub_822FDBA8, ctx, base);
}

// The comms layer's tick, which a match's fixed step (sub_82275908) calls on its own as well
extern "C" PPC_FUNC(__imp__sub_8266C3E8);
PPC_FUNC(sub_8266C3E8) { online::peer_guard::run(__imp__sub_8266C3E8, ctx, base); }

// One message from the other player (sub_82304BC0, from the loop over what came, sub_822FDA28).
// Ended early, it answers 0 as the game's handlers do for a message they won't take: the loop
// marks the connection (its +55) and stops reading it, and the comms layer ends that connection
// (sub_82667E60).
extern "C" PPC_FUNC(__imp__sub_82304BC0);
PPC_FUNC(sub_82304BC0)
{
    if (!online::peer_guard::run(__imp__sub_82304BC0, ctx, base)) ctx.r3.u64 = 0;
}

// The comms layer's update: what came in from the other player (sub_82676AF8, from sub_82668228)
extern "C" PPC_FUNC(__imp__sub_82676AF8);
PPC_FUNC(sub_82676AF8)
{
    beginUpdate();
    testInUpdate(ctx, base);
    __imp__sub_82676AF8(ctx, base);
    endUpdate();
}

// Where an update that is stuck goes round (the fuzzing's: sub_82676AF8 -> sub_82676880 ->
// sub_82676630 -> sub_82667460 and others): each entry ends the update if the watch asked
extern "C" PPC_FUNC(__imp__sub_82676880);
PPC_FUNC(sub_82676880) { endIfAsked(); __imp__sub_82676880(ctx, base); }
extern "C" PPC_FUNC(__imp__sub_82676630);
PPC_FUNC(sub_82676630) { endIfAsked(); __imp__sub_82676630(ctx, base); }
extern "C" PPC_FUNC(__imp__sub_82667460);
PPC_FUNC(sub_82667460) { endIfAsked(); __imp__sub_82667460(ctx, base); }
#endif
