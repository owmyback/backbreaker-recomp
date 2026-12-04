// The joining game's playback of the host's frames (#223): its catch-up rule, and how far behind
// the host it plays, logged.
//
// The client takes one gameplay step for each frame of the host's that has arrived, but only one
// while one to three wait, two while four or five do and all of them beyond that (sub_82275908;
// docs/multiplayer.md, "How a match is played over the network"). So after a hiccup it stays one or
// two frames behind the host for the rest of a match, and everything its player does shows that
// much later, on top of the trip through the relay: a player who joined said the match felt slow
// while the game kept 30 frames a second at full speed. Here the client takes two steps while two
// or three wait as well, so it settles at none behind. A frame of the host's that comes late then
// holds the match for a step (and the next step catches up), where a frame in reserve would have
// hidden it, and on one PC that was up to once a second. So after a step that found nothing
// waiting the client keeps 1/30 s of frames in reserve (one at 30 steps a second, two at 60), as
// the game's rule does after a hiccup (it keeps up to two), and tries none again once 30 seconds
// have passed without one. Sessions step at 60 a second (runtime/frame_rate.cpp), so the counts
// here are worked out from the rate, which is the same all match.
//
// The game's step can't be told to take more: the loop pops one frame for each step it takes
// whether one is there or not, and the pop ends the game (a write to address 0) if the count goes
// below none. So the second step is a second call, and each call takes its steps from the count as
// it is then. Between two steps the game's loop calls sub_8266C3E8(0.0); the second call does that
// first, as the loop would. What differs from the game's own two steps: the call's first act,
// sub_823057A0, a timer that runs a job once a second, counts the step twice.
//
// Every 30 seconds of a match the log says how many frames waited at each step, and how far behind
// that left the game on average.
#include "playback.h"

#include "../frame_rate.h"
#include "../log.h"

#if BB_TU2
#include <ppc_config.h>
#include <ppc_context.h>

#include <algorithm>
#include <array>
#include <cstdint>

extern "C" PPC_FUNC(__imp__sub_82275908);
extern "C" PPC_FUNC(__imp__sub_8266C3E8);

namespace
{
    constexpr uint32_t kClientFlag = 0x82B7A88B; // byte: this machine joined a session (docs/multiplayer.md)
    constexpr uint32_t kWaiting = 0x82B7E514;    // u32: the host's frames that arrived and haven't been played
    constexpr uint32_t kReportSeconds = 30;      // between the log's lines
    constexpr uint32_t kCalmSeconds = 30;        // without a late frame before keeping none in reserve

    bool g_catchUp = true; // set before the first match, read by the game's thread

    // Only the thread that runs the game's steps calls the step: no lock
    std::array<uint32_t, 8> g_seen{}; // frames waiting at a step: 0 to 6, and more
    uint64_t g_left = 0;              // frames still waiting after the steps taken
    uint32_t g_steps = 0;
    uint32_t g_step = 0;              // steps since the start
    uint32_t g_lastWaiting = 0;       // frames waiting at the step before
    bool g_wasLate = false;           // a step found nothing waiting after one that did...
    uint32_t g_lateAt = 0;            // ...at this step

    // How many steps the game takes for that many waiting (the rule in sub_82275908)
    uint32_t gameSteps(uint32_t waiting) { return waiting <= 1 ? waiting : waiting <= 3 ? 1 : waiting <= 5 ? 2 : waiting; }
    uint32_t stepsASecond() { return std::max<uint32_t>(frame_rate::get(), 30); }
    // Frames to keep in reserve: 1/30 s of them for 30 seconds after a frame of the host's came late, else none
    uint32_t reserve() { return g_wasLate && g_step - g_lateAt < kCalmSeconds * stepsASecond() ? stepsASecond() / 30 : 0; }
    // And with the catch-up: two steps while two or three wait, if that leaves the reserve
    uint32_t stepsFor(uint32_t waiting)
    {
        return g_catchUp && (waiting == 2 || waiting == 3) && waiting - 2 >= reserve() ? 2 : gameSteps(waiting);
    }

    uint32_t waitingNow(const uint8_t* base) { return __builtin_bswap32(*(const uint32_t*)(base + kWaiting)); }
}

// One of the match's fixed steps when this machine is in a session (host or client)
PPC_FUNC(sub_82275908)
{
    if (!base[kClientFlag])
        return __imp__sub_82275908(ctx, base);
    const uint32_t waiting = waitingNow(base);
    g_step++;
    if (waiting == 0 && g_lastWaiting > 0)
        g_wasLate = true, g_lateAt = g_step;
    g_lastWaiting = waiting;
    const uint32_t steps = stepsFor(waiting);
    g_seen[std::min<uint32_t>(waiting, 7)]++;
    g_left += waiting - steps;
    if (++g_steps >= kReportSeconds * stepsASecond())
    {
        const double behind = double(g_left) / g_steps;
        info("[online] the host's frames waiting at each step, last 30 s: none %u, 1: %u, 2: %u, 3: %u, 4: %u, 5: %u, "
             "6: %u, more: %u; %.2f left waiting after a step on average (%.0f ms behind the host)%s",
             g_seen[0], g_seen[1], g_seen[2], g_seen[3], g_seen[4], g_seen[5], g_seen[6], g_seen[7], behind,
             behind * 1000.0 / stepsASecond(),
             !g_catchUp ? "; the game's own rule (--online-catch-up 0)"
             : reserve() ? "; keeping 1/30 s of frames in reserve (one came late)" : "");
        g_seen = {};
        g_left = 0;
        g_steps = 0;
    }
    const uint32_t self = ctx.r3.u32;
    const double step = ctx.f1.f64;
    __imp__sub_82275908(ctx, base);
    // The catch-up's second step: one of the one or two frames still waiting
    if (steps == 2 && gameSteps(waiting) == 1 && waitingNow(base) > 0)
    {
        ctx.f1.f64 = 0.0; // the float at 0x82000B78, as the game's loop passes it between two steps
        __imp__sub_8266C3E8(ctx, base);
        ctx.r3.u32 = self;
        ctx.f1.f64 = step;
        __imp__sub_82275908(ctx, base);
    }
}
#endif

namespace online::playback
{
#if BB_TU2
    void setCatchUp(bool on) { g_catchUp = on; }
#else
    void setCatchUp(bool) {} // online play is the title update's only
#endif
}
