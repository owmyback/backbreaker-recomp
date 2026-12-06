// Controller input (XAM): up to 4 host controllers through SDL3 (users 0-3), plus scripted
// presses (--press), one script per pad. Structures follow XInput / Xenia's xam_input.cc.
#include "hid.h"
#include "code_chord.h"
#include "press_script.h"
#include "user_slots.h"
#include "../kernel/import_support.h"
#include "../log.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

using namespace mem;

namespace
{
    constexpr uint32_t ERROR_SUCCESS = 0;
    constexpr uint32_t ERROR_DEVICE_NOT_CONNECTED = 0x48F;
    constexpr uint32_t ERROR_EMPTY = 0x10D2;
    constexpr uint32_t kAnyUser = 0xFF;

    struct Pad { uint16_t buttons = 0; uint8_t lt = 0, rt = 0; int16_t lx = 0, ly = 0, rx = 0, ry = 0; };

    std::atomic<uint32_t> g_packet{0};

    // ---- Scripted presses (the parsing is in press_script.h) ----
    constexpr uint16_t XINPUT_KEYSTROKE_KEYDOWN = hid::kKeystrokeKeyDown,
                       XINPUT_KEYSTROKE_KEYUP = hid::kKeystrokeKeyUp;

    // The overlay (the achievements list, the keyboard panel) takes the controllers while it is
    // open: the game then reads a neutral pad, and the overlay reads the button presses. A
    // scripted press that begins while it has them is the overlay's too, for its whole hold: the A
    // that picks the panel's "Done" must not press the game's button under it next.
    std::atomic<bool> g_captured{false};
    std::atomic<double> g_captureFrom{1e300}, g_captureTo{-1e300}; // the latest capture, in now()'s seconds
    bool overlayOwns(double pressAt)
    {
        return pressAt >= g_captureFrom.load(std::memory_order_relaxed) && pressAt < g_captureTo.load(std::memory_order_relaxed);
    }
    const auto g_start = std::chrono::steady_clock::now();

    double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count(); }

    // ---- Host controllers (snapshot written by pollGamepads, read by the guest) ----
    constexpr int kMaxUsers = 4;
    static_assert(kMaxUsers == hid::kMaxScriptPads, "a script can name every pad the runtime reads");
    struct HostPad
    {
        bool connected = false;
        Pad pad;
        uint32_t keys = 0;          // keystroke state: bit per entry of kKeys
        uint16_t rumbleLeft = 0, rumbleRight = 0;
        bool rumbleDirty = false;
        double rumbleSent = 0;
    };
    std::mutex g_hostLock;
    HostPad g_host[kMaxUsers];
    std::atomic<bool> g_virtualPad{false};
    // One script per pad, and which pads a script gave a press to: a scripted pad counts as a
    // connected one, so a headless run with `--press "2:a@30"` has the game see a second pad (#110).
    std::mutex g_scriptLock;
    hid::Script g_script[kMaxUsers];
    std::atomic<bool> g_scriptPad[kMaxUsers];
    struct RealKey { uint16_t vk, flags; uint8_t user; };
    std::deque<RealKey> g_realKeys; // keystrokes from real controllers, oldest first

    // A press on pad 0 is logged as it always was; any other pad says which.
    void logScriptedPress(int pad, const char* name, const char* suffix = "")
    {
        if (pad) info("[hid] scripted press: pad %d %s%s", pad, name, suffix);
        else info("[hid] scripted press: %s%s", name, suffix);
    }

    bool connected(uint32_t user)
    {
        std::lock_guard guard(g_hostLock);
        if (user == kAnyUser)
        {
            for (auto& h : g_host) if (h.connected) return true;
            if (g_virtualPad) return true;
            for (auto& s : g_scriptPad) if (s) return true;
            return false;
        }
        if (user >= kMaxUsers) return false;
        return g_host[user].connected || (user == 0 && g_virtualPad) || g_scriptPad[user];
    }

    Pad readPad(uint32_t user)
    {
        Pad p{};
        {
            std::lock_guard guard(g_hostLock);
            if (user < kMaxUsers && g_host[user].connected) p = g_host[user].pad;
        }
        if (user >= kMaxUsers) return p;
        if (g_captured.load(std::memory_order_relaxed)) return p; // the overlay's, scripted input too
        double t = now();
        std::lock_guard guard(g_scriptLock);
        const hid::Script& sc = g_script[user];
        for (auto& press : sc.presses)
            if (t >= press.at && t < press.at + hid::kHoldSeconds && !overlayOwns(press.at))
            {
                p.buttons |= press.button->mask; // scripted presses add to the real pad
                if (press.button->trigger == 1) p.lt = 255;
                if (press.button->trigger == 2) p.rt = 255;
            }
        for (auto& h : sc.sticks)
            if (t >= h.at && t < h.at + h.duration)
            {
                int16_t* axes[4] = { &p.lx, &p.ly, &p.rx, &p.ry };
                *axes[h.axis] = h.value; // scripted stick holds replace that axis
            }
        return p;
    }

    // XINPUT_GAMEPAD { u16 wButtons; u8 bLeftTrigger; u8 bRightTrigger; i16 sThumbLX, sThumbLY, sThumbRX, sThumbRY; }
    void writeGamepad(uint32_t g, const Pad& p)
    {
        write16(g + 0, p.buttons);
        write8(g + 2, p.lt);
        write8(g + 3, p.rt);
        write16(g + 4, uint16_t(p.lx));
        write16(g + 6, uint16_t(p.ly));
        write16(g + 8, uint16_t(p.rx));
        write16(g + 10, uint16_t(p.ry));
    }
}

// u32 XamInputGetCapabilities(u32 UserIndex, u32 Flags, XINPUT_CAPABILITIES* Caps)
GUEST_IMPORT(XamInputGetCapabilities)
{
    uint32_t user = ctx.r3.u32, caps = ctx.r5.u32;
    if (!connected(user)) { ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED; return; }
    write8(caps + 0, 1);  // Type: gamepad
    write8(caps + 1, 1);  // SubType: gamepad
    write16(caps + 2, 0); // Flags
    writeGamepad(caps + 4, { 0xFFFF, 0xFF, 0xFF, -1, -1, -1, -1 }); // every input is supported
    write16(caps + 16, 0xFFFF); // vibration motors
    write16(caps + 18, 0xFFFF);
    ctx.r3.u64 = ERROR_SUCCESS;
}

// u32 XamInputGetState(u32 UserIndex, u32 Flags, XINPUT_STATE* State)
GUEST_IMPORT(XamInputGetState)
{
    uint32_t user = ctx.r3.u32, state = ctx.r5.u32;
    if (!connected(user)) { ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED; return; }
    write32(state, g_packet++);
    writeGamepad(state + 4, readPad(user));
    ctx.r3.u64 = ERROR_SUCCESS;
}

// u32 XamInputSetState(u32 UserIndex, u32 Unknown, XINPUT_VIBRATION* Vibration)
// XINPUT_VIBRATION { u16 wLeftMotorSpeed; u16 wRightMotorSpeed; } (left = low frequency)
GUEST_IMPORT(XamInputSetState)
{
    uint32_t user = ctx.r3.u32, vib = ctx.r5.u32;
    if (!connected(user)) { ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED; return; }
    if (vib && user < kMaxUsers)
    {
        std::lock_guard guard(g_hostLock);
        HostPad& h = g_host[user];
        uint16_t l = read16(vib), r = read16(vib + 2);
        if (l != h.rumbleLeft || r != h.rumbleRight) { h.rumbleLeft = l; h.rumbleRight = r; h.rumbleDirty = true; }
    }
    ctx.r3.u64 = ERROR_SUCCESS;
}

namespace hid
{
    bool setScript(const std::string& script)
    {
        std::lock_guard guard(g_scriptLock);
        ScriptError error;
        if (!parseScript(script, g_script, error))
        {
            warn("--press: bad item \"%s\" (%s); use [pad:]button@seconds or "
                 "[pad:]stick@seconds[:duration]; buttons: a b x y start back up down left right lb "
                 "rb lt rt ls rs; sticks: ls_/rs_ + left right up down; pads 0-3, pad 0 if left out",
                 error.item.c_str(), error.why.c_str());
            return false;
        }
        // A pad a script drives counts as connected, so a headless run with no real controller can
        // show the game a second pad (#110); XamInputGetCapabilities and the keystroke reads then
        // answer for it.
        size_t presses = 0, holds = 0;
        std::string pads;
        for (int u = 0; u < kMaxUsers; u++)
        {
            g_scriptPad[u] = !g_script[u].presses.empty() || !g_script[u].sticks.empty();
            if (!g_scriptPad[u]) continue;
            presses += g_script[u].presses.size();
            holds += g_script[u].sticks.size();
            pads += (pads.empty() ? "" : ",") + std::to_string(u);
        }
        info("[hid] scripted %zu button presses, %zu stick holds on pad(s) %s", presses, holds, pads.c_str());
        return true;
    }
}

// u32 XamInputGetKeystrokeEx(u32* UserIndex, u32 Flags, XINPUT_KEYSTROKE* Keystroke)
// XINPUT_KEYSTROKE { u16 VirtualKey; u16 Unicode; u16 Flags; u8 UserIndex; u8 HidCode; }
GUEST_IMPORT(XamInputGetKeystrokeEx)
{
    uint32_t pUser = ctx.r3.u32, ks = ctx.r5.u32;
    uint32_t user = pUser ? read32(pUser) : kAnyUser;
    if (!connected(user)) { ctx.r3.u64 = ERROR_DEVICE_NOT_CONNECTED; return; }
    {
        std::lock_guard guard(g_hostLock);
        for (auto it = g_realKeys.begin(); it != g_realKeys.end(); ++it)
        {
            if (user != kAnyUser && it->user != user) continue;
            write16(ks + 0, it->vk);
            write16(ks + 2, 0);
            write16(ks + 4, it->flags);
            write8(ks + 6, it->user);
            write8(ks + 7, 0);
            if (pUser) write32(pUser, it->user);
            g_realKeys.erase(it);
            ctx.r3.u64 = ERROR_SUCCESS;
            return;
        }
    }
    std::lock_guard guard(g_scriptLock);
    // The earliest press still waiting on any pad the caller will take (not the presses the overlay
    // took: takeMenuPresses logs those)
    const double t = now();
    int pad = -1;
    for (int u = 0; u < kMaxUsers; u++)
    {
        if (user != kAnyUser && u != int(user)) continue;
        hid::Script& sc = g_script[u];
        while (sc.nextKey < sc.keys.size() && sc.keys[sc.nextKey].at <= t && overlayOwns(sc.keys[sc.nextKey].pressAt))
            sc.nextKey++;
        if (sc.nextKey >= sc.keys.size() || sc.keys[sc.nextKey].at > t) continue;
        if (pad < 0 || sc.keys[sc.nextKey].at < g_script[pad].keys[g_script[pad].nextKey].at) pad = u;
    }
    if (pad < 0)
    {
        ctx.r3.u64 = ERROR_EMPTY;
        return;
    }
    const hid::KeyEvent& e = g_script[pad].keys[g_script[pad].nextKey++];
    write16(ks + 0, e.vk);
    write16(ks + 2, 0);
    write16(ks + 4, e.flags);
    write8(ks + 6, uint8_t(pad));
    write8(ks + 7, 0);
    if (pUser) write32(pUser, uint32_t(pad));
    if (e.flags & XINPUT_KEYSTROKE_KEYDOWN)
        logScriptedPress(pad, e.name);
    ctx.r3.u64 = ERROR_SUCCESS;
}

// ---- SDL3 backend ----
namespace
{
    // Keystrokes generated from real controllers: VK_PAD_* code and how the state is detected
    struct KeySource { uint16_t vk; uint16_t button; int axis; int sign; }; // button mask, or axis index (0 lx, 1 ly, 2 rx, 3 ry, 4 lt, 5 rt)
    constexpr KeySource kKeys[] = {
        { 0x5800, 0x1000, -1, 0 }, { 0x5801, 0x2000, -1, 0 }, { 0x5802, 0x4000, -1, 0 }, { 0x5803, 0x8000, -1, 0 }, // A B X Y
        { 0x5804, 0x0200, -1, 0 }, { 0x5805, 0x0100, -1, 0 },                                                   // RB LB
        { 0x5806, 0, 4, 1 }, { 0x5807, 0, 5, 1 },                                                               // LT RT
        { 0x5810, 0x0001, -1, 0 }, { 0x5811, 0x0002, -1, 0 }, { 0x5812, 0x0004, -1, 0 }, { 0x5813, 0x0008, -1, 0 }, // D-pad
        { 0x5814, 0x0010, -1, 0 }, { 0x5815, 0x0020, -1, 0 }, { 0x5816, 0x0040, -1, 0 }, { 0x5817, 0x0080, -1, 0 }, // start back ls rs
        { 0x5820, 0, 1, 1 }, { 0x5821, 0, 1, -1 }, { 0x5822, 0, 0, 1 }, { 0x5823, 0, 0, -1 },                       // left stick up down right left
        { 0x5830, 0, 3, 1 }, { 0x5831, 0, 3, -1 }, { 0x5832, 0, 2, 1 }, { 0x5833, 0, 2, -1 },                       // right stick
    };
    constexpr int kStickThreshold = 16384, kTriggerThreshold = 30; // XINPUT_GAMEPAD_TRIGGER_THRESHOLD

    bool keyDown(const KeySource& k, const Pad& p)
    {
        if (k.axis < 0) return p.buttons & k.button;
        int v = k.axis == 0 ? p.lx : k.axis == 1 ? p.ly : k.axis == 2 ? p.rx : k.axis == 3 ? p.ry : k.axis == 4 ? p.lt : p.rt;
        if (k.axis >= 4) return v > kTriggerThreshold;
        return k.sign > 0 ? v > kStickThreshold : v < -kStickThreshold;
    }

    int16_t stick(SDL_Gamepad* g, SDL_GamepadAxis a, bool invert)
    {
        int v = SDL_GetGamepadAxis(g, a);
        if (invert) v = -v; // SDL: +Y is down; XInput: +Y is up
        return int16_t(std::clamp(v, -32768, 32767));
    }

    Pad readSdl(SDL_Gamepad* g)
    {
        static const std::pair<SDL_GamepadButton, uint16_t> map[] = {
            { SDL_GAMEPAD_BUTTON_DPAD_UP, 0x0001 }, { SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x0002 }, { SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x0004 },
            { SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x0008 }, { SDL_GAMEPAD_BUTTON_START, 0x0010 }, { SDL_GAMEPAD_BUTTON_BACK, 0x0020 },
            { SDL_GAMEPAD_BUTTON_LEFT_STICK, 0x0040 }, { SDL_GAMEPAD_BUTTON_RIGHT_STICK, 0x0080 },
            { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x0100 }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x0200 },
            { SDL_GAMEPAD_BUTTON_SOUTH, 0x1000 }, { SDL_GAMEPAD_BUTTON_EAST, 0x2000 }, { SDL_GAMEPAD_BUTTON_WEST, 0x4000 },
            { SDL_GAMEPAD_BUTTON_NORTH, 0x8000 } };
        Pad p{};
        for (auto& [b, mask] : map)
            if (SDL_GetGamepadButton(g, b)) p.buttons |= mask;
        p.lt = uint8_t(std::clamp(int(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER)) * 255 / 32767, 0, 255));
        p.rt = uint8_t(std::clamp(int(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) * 255 / 32767, 0, 255));
        p.lx = stick(g, SDL_GAMEPAD_AXIS_LEFTX, false);
        p.ly = stick(g, SDL_GAMEPAD_AXIS_LEFTY, true);
        p.rx = stick(g, SDL_GAMEPAD_AXIS_RIGHTX, false);
        p.ry = stick(g, SDL_GAMEPAD_AXIS_RIGHTY, true);
        return p;
    }

    static_assert(hid::UserSlots::kUsers == kMaxUsers);
    static_assert(sizeof(SDL_JoystickID) == sizeof(uint32_t));
    hid::UserSlots g_slots;                   // which controller is which user (user_slots.h)
    SDL_Gamepad* g_open[kMaxUsers] = {};      // and its SDL handle
    bool g_sdlReady = false;

    // The overlay's presses from real controllers (g_captured, above). kGuideMask is outside the
    // XINPUT_GAMEPAD_* buttons the game sees.
    constexpr uint16_t kGuideMask = 0x0400, kCodeChordMask = 0x0800;
    constexpr uint32_t kNameChordMask = 0x10000;   // View held with X pressed: past the 16 bits of a controller's buttons
    constexpr uint32_t kReportChordMask = 0x20000; // View held with B pressed
    uint16_t g_menuHeld[kMaxUsers] = {};
    double g_menuRepeat[kMaxUsers] = {};      // when a held direction counts as pressed again
    uint16_t g_heldAtRelease[kMaxUsers] = {}; // buttons the game doesn't see until they are let go
    std::atomic<uint32_t> g_menuPresses{0};
    hid::CodeChord g_chord[kMaxUsers];        // View held with Y pressed: the friend-code panel; with X, the name's; with B, a report
    std::atomic<uint16_t> g_chordArmed{0}; // the buttons that make a chord with View now: any of Y, X and B
}

namespace hid
{
    void setVirtualPad(bool enabled) { g_virtualPad = enabled; }
    double secondsSinceLaunch() { return now(); }

    void initGamepads()
    {
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1"); // SIGINT/SIGTERM end the run (main.cpp)
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD))
        {
            warn("[hid] SDL gamepad support unavailable: %s", SDL_GetError());
            return;
        }
        g_sdlReady = true;
    }

    void pollGamepads()
    {
        if (!g_sdlReady) return;
        SDL_UpdateGamepads();
        // Users 0-3: a controller keeps its user while it is connected, a new one takes the lowest
        // free user, and the first to press a button becomes user 0 (user_slots.h)
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        uint8_t gone = 0, came = 0;
        g_slots.update(reinterpret_cast<const uint32_t*>(ids), ids ? count : 0, gone, came);
        SDL_free(ids);
        for (int u = 0; u < kMaxUsers; u++)
        {
            if ((gone >> u) & 1)
            {
                info("[hid] controller on user %d disconnected", u);
                if (g_open[u]) SDL_CloseGamepad(g_open[u]);
                g_open[u] = nullptr;
            }
            if ((came >> u) & 1)
            {
                g_open[u] = SDL_OpenGamepad(g_slots.id[u]);
                if (g_open[u]) info("[hid] controller on user %d: %s", u, SDL_GetGamepadName(g_open[u]));
                else g_slots.id[u] = 0; // tried again at the next look
            }
        }
        if (!g_slots.settled)
        {
            bool pressing[kMaxUsers] = {};
            for (int u = 0; u < kMaxUsers; u++) pressing[u] = g_open[u] && readSdl(g_open[u]).buttons != 0;
            if (const int was = g_slots.firstPress(pressing); was > 0)
            {
                // Everything kept for a user goes with its controller (the game's rumble too: at this
                // point it is the boot logos or the title screen)
                std::lock_guard guard(g_hostLock);
                std::swap(g_open[0], g_open[was]);
                std::swap(g_host[0], g_host[was]);
                std::swap(g_menuHeld[0], g_menuHeld[was]);
                std::swap(g_menuRepeat[0], g_menuRepeat[was]);
                std::swap(g_heldAtRelease[0], g_heldAtRelease[was]);
                std::swap(g_chord[0], g_chord[was]);
                g_host[0].rumbleDirty = g_host[was].rumbleDirty = true;
                if (g_open[was])
                    info("[hid] %s pressed a button first: it is user 0 now, the one signed in to the profile, and %s is user %d",
                         SDL_GetGamepadName(g_open[0]), SDL_GetGamepadName(g_open[was]), was);
                else
                    info("[hid] %s pressed a button first: it is user 0 now, the one signed in to the profile", SDL_GetGamepadName(g_open[0]));
            }
        }

        double t = now();
        std::lock_guard guard(g_hostLock);
        for (int u = 0; u < kMaxUsers; u++)
        {
            HostPad& h = g_host[u];
            if (!g_open[u])
            {
                if (h.connected) h = HostPad{}; // keys released, rumble off
                g_menuHeld[u] = g_heldAtRelease[u] = 0;
                g_chord[u] = {};
                continue;
            }
            h.connected = true;
            Pad raw = readSdl(g_open[u]);
            const bool captured = g_captured.load(std::memory_order_relaxed);
            // View held with Y pressed, for the friend-code panel, or with X, for the name's: what the
            // game gets of the two
            uint16_t chordSeen = raw.buttons;
            const uint16_t chord = g_chord[u].step(t, raw.buttons, captured ? 0 : g_chordArmed.load(std::memory_order_relaxed), chordSeen);
            // Menu presses for the overlay: button edges, the Guide (PS) button, and the left stick
            // pushed past half way counted as the d-pad
            uint16_t menu = raw.buttons;
            if (SDL_GetGamepadButton(g_open[u], SDL_GAMEPAD_BUTTON_GUIDE)) menu |= kGuideMask;
            if (raw.ly > 16384) menu |= 0x0001;
            if (raw.ly < -16384) menu |= 0x0002;
            if (raw.lx < -16384) menu |= 0x0004;
            if (raw.lx > 16384) menu |= 0x0008;
            uint16_t presses = menu & ~g_menuHeld[u];
            // A direction kept held presses again, after 0.4 s and then 8 times a second: a long
            // list, the keyboard's grid
            const uint16_t directions = menu & 0x000F;
            if (!directions || directions != (g_menuHeld[u] & 0x000F)) g_menuRepeat[u] = t + 0.4;
            else if (t >= g_menuRepeat[u])
            {
                presses |= directions;
                g_menuRepeat[u] = t + 0.125;
            }
            if (chord == hid::CodeChord::kY) presses |= kCodeChordMask;
            g_menuPresses.fetch_or(uint32_t(presses) | (chord == hid::CodeChord::kX ? kNameChordMask : 0) |
                                       (chord == hid::CodeChord::kB ? kReportChordMask : 0),
                                   std::memory_order_relaxed);
            g_menuHeld[u] = menu;
            // What the overlay was closed with (B on the list, A on the keyboard's Done) is still
            // down when the game gets the controllers back: it stays released until it is let go,
            // or the game would take it as a press of its own
            if (captured) g_heldAtRelease[u] = raw.buttons;
            else g_heldAtRelease[u] &= raw.buttons;
            Pad seen = raw;
            seen.buttons = chordSeen & uint16_t(~g_heldAtRelease[u]);
            h.pad = captured ? Pad{} : seen; // keys below release too
            // Keystroke edges
            for (size_t k = 0; k < std::size(kKeys); k++)
            {
                bool down = keyDown(kKeys[k], h.pad), was = (h.keys >> k) & 1;
                if (down == was) continue;
                h.keys ^= 1u << k;
                g_realKeys.push_back({ kKeys[k].vk, uint16_t(down ? XINPUT_KEYSTROKE_KEYDOWN : XINPUT_KEYSTROKE_KEYUP), uint8_t(u) });
                if (g_realKeys.size() > 256) g_realKeys.pop_front();
            }
            // Rumble: XInput vibration lasts until changed; SDL's needs refreshing
            bool on = h.rumbleLeft || h.rumbleRight;
            if (h.rumbleDirty || (on && t - h.rumbleSent > 0.5))
            {
                SDL_RumbleGamepad(g_open[u], h.rumbleLeft, h.rumbleRight, on ? 1000 : 0);
                h.rumbleDirty = false;
                h.rumbleSent = t;
            }
        }
    }

    void setInputCaptured(bool captured)
    {
        if (captured == g_captured.load(std::memory_order_relaxed)) return;
        if (captured)
        {
            g_captureFrom = now(); // first: no press is in (new from, old to)
            g_captureTo = 1e300;
        }
        else
            g_captureTo = now();
        g_captured = captured;
    }

    void setCodeChordsArmed(bool friendCode, bool name, bool report)
    {
        g_chordArmed.store(uint16_t((friendCode ? hid::CodeChord::kY : 0) | (name ? hid::CodeChord::kX : 0) | (report ? hid::CodeChord::kB : 0)),
                           std::memory_order_relaxed);
    }

    uint32_t takeMenuPresses()
    {
        uint32_t presses = g_menuPresses.exchange(0, std::memory_order_relaxed);
        if (!g_captured.load(std::memory_order_relaxed)) return presses;
        // Scripted presses that begin while the overlay has the controllers
        const double t = now();
        std::lock_guard guard(g_scriptLock);
        // One mask for every pad: the overlay is one cursor, and it does not care which pad moved it
        for (auto& sc : g_script)
            for (auto& press : sc.presses)
                if (!press.taken && t >= press.at && overlayOwns(press.at))
                {
                    press.taken = true;
                    presses |= press.button->mask;
                    logScriptedPress(press.pad, press.button->name, " (the overlay's)");
                }
        return presses;
    }

    void startInputThread()
    {
        std::thread([] {
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1"); // no window to have focus
            initGamepads();
            if (!g_sdlReady) return;
            for (;;)
            {
                SDL_PumpEvents();
                pollGamepads();
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
        }).detach();
    }
}
