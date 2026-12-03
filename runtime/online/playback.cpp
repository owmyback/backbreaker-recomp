// The joining game's reserve of the host's frames (#223), counted and logged; nothing is changed.
//
// The client takes one gameplay step for each frame of the host's that has arrived, but only one
// while one to three wait, two while four or five do and all of them beyond that (sub_82275908;
// docs/multiplayer.md, "How a match is played over the network"). So after a hiccup it can stay up
// to three frames behind the host for the rest of a match, and everything its player does shows
// that much later, on top of the trip through the relay. A player who joined said the match felt
// slow while the game kept 30 frames a second at full speed. Every 30 seconds of a match the log
// says how many frames waited at each step, and how far behind that left the game on average.
#include "../log.h"

#if BB_TU2
#include <ppc_config.h>
#include <ppc_context.h>

#include <algorithm>
#include <array>
#include <cstdint>

extern "C" PPC_FUNC(__imp__sub_82275908);

namespace
{
    constexpr uint32_t kClientFlag = 0x82B7A88B; // byte: this machine joined a session (docs/multiplayer.md)
    constexpr uint32_t kWaiting = 0x82B7E514;    // u32: the host's frames that arrived and haven't been played
    constexpr uint32_t kReport = 900;            // steps: 30 seconds at the console's 30 a second

    // Only the thread that runs the game's steps calls the step: no lock
    std::array<uint32_t, 8> g_seen{}; // frames waiting at a step: 0 to 6, and more
    uint64_t g_left = 0;              // frames still waiting after the steps the game took
    uint32_t g_steps = 0;

    // How many steps the game takes for that many waiting (the rule in sub_82275908)
    uint32_t stepsFor(uint32_t waiting) { return waiting <= 1 ? waiting : waiting <= 3 ? 1 : waiting <= 5 ? 2 : waiting; }
}

// One of the match's fixed steps when this machine is in a session (host or client)
PPC_FUNC(sub_82275908)
{
    if (base[kClientFlag])
    {
        const uint32_t waiting = __builtin_bswap32(*(const uint32_t*)(base + kWaiting));
        g_seen[std::min<uint32_t>(waiting, 7)]++;
        g_left += waiting - stepsFor(waiting);
        if (++g_steps == kReport)
        {
            const double behind = double(g_left) / g_steps;
            info("[online] the host's frames waiting at each step, last 30 s: none %u, 1: %u, 2: %u, 3: %u, 4: %u, 5: %u, "
                 "6: %u, more: %u; %.2f left waiting after a step on average (%.0f ms behind the host)",
                 g_seen[0], g_seen[1], g_seen[2], g_seen[3], g_seen[4], g_seen[5], g_seen[6], g_seen[7], behind,
                 behind * 1000.0 / 30.0);
            g_seen = {};
            g_left = 0;
            g_steps = 0;
        }
    }
    __imp__sub_82275908(ctx, base);
}
#endif
