#pragma once
// View (Back) held with Y pressed: the controller's way to the friend-code panel (#223), where it
// was the Guide button until 2026-12-04. Steam and the system take Guide for themselves, so a
// press of it opened both. The chord counts only while the panel can be opened (online play
// connected, no match or practice being played, the overlay closed): input.cpp asks with `armed`.
//
// The game should not see the chord, so a press of View is held back from it for up to kWindow:
// Y pressed in that time (or with View, in the same look at the controller) is the chord, and the
// game sees neither until each is let go. View let go sooner is a tap, which the game gets once it
// is let go, for kTap. View still held after kWindow goes to the game from then on, and Y pressed
// while it is still held is the chord all the same: the game has seen View then, but not Y.
// Y pressed first and View after is no chord: Y has reached the game by then.
// Until 2026-12-04 the window was 0.1 s and Y after it was the game's: nobody holds View and then
// presses Y that fast, and on Windows the panel never opened (the maintainer's test, round 3).
// Standard headers only: tests/code_chord_test.cpp builds it alone.
#include <cstdint>

namespace hid
{
    struct CodeChord
    {
        static constexpr uint16_t kBack = 0x0020, kY = 0x8000; // XINPUT_GAMEPAD_BACK, _Y
        static constexpr double kWindow = 0.5; // seconds a press of View waits for Y before the game gets it
        static constexpr double kTap = 0.1;    // seconds the game gets a tap of View, once let go

        double waitingSince = -1; // View went down then, and the game hasn't seen it yet
        double tapUntil = -1;     // the game sees View until then: a tap, let go while it waited
        bool viewDown = false;    // View went down while armed and is still held: Y now is the chord
        uint16_t hidden = 0;      // View and Y after the chord, until each is let go
        uint16_t last = 0;        // the buttons at the previous look

        // One look at the controller: `now` is what is held. Returns whether the chord was pressed
        // this time; `seen` is what the game is to get.
        bool step(double t, uint16_t now, bool armed, uint16_t& seen)
        {
            const uint16_t pressed = now & uint16_t(~last);
            last = now;
            hidden &= now;
            bool fired = false;
            if ((pressed & kBack) && armed && (!(now & kY) || (pressed & kY)))
            {
                waitingSince = t;
                viewDown = true;
            }
            if (!(now & kBack)) viewDown = false;
            if (viewDown && armed && (pressed & kY))
            {
                waitingSince = -1;
                viewDown = false;
                hidden |= kBack | kY;
                fired = true;
            }
            if (waitingSince >= 0)
            {
                if (!(now & kBack))
                {
                    waitingSince = -1;
                    tapUntil = t + kTap;
                }
                else if (t - waitingSince >= kWindow)
                    waitingSince = -1;
            }
            seen = now & uint16_t(~hidden);
            if (waitingSince >= 0) seen &= uint16_t(~kBack);
            if (t < tapUntil) seen |= kBack;
            return fired;
        }
    };
}
