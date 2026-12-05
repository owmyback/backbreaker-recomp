// The other player's messages where the game takes a number on trust (#214). The game reads what
// the other player sends with its own bit reader (title update: sub_82656860), and in a few places
// fills its own memory as far as a number read that way says, with no limit. The fuzzing
// (tests/fuzz, fuzz_receive) finds those places. Each one is held here to the limit the game's own
// code keeps, told apart by the read's return address; the rest of the message reads on as the
// game would.
//
//   0x823C95C4  a finished play's events (sub_823C9518): the count, 8 bits, for an array of 96
//               (sub_823C3DC0, the game's own add, stops there). More than 96 is read as none.
//   0x823C9640  an event's player: 6 bits (10 for kind 37, which isn't a player) for a roster of
//               58, which the game's stat records are made for (sub_823C50D0 and the others that
//               book a play). A number past the roster is read as the team's first player.
//
// And a net under the rest: the game's update for what came in from the other player
// (sub_82676AF8, once a frame from sub_82668228) takes milliseconds. One still going after
// kStuckSeconds is stuck on something the other player sent. The watch counts its own half-second
// looks at the same update, not the clock, so time the computer spends asleep doesn't count.
// Rather than freeze with no way to say so, the game then stops the way a crash does: the note it
// leaves says why, and the next start asks whether to report it (crash_note.h).
#include "../log.h"

#if BB_TU2
#include "crash_note.h"
#include "../build_id.h"

#include <ppc_config.h>
#include <ppc_context.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif

namespace
{
    constexpr uint32_t kPlayEventsCount = 0x823C95C4; // the return address of the count's read
    constexpr uint32_t kPlayEventsMax = 96;
    constexpr uint32_t kEventPlayer = 0x823C9640; // the return address of an event's player's read
    constexpr uint32_t kRosterSize = 58;
    std::atomic<uint32_t> g_heldBack{ 0 };

    constexpr int kStuckSeconds = 10;
    std::atomic<uint64_t> g_updates{ 0 };       // updates begun so far
    std::atomic<uint64_t> g_updateRunning{ 0 }; // the one running now (its number), 0: none
    thread_local int t_updateDepth = 0;
    std::once_flag g_watchStarted;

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
            if (++looks < kStuckSeconds * 2) continue;
            char why[96];
            std::snprintf(why, sizeof why, "stuck %d s on what the other player sent, build %s", kStuckSeconds,
                          build_id::revision());
            online::crash_note::write(why);
            err("[online] the game has been stuck for %d s on what the other player sent: stopping it", kStuckSeconds);
            // The crash handlers (main.cpp) then say where every thread is and end the run
#ifdef _WIN32
            RaiseException(0xE0B80001, EXCEPTION_NONCONTINUABLE, 0, nullptr);
#else
            std::raise(SIGABRT);
#endif
            return;
        }
    }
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

extern "C" PPC_FUNC(__imp__sub_82676AF8);
PPC_FUNC(sub_82676AF8)
{
#if BB_FUZZ
    // Under the fuzz harness only when asked (BB_FUZZ_WATCHDOG=1, one input at a time): the harness
    // can leave a call midway, and libFuzzer has a timeout of its own
    static const bool watching = std::getenv("BB_FUZZ_WATCHDOG") != nullptr;
    if (watching)
#endif
    std::call_once(g_watchStarted, [] { std::thread(watch).detach(); });
    if (t_updateDepth++ == 0) g_updateRunning.store(g_updates.fetch_add(1) + 1, std::memory_order_relaxed);
    __imp__sub_82676AF8(ctx, base);
    if (--t_updateDepth == 0) g_updateRunning.store(0, std::memory_order_relaxed);
}
#endif
