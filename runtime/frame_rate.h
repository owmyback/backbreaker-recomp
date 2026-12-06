#pragma once
// The frame rate (#89): 30 frames a second, the console's, or 60. What it changes: frame_rate.cpp and
// docs/runtime.md, "Frame rate".
#include <cstdint>

namespace frame_rate
{
    // The player's rate, before the game starts; 30 or 60 (main.cpp refuses anything else)
    void set(uint32_t fps);
    // Gameplay steps a second now: the player's rate, or 30 in an online session (the screen keeps
    // the player's rate either way)
    uint32_t get();
    // --console-frame-clamp: a frame slower than 1/30 s counts as 1/30, as on the console (the game
    // in slow motion below 30 frames a second), not as its own time up to 1/15 s
    void consoleFrameClamp();
    // The longest a frame counts as on the game clock, in seconds: 1/15, or 1/30 with that
    double longestFrame();
    // An online session made or joined (true) or deleted (false). While there is one, the game
    // steps at 60 a second whatever the player chose: the host sends a frame for each gameplay step
    // and the client plays one back for each of its own, so the two must step at the same rate
    // (docs/multiplayer.md, "How a match is played over the network")
    void onlineSession(bool begins);
    bool inOnlineSession(); // one made or joined and not deleted yet (the count above)
}
