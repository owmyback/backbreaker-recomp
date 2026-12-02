#pragma once
// The --press script: which button on which pad at how many seconds after launch.
//
// Parsing is here, header-only, with no SDL and no kernel around it, so a test can check it alone
// (tests/press_script_test.cpp, docs/testing.md). Each item is `[pad:]name@seconds[:duration]`;
// the pad number is new with #110 (local multiplayer with two controllers): before it every press
// went to user 0, so nothing could drive a second pad headless. `name@seconds` alone still means
// pad 0, which is what every existing route says.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace hid
{
    // XINPUT_GAMEPAD_* masks and VK_PAD_* virtual keys.
    // trigger: 1 left, 2 right (pulled fully for the hold)
    struct Button { const char* name; uint16_t mask; uint16_t vk; uint8_t trigger = 0; };
    inline constexpr Button kButtons[] = {
        { "up", 0x0001, 0x5810 }, { "down", 0x0002, 0x5811 }, { "left", 0x0004, 0x5812 }, { "right", 0x0008, 0x5813 },
        { "start", 0x0010, 0x5814 }, { "back", 0x0020, 0x5815 }, { "ls", 0x0040, 0x5816 }, { "rs", 0x0080, 0x5817 },
        { "lb", 0x0100, 0x5805 }, { "rb", 0x0200, 0x5804 },
        { "a", 0x1000, 0x5800 }, { "b", 0x2000, 0x5801 }, { "x", 0x4000, 0x5802 }, { "y", 0x8000, 0x5803 },
        { "lt", 0, 0x5806, 1 }, { "rt", 0, 0x5807, 2 },
    };
    struct Stick { const char* name; int axis; int16_t value; }; // a held stick: full deflection of one axis
    inline constexpr Stick kSticks[] = { // axis: 0 lx, 1 ly, 2 rx, 3 ry. XInput: +X right, +Y up
        { "ls_left", 0, -32768 }, { "ls_right", 0, 32767 }, { "ls_down", 1, -32768 }, { "ls_up", 1, 32767 },
        { "rs_left", 2, -32768 }, { "rs_right", 2, 32767 }, { "rs_down", 3, -32768 }, { "rs_up", 3, 32767 },
    };

    constexpr double kHoldSeconds = 0.15; // how long a scripted button press is held
    constexpr uint16_t kKeystrokeKeyDown = 0x0001, kKeystrokeKeyUp = 0x0002; // XINPUT_KEYSTROKE_*
    // The pads a script can drive: users 0-3, the four controllers the runtime reads (phase 5).
    // The prefix is one digit, so raising this needs a new syntax.
    constexpr int kMaxScriptPads = 4;

    struct Press { double at; const Button* button; int pad = 0; bool taken = false; }; // taken: by the overlay, once
    struct StickHold { double at, duration; int axis; int16_t value; int pad = 0; };
    // pressAt: when its press began, which is what the overlay's capture window is measured against
    struct KeyEvent { double at; uint16_t vk; uint16_t flags; const char* name; double pressAt; int pad = 0; };

    // One pad's script. `nextKey` is where the game's keystroke reads have got to.
    struct Script
    {
        std::vector<Press> presses;
        std::vector<StickHold> sticks;
        std::vector<KeyEvent> keys; // sorted by time
        size_t nextKey = 0;
    };

    struct ScriptError { std::string item, why; }; // the item that failed, and how

    // Parses "a@20,2:ls_right@25:1.5,3:start@30" into one Script per pad: each item is
    // `[pad:]name@seconds[:duration]`, and an item with no pad number is pad 0.
    // False on the first item that does not parse, with `error` set; what came before it is left in
    // `out`, and the caller is expected to report the item and refuse the run. Like the times
    // themselves, which are read with atof: "a@x" is a press at 0 s, as it always was.
    inline bool parseScript(const std::string& script, Script* out, ScriptError& error)
    {
        for (size_t p = 0; p < script.size();)
        {
            size_t q = script.find(',', p);
            std::string item = script.substr(p, q == std::string::npos ? std::string::npos : q - p);
            p = q == std::string::npos ? script.size() : q + 1;
            const size_t at = item.find('@');
            // A stick's duration colon comes after the '@', so a colon before it can only be the
            // pad number - which is why "2:ls_up@20:1.5" is not ambiguous.
            const size_t padColon = at == std::string::npos ? std::string::npos : item.find(':');
            size_t nameStart = 0;
            int pad = 0;
            if (padColon != std::string::npos && padColon < at)
            {
                nameStart = padColon + 1;
                if (padColon == 0)
                {
                    error = { item, "a pad number is expected before \":\"" };
                    return false;
                }
                // The pad is exactly one character. Checking that every character is a digit and
                // then reading it with atoi let a long number wrap: "4294967297:a@1" came out as
                // pad 1, and "99999999999999999999:a@1" as pad -1, which is not >= kMaxScriptPads
                // and so wrote in front of the array of pads.
                if (padColon != 1 || item[0] < '0' || item[0] >= '0' + kMaxScriptPads)
                {
                    error = { item, "there is no such pad: use 0-3, one digit" };
                    return false;
                }
                pad = item[0] - '0';
            }
            if (at == std::string::npos)
            {
                error = { item, "no \"@seconds\"" };
                return false;
            }
            const size_t nameLen = at - nameStart;
            const Button* button = nullptr;
            const Stick* stick = nullptr;
            for (auto& b : kButtons)
                if (nameLen == strlen(b.name) && item.compare(nameStart, nameLen, b.name) == 0) button = &b;
            for (auto& s : kSticks)
                if (nameLen == strlen(s.name) && item.compare(nameStart, nameLen, s.name) == 0) stick = &s;
            if (!button && !stick)
            {
                error = { item, "not a button name or a stick direction" };
                return false;
            }
            const double t = std::atof(item.c_str() + at + 1);
            Script& sc = out[pad];
            if (stick)
            {
                // stick@seconds[:duration]: hold the stick fully in that direction, then let go
                const size_t colon = item.find(':', at);
                const double duration = colon == std::string::npos ? kHoldSeconds : std::atof(item.c_str() + colon + 1);
                sc.sticks.push_back({ t, duration, stick->axis, stick->value, pad });
                continue;
            }
            sc.presses.push_back({ t, button, pad });
            sc.keys.push_back({ t, button->vk, kKeystrokeKeyDown, button->name, t, pad });
            sc.keys.push_back({ t + kHoldSeconds, button->vk, kKeystrokeKeyUp, button->name, t, pad });
        }
        for (int u = 0; u < kMaxScriptPads; u++)
            std::sort(out[u].keys.begin(), out[u].keys.end(),
                      [](auto& a, auto& b) { return a.at < b.at; });
        return true;
    }
}
