// The frame rate (#89): 30 frames a second as on the console, or 60. Two numbers in the game make it
// 30, and 60 changes both:
//
// - How long a frame stays up. Before each swap, the command stream has the CPU call D3D's
//   sub_8241A410 (through an interrupt) with an argument whose bits 8-11 are the present interval:
//   how many vblanks the frame is shown for before the next one may replace it. The game passes
//   0x264, interval 2: 30 fps on the 60 Hz vblank. At 60 it gets interval 1.
// - The gameplay tick. The game object, which sub_82274628 constructs, runs the simulation in fixed
//   steps of its +172 (1/30 s): each frame adds the game clock's time to an accumulator (+168) and
//   runs one step for each 1/30 s in it, so at 60 frames a second each step would be drawn twice. At
//   60 the step is 1/60 s. PhysX takes 1/60 s substeps either way (the game's NxScene::setTiming),
//   now one per step instead of two.
//
// The game clock is what makes either work: it only runs at the right speed since the guest's time
// base runs at the console's rate (kernel/system.cpp). Before that, every frame measured 1/30 s or
// more, and 60 frames a second played at twice the speed.
//
// Online sessions take their gameplay steps at 60 a second on both machines whatever the players
// chose: the host sends a frame for each step and the client plays one back for each of its own, so
// a client stepping at 30 behind a host stepping at 60 fell behind and caught up in jumps. They took
// 30, the console's rate, until 2026-12-04, and a match at 30 felt slow to players who play at 60
// offline (the player switch's camera, say, moves 30 times a second). Only the tick has to change.
// The screen stays at the player's rate: the simulation runs on the game clock, not on the swaps,
// so at 30 frames a second with a 1/60 s tick each frame takes two steps, at full speed. The tick is
// read every frame, so it can change while the game runs: it is in the game object, which is made
// once and rewritten here. Games whose sessions step at different rates can't play each other: the
// session service keeps them apart by the online code's revision (online/online.h, kRevision).
//
// Frames slower than 30 a second. The game clock's advance (sub_823F8F68, once a frame) counts a
// frame as at most 1/30 s: on the console that kept a slow frame to one step, and below 30 frames a
// second the game ran in slow motion (26 fps on a Steam Deck played at 87% speed). Here a frame
// counts its own time, up to 1/15 s, so the accumulator takes two steps (or four at 60) for a frame
// that took two, and the game keeps its speed down to 15 frames a second; online, a slow host no
// longer slows the match for both players. A step still sees the tick as its time: before each one
// the match update sets the clock's delta to its tick, and gives the frame's back after the last
// (sub_82277110). Everything that reads the delta outside the steps (the camera, animation, the
// menus) reads it from the clock (sub_823F8EC0), so it moves at the same speed. The clock's
// advance also smooths a value toward a target by the frame's time (the float at 0x829DD62C and the
// two after it): that is worked out again here with the frame's time. 1/15 s keeps a frame to two
// steps, so a machine slow because of the steps themselves doesn't fall further behind with each
// frame. --console-frame-clamp keeps the console's 1/30.
//
// Except in an online session, where both machines keep the console's 1/30: at 60 steps a second
// that is at most two steps a frame. The game that joined isn't made for a host's frame of more:
// playing those back, it crashed, on a four-core machine whose frames dipped below 30 nearly every
// match, and with the host keeping 1/30 it didn't. A host below 30 frames a second slows the match
// for both players again, as on the console.
#include "frame_rate.h"
#include "log.h"
#include "memory.h"

#include <ppc_config.h>
#include <ppc_context.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>

extern "C" PPC_FUNC(__imp__sub_8241A410);
extern "C" PPC_FUNC(__imp__sub_82274628);
extern "C" PPC_FUNC(__imp__sub_823F8F68);
extern "C" PPC_FUNC(__imp__sub_82258A90);

namespace
{
    std::atomic<uint32_t> g_fps{ 30 };         // gameplay steps a second now
    std::atomic<uint32_t> g_present{ 30 };     // frames a second on the screen: the player's (read at every swap)
    std::mutex g_lock;                         // what follows, and changes to g_fps
    uint32_t g_chosen = 30;                    // the player's: settings.ini or --fps
    int g_sessions = 0;                        // online sessions made or joined and not deleted yet
    constexpr uint32_t kSessionSteps = 60;     // gameplay steps a second in an online session, on both machines
    std::atomic<uint32_t> g_gameObject{ 0 };   // the game object's guest address, once it is made
    std::atomic<bool> g_consoleClamp{ false }; // --console-frame-clamp
    std::atomic<bool> g_inSession{ false };    // g_sessions > 0, read by the game clock each frame

    constexpr uint32_t kClock = BB_EXE(0x82C7B9D0, 0x82C7E690);     // the game clock: time, then the frame's delta twice
    constexpr uint32_t kFrameTime = BB_EXE(0x82CD0148, 0x82CD2E08); // float: the frame's time, measured
    constexpr uint32_t kSmoothed = BB_EXE(0x829DD62C, 0x829DF16C);  // floats: a value, its rate, its target
    constexpr uint32_t kClamp = BB_EXE(0x8200E744, 0x8200E7A4);     // float: 1/30, the game's clamp
    constexpr float kLongestFrame = 1.0f / 15;

    float loadFloat(const uint8_t* base, uint32_t a) { return std::bit_cast<float>(__builtin_bswap32(*(const uint32_t*)(base + a))); }
    void storeFloat(uint8_t* base, uint32_t a, float v) { *(uint32_t*)(base + a) = __builtin_bswap32(std::bit_cast<uint32_t>(v)); }

    // The gameplay tick (+172) for a rate, if the game object is made and its tick is one of the two
    // this sets; otherwise it is left (the game keeps its speed)
    bool setTick(uint8_t* base, uint32_t fps)
    {
        if (!g_gameObject) return true; // set when it is made
        const uint32_t at = g_gameObject + 172;
        const float step = loadFloat(base, at);
        if (std::fabs(step - 1.0f / 30) > 1e-6f && std::fabs(step - 1.0f / 60) > 1e-6f)
        {
            warn("[game] the gameplay tick at %08X is %f s, neither 1/30 nor 1/60: left as it is", at, step);
            return false;
        }
        storeFloat(base, at, 1.0f / float(fps));
        return true;
    }
}

namespace frame_rate
{
    void set(uint32_t fps)
    {
        std::lock_guard guard(g_lock);
        g_chosen = fps;
        g_present = fps;
        g_fps = g_sessions > 0 ? kSessionSteps : fps;
    }

    uint32_t get() { return g_fps; }

    void consoleFrameClamp() { g_consoleClamp = true; }

    double longestFrame() { return g_consoleClamp || g_inSession ? 1.0 / 30 : double(kLongestFrame); }

    bool inOnlineSession()
    {
        std::lock_guard guard(g_lock);
        return g_sessions > 0;
    }

    void onlineSession(bool begins)
    {
        std::lock_guard guard(g_lock);
        const bool before = g_sessions > 0;
        g_sessions = std::max(0, g_sessions + (begins ? 1 : -1));
        const bool now = g_sessions > 0;
        g_inSession = now;
        if (before == now || g_chosen == kSessionSteps) return;
        g_fps = now ? kSessionSteps : g_chosen;
        setTick(mem::base, g_fps);
        if (now)
            info("[game] gameplay steps at %u a second while in an online session: both games must step at the same rate "
                 "(the screen stays at %u frames a second; %u steps again once it is over)",
                 kSessionSteps, g_chosen, g_chosen);
        else info("[game] %u gameplay steps a second again: the online session is over", g_chosen);
    }
}

// The game clock's advance, once a frame: a frame counts its own time up to 1/15 s, not 1/30, but in
// an online session 1/30 as on the console
PPC_FUNC(sub_823F8F68)
{
    const float value = loadFloat(base, kSmoothed), rate = loadFloat(base, kSmoothed + 4), target = loadFloat(base, kSmoothed + 8);
    __imp__sub_823F8F68(ctx, base);
    const float frame = loadFloat(base, kFrameTime);
    if (!(frame > loadFloat(base, kClamp)) || g_consoleClamp)
        return; // what the game did stands
    if (g_inSession)
    {
        static std::atomic<bool> told{ false };
        if (!told.exchange(true))
            info("[game] a frame took %.1f ms in an online session: the game clock counts it as the console's 33.3 ms, "
                 "two steps at most, as it does all session",
                 frame * 1000.0);
        return;
    }
    ctx.r3.u32 = 8; // the game's own option of a fixed 1/30 a frame (a developer's): it keeps it
    __imp__sub_82258A90(ctx, base);
    if (ctx.r3.u8)
        return;
    const float delta = std::min(frame, kLongestFrame);
    storeFloat(base, kClock + 4, delta);
    storeFloat(base, kClock + 8, delta);
    if (rate != 0.0f)
        storeFloat(base, kSmoothed, value + (target - value) * rate * delta);
    static std::atomic<bool> said{ false };
    if (!said.exchange(true))
        info("[game] a frame took %.1f ms: the game clock counts it as %.1f ms, not the console's 33.3, so the game keeps "
             "its speed below 30 frames a second (--console-frame-clamp: the console's way)",
             frame * 1000.0, delta * 1000.0);
}

// D3D's swap queue: r3 packs the present interval in bits 8-11 (with a late threshold and a release
// value, left as they are)
PPC_FUNC(sub_8241A410)
{
    const uint32_t asked = ctx.r3.u32;
    const uint32_t interval = (ctx.r3.u32 >> 8) & 0xF;
    if (g_present == 60 && interval == 2)
        ctx.r3.u32 = (ctx.r3.u32 & ~0xF00u) | 0x100u;
    // A test's slow machine: BB_TEST_PRESENT_INTERVAL=3 or 4 holds every frame for that many vblanks
    // (20 or 15 frames a second; docs/testing.md)
    static const uint32_t forced = [] {
        const char* e = getenv("BB_TEST_PRESENT_INTERVAL");
        return e ? uint32_t(std::clamp(atoi(e), 1, 4)) : 0u;
    }();
    if (forced)
    {
        ctx.r3.u32 = (ctx.r3.u32 & ~0xF00u) | (forced << 8);
        // And how many steps the game took, from its own count (the game object's +164, one a step),
        // and how evenly they fell on the frames: with 60 frames a second and 30 steps, every other
        // frame should have one, and a step a frame early or late shows as a judder
        static auto from = std::chrono::steady_clock::now();
        static uint32_t stepsFrom = 0, stepsAtSwap = 0, sinceStep = 0;
        static uint32_t byCount[3] = {}, uneven = 0;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - from).count();
        if (const uint32_t object = g_gameObject)
        {
            const uint32_t steps = __builtin_bswap32(*(const uint32_t*)(base + object + 164));
            const float tick = loadFloat(base, object + 172);
            const uint32_t taken = steps - stepsAtSwap;
            stepsAtSwap = steps;
            const double framesPerStep = 60.0 / forced * tick;
            sinceStep++;
            byCount[std::min(taken, 2u)]++;
            if (taken > 0 && stepsFrom)
            {
                if (framesPerStep >= 1.5 && (taken > 1 || std::fabs(sinceStep - framesPerStep) > 0.5))
                    uneven++;
                sinceStep = 0;
            }
            if (seconds >= 10.0)
            {
                if (stepsFrom)
                    info("[game] test: %u gameplay steps in %.1f s of 1/%.0f s each: %.0f%% speed; frames with no step %u, "
                         "one %u, more %u; a step a frame early or late %u times",
                         steps - stepsFrom, seconds, 1.0 / tick, 100.0 * (steps - stepsFrom) * tick / seconds, byCount[0],
                         byCount[1], byCount[2], uneven);
                from = now, stepsFrom = steps;
                byCount[0] = byCount[1] = byCount[2] = uneven = 0;
            }
        }
    }
    static uint32_t last = ~0u, changes = 0;
    if (asked != last && changes < 64)
    {
        last = asked, changes++;
        info("[gpu] swap argument %08X: present interval %u (the game asks for %u)", asked, (ctx.r3.u32 >> 8) & 0xF, interval);
    }
    __imp__sub_8241A410(ctx, base);
}

// The game object's constructor: it sets the gameplay tick (+172) to 1/30 s
PPC_FUNC(sub_82274628)
{
    const uint32_t self = ctx.r3.u32;
    __imp__sub_82274628(ctx, base);
    std::lock_guard guard(g_lock);
    g_gameObject = self; // made once (an online session that starts later sets its tick again)
    if (g_fps != 60)
        return;
    const float step = loadFloat(base, self + 172);
    if (std::fabs(step - 1.0f / 30) > 1e-6f)
    {
        // not what this expects: leave it (the game keeps its speed, but shows each step twice)
        warn("[game] the gameplay tick at %08X is %f s, not 1/30: left as it is", self + 172, step);
        g_gameObject = 0; // and leave it in a session too
        return;
    }
    storeFloat(base, self + 172, 1.0f / 60);
    info("[game] gameplay tick 1/60 s, for 60 fps (game object %08X)", self);
}
