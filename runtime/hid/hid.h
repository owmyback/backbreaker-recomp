#pragma once
#include <cstdint>
#include <string>

namespace hid
{
    // Scripted button presses for testing without a controller:
    // "start@10,a@14,2:down@16.5" presses each button at that many seconds after launch
    // (held 150 ms), reported both as pad state and as keystroke events. An item goes to pad 0
    // unless it names a pad first, so one script can drive pads 0-3 and a headless run can put a
    // second controller into a local match (#110). A pad a script drives counts as connected.
    // Returns false (and logs) on a malformed script.
    bool setScript(const std::string& script);
    // Seconds since launch: the clock --press uses (also --screenshot-at and --capture-at).
    double secondsSinceLaunch();

    // Host controllers through SDL3 (issue #6). SDL wants its events handled on one thread:
    // with a window that is the presenter's loop, which calls initGamepads() once after SDL_Init
    // and pollGamepads() every iteration. Headless runs call startInputThread() instead.
    void initGamepads();
    void pollGamepads();
    void startInputThread();
    // User 0 stays connected without a real controller (scripted / headless runs); the other pads
    // are connected when the script drives them.
    void setVirtualPad(bool enabled);

    // For the in-window overlay (#101). While captured, the game reads the controllers as neutral,
    // and a button held when the capture ends stays released for the game until it is let go.
    // takeMenuPresses() returns the buttons newly pressed on any real controller since the last
    // call: XINPUT_GAMEPAD_* masks (the left stick counts as the d-pad, and a direction kept held
    // presses again), plus 0x0400 for the Guide (PS) button, 0x0800 for View (Back) held with Y
    // pressed, 0x10000 for View held with X pressed and 0x20000 for View held with B pressed
    // (hid/code_chord.h). Scripted presses (--press) that begin while captured go to the overlay
    // as well, and not to the game.
    void setInputCaptured(bool captured);
    uint32_t takeMenuPresses();
    // Whether View with Y opens the friend-code panel now (View with X the name's, View with B a
    // report's): the overlay says so every frame. While one does, a press of View waits up to half
    // a second for its button before the game gets it, and the game sees neither button of the
    // chord (hid/code_chord.h).
    void setCodeChordsArmed(bool friendCode, bool name, bool report);
}
