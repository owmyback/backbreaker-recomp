#pragma once
// Which host controller is which of the game's users (0-3). Only user 0 is signed in to the
// player's profile (kernel/xam.cpp), and the game takes for its player whichever controller
// presses Start at the title screen: with two controllers in SDL's order, Start on the second gave
// "not signed in" and a request for the sign-in screen, which the runtime doesn't have (#110,
// 2026-12-04: a DualSense listed first, the Xbox controller the player picked up second; a Steam
// Deck's own controls with a controller plugged in are the same). So the first controller to press a
// button becomes user 0, and the player's profile and saves go with it.
//
// A controller keeps its user from when it connects until it disconnects; a new one takes the
// lowest free user, in SDL's order. So at start the users follow SDL's order, and once one
// controller has pressed a button (anything but Guide, which the system takes) and it isn't user
// 0, it and user 0's controller change places, once. A controller that goes and comes back
// takes the lowest free user, its own if no other came meanwhile.
// Standard headers only: tests/user_slots_test.cpp builds it alone.
#include <cstdint>

namespace hid
{
    struct UserSlots
    {
        static constexpr int kUsers = 4;
        uint32_t id[kUsers] = {}; // the controller's SDL instance id (never 0) for each user; 0 = none
        bool settled = false;     // a controller has pressed a button: user 0 stays whose it is

        // SDL's list of controllers now. Bits of `gone`: users whose controller left (free now);
        // bits of `came`: users a new controller took.
        void update(const uint32_t* ids, int count, uint8_t& gone, uint8_t& came)
        {
            gone = came = 0;
            for (int u = 0; u < kUsers; u++)
            {
                if (!id[u]) continue;
                bool present = false;
                for (int i = 0; i < count && !present; i++) present = ids[i] == id[u];
                if (!present)
                {
                    id[u] = 0;
                    gone |= uint8_t(1u << u);
                }
            }
            for (int i = 0; i < count; i++)
            {
                if (!ids[i] || has(ids[i])) continue;
                for (int u = 0; u < kUsers; u++)
                    if (!id[u])
                    {
                        id[u] = ids[i];
                        came |= uint8_t(1u << u);
                        break;
                    }
            }
        }

        // Which users' controllers have a button down now. Until one has, the first found becomes
        // user 0: returns the user it was, whose place user 0's controller (if any) takes; -1 when
        // nothing changes places.
        int firstPress(const bool* pressing)
        {
            if (settled) return -1;
            for (int u = 0; u < kUsers; u++)
                if (id[u] && pressing[u])
                {
                    settled = true;
                    if (u == 0) return -1;
                    const uint32_t first = id[u];
                    id[u] = id[0];
                    id[0] = first;
                    return u;
                }
            return -1;
        }

        bool has(uint32_t controller) const
        {
            for (uint32_t i : id)
                if (i == controller) return true;
            return false;
        }
    };
}
