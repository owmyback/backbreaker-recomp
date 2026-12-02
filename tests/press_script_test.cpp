// Checks runtime/hid/press_script.h: the --press script, and which pad each item lands on.
// #110 (local multiplayer with two controllers) added the "[pad:]" prefix: every press used to go
// to user 0, so a headless run had nothing to drive a second pad with. No game files, no SDL.
// Build:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/press_script_test.cpp -o build/press_script_test
#include "../runtime/hid/press_script.h"

#include <cstdio>
#include <string>

using namespace hid;

static int failures = 0, checks = 0;

static void expect(bool ok, const std::string& what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what.c_str());
    }
}

// Parses into fresh scripts and reports whether it parsed; `out` is empty when it did not.
static bool parse(const std::string& script, Script (&out)[kMaxScriptPads], ScriptError& error)
{
    for (auto& s : out) s = Script{};
    error = {};
    return parseScript(script, out, error);
}

static size_t totalPresses(const Script (&out)[kMaxScriptPads])
{
    size_t n = 0;
    for (auto& s : out) n += s.presses.size();
    return n;
}

// The button of the n-th press of one pad, by name
static const char* name(Script& s, size_t n)
{
    return n < s.presses.size() ? s.presses[n].button->name : "";
}

int main()
{
    Script out[kMaxScriptPads];
    ScriptError error;

    // ---- What --press has always meant: no pad number, so pad 0 ----
    {
        expect(parse("start@12,a@20,down@24.5", out, error), "an old route still parses");
        expect(out[0].presses.size() == 3 && totalPresses(out) == 3, "all three on pad 0");
        expect(out[0].presses[0].at == 12 && out[0].presses[1].at == 20 && out[0].presses[2].at == 24.5,
               "the times come through");
        expect(out[0].presses[2].button->mask == 0x0002, "down is the XInput d-pad mask");
        expect(out[0].keys.size() == 6, "one down and one up keystroke per press");
        bool sorted = true;
        for (size_t i = 1; i < out[0].keys.size(); i++)
            if (out[0].keys[i].at < out[0].keys[i - 1].at) sorted = false;
        expect(sorted, "the keystrokes are in time order");
        expect(out[0].keys[0].flags == kKeystrokeKeyDown && out[0].keys[1].flags == kKeystrokeKeyUp,
               "down then up");
        expect(out[0].keys[1].at == out[0].keys[0].at + kHoldSeconds &&
                   out[0].keys[1].vk == out[0].keys[0].vk && out[0].keys[1].pressAt == out[0].keys[0].at,
               "the up comes one hold after its own press began");
        expect(out[0].keys[0].pad == 0, "the keystroke says which pad it is on");
    }

    // ---- The pad prefix (#110) ----
    {
        expect(parse("a@10,2:b@5,3:start@6", out, error), "a script with pad numbers parses");
        expect(out[0].presses.size() == 1 && out[1].presses.empty() && out[2].presses.size() == 1 &&
                   out[3].presses.size() == 1,
               "each press lands on the pad its item named");
        expect(std::string(name(out[0], 0)) == "a" && std::string(name(out[2], 0)) == "b" &&
                   std::string(name(out[3], 0)) == "start",
               "and keeps its button");
        expect(out[2].presses[0].pad == 2 && out[2].keys[0].pad == 2, "the pad is remembered on both");
        expect(out[2].keys.size() == 2, "pad 2 gets its own keystrokes");
        expect(out[1].keys.empty(), "a pad nothing was scripted for stays empty");
    }
    {
        expect(parse("0:a@1", out, error), "pad 0 written out loud");
        expect(out[0].presses.size() == 1, "and it is pad 0");
    }
    {
        // Two pads' presses interleaved in one timeline: each pad keeps its own order
        expect(parse("2:a@30,1:x@10,2:b@40,1:y@20", out, error), "interleaved pads parse");
        expect(out[1].presses.size() == 2 && out[2].presses.size() == 2, "two each");
        expect(out[1].presses[0].at == 10 && out[1].presses[1].at == 20, "pad 1 in its own order");
        expect(out[2].presses[0].at == 30 && out[2].presses[1].at == 40, "pad 2 in its own order");
    }

    // ---- Sticks: the duration colon is after the '@', so it cannot be read as a pad ----
    {
        expect(parse("ls_right@5,2:ls_up@30:2.5,1:rs_down@10:0.3", out, error),
               "sticks with and without a pad and a duration");
        expect(out[0].sticks.size() == 1 && out[2].sticks.size() == 1 && out[1].sticks.size() == 1,
               "each stick hold on its pad");
        expect(out[0].sticks[0].duration == kHoldSeconds, "no duration means the button hold length");
        expect(out[2].sticks[0].duration == 2.5 && out[2].sticks[0].at == 30, "a duration is read");
        expect(out[2].sticks[0].axis == 1 && out[2].sticks[0].value == 32767, "ls_up is left stick +Y");
        expect(out[1].sticks[0].axis == 3 && out[1].sticks[0].value == -32768, "rs_down is right stick -Y");
        expect(out[1].sticks[0].pad == 1, "the stick hold remembers its pad");
        expect(out[0].sticks[0].pad == 0, "and pad 0 when it was not named");
        expect(out[2].presses.empty() && out[2].keys.empty(), "a stick is no keystroke");
    }

    // ---- Triggers are buttons, and pull fully ----
    {
        expect(parse("2:lt@7,rt@8", out, error), "triggers parse as buttons");
        expect(out[2].presses[0].button->trigger == 1 && out[0].presses[0].button->trigger == 2,
               "left and right trigger");
    }

    // ---- What is refused ----
    {
        struct Bad { const char* script; const char* why; };
        for (Bad b : { Bad{ "a", "no @ at all" },
                       Bad{ "a@20,,a@21", "an empty item between commas" },
                       Bad{ "q@1", "not a button name" },
                       Bad{ "ls_mid@1", "a stick direction that is not one" },
                       Bad{ "4:a@1", "pad 4 does not exist" },
                       Bad{ "10:a@1", "nor pad 10" },
                       Bad{ "x:a@1", "a pad that is not a number" },
                       Bad{ ":a@1", "a pad that is empty" },
                       Bad{ "2:", "nothing after the pad" },
                       // A prefix longer than one character is refused rather than read as a
                       // number: these used to wrap or go negative and write outside the pads.
                       Bad{ "00:a@1", "a pad with a leading zero: one digit, not two" },
                       Bad{ "-1:a@1", "a negative pad" },
                       Bad{ "1 :a@1", "a pad with a space after it" },
                       Bad{ "4294967297:a@1", "a pad number that wraps to 1" },
                       Bad{ "4294967295:a@1", "one that wraps to -1" },
                       Bad{ "99999999999999999999:a@1", "one that does not fit any int" } })
        {
            expect(!parse(b.script, out, error), b.why);
            expect(!error.why.empty(), std::string(b.why) + ": and says why");
        }
        expect(parse("a@1,q@2", out, error) == false && error.item == "q@2",
               "the report names the item that failed, not an earlier one");
        expect(totalPresses(out) == 1, "what parsed before the bad item is left for the caller to drop");
    }

    // ---- Empty script: nothing to do, no error ----
    {
        expect(parse("", out, error), "an empty script parses");
        expect(totalPresses(out) == 0 && out[0].keys.empty(), "and drives nothing");
        expect(parse("a@20,", out, error) && out[0].presses.size() == 1,
               "a comma at the end of the script is not an item, as it always was");
    }

    // ---- A time atof accepts, and the same sloppiness as before: not a number is 0 s ----
    {
        expect(parse("a@x", out, error) && out[0].presses[0].at == 0, "a bad time is 0 s, as it always was");
        expect(parse("2:a@-1", out, error) && out[2].presses[0].at == -1, "a negative time parses");
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
