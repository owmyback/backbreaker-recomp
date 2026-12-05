#pragma once
// game/settings.ini: the player's own settings, plain key=value lines (issues #9, #115, #89). game/ is
// gitignored, so this is per-machine state, not project data. Every key the runtime knows is in
// Settings, so writing the file back (the window does when it closes) keeps all of them.
#include <cstdint>
#include <string>

namespace settings
{
    constexpr const char* kPath = "game/settings.ini";

    enum class MemoryExport { Auto, Import, Staging };
    // "auto", "import", "staging": the words in the file and after --memory-export
    const char* name(MemoryExport m);
    // false when the text is none of the three (out is left alone)
    bool parse(const std::string& text, MemoryExport& out);

    struct Settings
    {
        // The window (#9). In fullscreen, width and height are the size it had before.
        int width = 1280, height = 720;
        int x = 0, y = 0;
        bool hasPosition = false;
        bool fullscreen = false;
        // Render scale of the 3D scenes, 1-4 (#115; what it does: docs/runtime.md). Windowed runs
        // only; --resolution-scale overrides it for one run and leaves the file alone.
        uint32_t resolutionScale = 1;
        // Frames a second, 30 (the console's) or 60 (#89; what it changes: docs/runtime.md, "Frame
        // rate"). Windowed runs only; --fps overrides it for one run and leaves the file alone.
        uint32_t fps = 60;
        // Anisotropic filtering for the textures the game minifies with mips, 1 (off: what the game
        // asks for) to 16. The game asks for it on only a few textures, so without it the field
        // blurs toward the horizon, as on the console; 16 costs nothing measurable (#82). Windowed
        // runs only; --anisotropy overrides it for one run and leaves the file alone.
        uint32_t anisotropy = 16;
        // Render matches at 1280x720 instead of the game's 1152x640 stretched to 1280x720 (what that
        // changes: docs/runtime.md). Windowed runs only; --native-720p overrides it for one run.
        bool native720p = true;
        // Leave out the two boot logo movies (505 Games, NaturalMotion; about 21 s). Windowed runs
        // only (headless runs skip them); --skip-intro overrides it for one run.
        bool skipIntro = false;
        // The game's own frames a second and speed in the top-left corner (#146; what speed means:
        // gpu/frame_stats.h). Windowed runs only; --show-fps overrides it for one run.
        bool showFps = false;
        // The game's own achievements list (F1 or the controller's Guide button) and its "Achievement
        // unlocked" pop-up (#101). Off since RecompLauncher shows them for players who start the game
        // from it (#178): on is for players who don't. Unlocks are recorded either way, and
        // --achievements prints them. Windowed runs only; --show-achievements overrides it for one run.
        bool showAchievements = false;
        // The timing reports in the log, for a performance report (#185; timing_reports.h): what
        // BB_PERF=1, BB_CP_TIME=1 and BB_GPU_TIME=1 turn on. Windowed runs only;
        // --timing-reports overrides it for one run.
        bool timingReports = false;
        // How memory export's writes reach guest memory (#185; what the two ways are:
        // docs/runtime.md, "Memory export's two ways"). Auto and Import hand the graphics driver
        // guest memory itself where it takes it; Staging always goes through the renderer's own
        // buffer. Auto is Import for now: it is there so the default can change per graphics card
        // without changing what a player chose. Windowed runs only; --memory-export overrides it.
        MemoryExport memoryExport = MemoryExport::Auto;
        // Online play (roadmap phase 12; docs/multiplayer.md). Off unless the player turns it on,
        // because on means every start of the game contacts the session service that
        // online_server names (host or host:port), the project's (kProjectServer) when it is
        // empty. online_name is what other players see: 1 to 15 printable ASCII characters. The
        // game asks for it at the first online start, and the player can change it at the menus
        // (kernel/online_name.cpp); without one, other players see "Player" and four digits.
        // Windowed runs only; --online and --online-name override them for one run.
        bool online = false;
        std::string onlineName;
        std::string onlineServer;
        // The session service's public key, 64 hexadecimal characters, as the service prints it
        // when it starts: the game believes nobody at online_server's address who doesn't hold
        // its secret half. No online play without it; empty, kProjectServerKey when the server is
        // the project's. --online-key overrides it for one run.
        std::string onlineServerKey;
        // online_record: every match datagram the game receives goes to a file in the logs
        // folder (online/record.h), for a test match between people (#214). Off unless set;
        // --online-record turns it on for one run.
        bool onlineRecord = false;
    };

    // The project's session service (docs/privacy.md, docs/online-protocol.md "A public
    // instance"): what online=1 connects to while online_server is empty. Its key is used only
    // with its name, so a server named without a key gets none, and the handshake says so.
    // Saved settings keep the two empty, so a release that moves the service moves every game.
    constexpr const char* kProjectServer = "play.owmybackbreaker.com";
    constexpr const char* kProjectServerKey = "5dd9123a2da2f79701f3de9f16ef71cb1afa6db283e2a52461aea3a7fa7eaa3b";
    // server (host or host:port) is the project's: its name, either case, with or without :31000
    bool isProjectServer(const std::string& server);

    constexpr size_t kMaxOnlineName = 15, kMaxOnlineServer = 100;
    // What online_name and online_server may hold, so that neither a name with control characters
    // reaches other players nor anything but a host name and a port reaches the name lookup
    bool validOnlineName(const std::string& text);
    bool validOnlineServer(const std::string& text);
    bool validOnlineServerKey(const std::string& text);

    // No file or no key: the defaults above. A value out of range gets a warning and the nearest
    // valid one (for fps, the default). Keys may have spaces around them (the file is edited by hand).
    Settings load(const std::string& path = kPath);

    // false (and a warning) when the file cannot be written
    bool save(const Settings& s, const std::string& path = kPath);

    // The online name the player chose in the game (kernel/online_name.cpp): written to the file
    // now, and kept by every later save in this run (the window's, when it closes, writes the
    // settings it read at the start). Any thread.
    bool chooseOnlineName(const std::string& name, const std::string& path = kPath);
}
