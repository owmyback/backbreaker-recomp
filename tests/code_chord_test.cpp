// Checks runtime/hid/code_chord.h, View held with Y pressed for the friend-code panel (#223), with
// X for the online name's and with B for a report's: the chord fires and the game sees neither button, a tap of View
// reaches the game late, View held reaches it after the window, and nothing is held back while the
// chord can't open the panel. No game files, no generated headers:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/code_chord_test.cpp -o build/code_chord_test
#include "../runtime/hid/code_chord.h"

#include <cstdio>

using hid::CodeChord;

static int failures = 0, checks = 0;

static void check(bool ok, const char* what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what);
    }
}

namespace
{
    constexpr uint16_t kBack = CodeChord::kBack, kB = CodeChord::kB, kX = CodeChord::kX, kY = CodeChord::kY, kA = 0x1000;
    constexpr double kLook = 1.0 / 60; // the presenter looks once a frame

    struct Run
    {
        CodeChord chord;
        double t = 10;
        bool fired = false;
        uint16_t which = 0; // the button of the last chord
        uint16_t seen = 0;
        // Holds `buttons` for `seconds`, looking every kLook; what the game saw, ORed and ANDed
        uint16_t any = 0, all = 0xFFFF;
        void hold(uint16_t buttons, double seconds, uint16_t armed = kB | kX | kY)
        {
            any = 0;
            all = 0xFFFF;
            for (double end = t + seconds; t < end - 1e-9; t += kLook)
            {
                if (const uint16_t b = chord.step(t, buttons, armed, seen))
                {
                    fired = true;
                    which = b;
                }
                any |= seen;
                all &= seen;
            }
        }
    };
}

int main()
{
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack, 0.1);
        r.hold(kBack | kX, 0.3);
        check(r.fired && r.which == kX, "View held, then X: the name chord");
        check(!(r.any & (kBack | kX)), "the game sees neither button of the name chord");
        r.hold(kBack, 0.2);
        check(!(r.any & kBack), "View stays hidden after the chord until it is let go");
        r.hold(0, 0.2);
        r.fired = false;
        r.hold(kX, 0.1);
        r.hold(kX | kBack, 0.2);
        check(!r.fired, "X first and View after: no chord, X has reached the game");
        r.hold(0, 0.2);
        r.hold(kBack, 0.1);
        r.hold(kBack | kX | kY, 0.2);
        check(r.which == kY, "X and Y together: the friend code's chord");
        check(!(r.any & kY) && (r.any & kX), "only the chord's button is held back: X goes to the game");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack, 0.03);
        check(!(r.any & kBack), "View pressed: the game doesn't see it yet");
        r.hold(kBack | kY, 0.3);
        check(r.fired, "Y pressed while View waits: the chord");
        check(!(r.any & (kBack | kY)), "the game sees neither button while they stay held");
        r.hold(kBack, 0.2);
        check(!(r.any & kBack), "View still held after Y is let go: still hidden");
        r.hold(0, 0.2);
        r.fired = false;
        r.hold(kBack, 0.7);
        check((r.seen & kBack) && !r.fired, "a later press of View alone is a new press, which the game gets after the window");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack | kY, 0.2);
        check(r.fired && !(r.any & (kBack | kY)), "View and Y in the same look: the chord");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack, 0.05);
        check(!(r.any & kBack), "a tap of View: held back while it waits");
        r.hold(0, CodeChord::kTap);
        check((r.all & kBack) && !r.fired, "let go in time: the game gets the tap, for kTap");
        r.hold(0, 0.1);
        check(!(r.any & kBack), "and then it is let go for the game too");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack, 0.3);
        check(!(r.any & kBack), "View held a while, as a person does before pressing Y: still held back");
        r.hold(kBack | kY, 0.2);
        check(r.fired && !(r.any & (kBack | kY)), "Y 0.3 s after View: the chord, and the game saw neither");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack, 0.8);
        check(r.seen & kBack, "View held past the window: the game has it");
        r.hold(kBack | kY, 0.2);
        check(r.fired && !(r.any & kY) && !(r.seen & kBack), "Y while View is still held: the chord all the same; Y hidden, View let go for the game");
        r.hold(0, 0.2);
        r.fired = false;
        r.hold(kY, 0.2);
        check(!r.fired && (r.all & kY), "Y alone afterwards is the game's");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack, 0.3);
        r.hold(0, 0.05);
        r.hold(kY, 0.2);
        check(!r.fired && (r.all & kY), "View let go before Y: no chord");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kY, 0.1);
        r.hold(kY | kBack, 0.2);
        check(!r.fired && (r.all & kBack) && (r.all & kY), "Y first, then View: no chord, both the game's");
    }
    {
        Run r;
        r.hold(0, 0.5, 0);
        r.hold(kBack, 0.05, 0);
        check(r.all & kBack, "not armed (a match, offline): View reaches the game at once");
        r.hold(kBack | kY, 0.2, 0);
        check(!r.fired && (r.all & kY), "and View with Y is the game's");
        r.hold(0, 0.2, 0);
        r.hold(kBack, 0.1, 0);
        r.hold(kBack | kY, 0.2, kX | kY);
        check(!r.fired, "armed only after View went down: no chord");
    }
    {
        Run r;
        r.hold(0, 0.5, kY);
        r.hold(kBack, 0.1, kY);
        r.hold(kBack | kX, 0.3, kY);
        check(!r.fired && (r.any & kX), "only Y armed (a match lobby): View with X is the game's");
        r.hold(0, 0.2, kY);
        r.hold(kBack, 0.1, kY);
        r.hold(kBack | kY, 0.2, kY);
        check(r.fired && r.which == kY, "and View with Y still opens the friend-code panel");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kBack, 0.1);
        r.hold(kBack | kB, 0.3);
        check(r.fired && r.which == kB, "View held, then B: the report chord");
        check(!(r.any & (kBack | kB)), "the game sees neither button of the report chord (B is its Back)");
        r.hold(0, 0.2);
        r.hold(kBack, 0.1);
        r.hold(kBack | kB | kX, 0.2);
        check(r.which == kX, "X and B together: the name's chord, and B goes to the game");
        check(!(r.any & kX) && (r.any & kB), "only the chord's button is held back");
    }
    {
        Run r;
        r.hold(0, 0.5, kX | kY);
        r.hold(kBack, 0.1, kX | kY);
        r.hold(kBack | kB, 0.3, kX | kY);
        check(!r.fired && (r.any & kB), "B not armed (nobody to report): View with B is the game's");
    }
    {
        Run r;
        r.hold(0, 0.5);
        r.hold(kA | kBack, 0.03);
        check((r.any & kA) && !(r.any & kBack), "other buttons are not held back");
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
