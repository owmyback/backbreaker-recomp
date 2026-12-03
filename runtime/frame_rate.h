#pragma once
// The frame rate (#89): 30 frames a second, the console's, or 60. What it changes: frame_rate.cpp and
// docs/runtime.md, "Frame rate".
#include <cstdint>

namespace frame_rate
{
    // The player's rate, before the game starts; 30 or 60 (main.cpp refuses anything else)
    void set(uint32_t fps);
    // The rate the game runs at now: the player's, or 30 in an online session
    uint32_t get();
    // An online session made or joined (true) or deleted (false). While there is one, the game
    // runs at 30 whatever the player chose: the host sends a frame for each gameplay step and the
    // client plays one back for each of its own, so the two must step at the same rate
    // (docs/multiplayer.md, "How a match is played over the network")
    void onlineSession(bool begins);
}
