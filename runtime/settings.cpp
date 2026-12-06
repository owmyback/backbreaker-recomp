// game/settings.ini (issues #9, #115, #89): see settings.h.
#include "settings.h"
#include "log.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>

namespace settings
{
    namespace
    {
        std::string trim(const std::string& s)
        {
            size_t a = s.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) return {};
            return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
        }
    }

    const char* name(MemoryExport m)
    {
        return m == MemoryExport::Staging ? "staging" : m == MemoryExport::Import ? "import" : "auto";
    }

    bool parse(const std::string& text, MemoryExport& out)
    {
        if (text == "auto") out = MemoryExport::Auto;
        else if (text == "import") out = MemoryExport::Import;
        else if (text == "staging") out = MemoryExport::Staging;
        else return false;
        return true;
    }

    bool validOnlineName(const std::string& text)
    {
        if (text.empty() || text.size() > kMaxOnlineName) return false;
        return std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c < 0x7F; });
    }

    bool validOnlineServer(const std::string& text)
    {
        if (text.empty() || text.size() > kMaxOnlineServer) return false;
        // letters, digits, dots and hyphens of a host name or an IPv4 address; colons and brackets
        // for a port and an IPv6 address
        return std::all_of(text.begin(), text.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || std::strchr(".-:[]", c) != nullptr;
        });
    }

    bool validOnlineServerKey(const std::string& text)
    {
        return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) { return std::isxdigit((unsigned char)c) != 0; });
    }

    bool isProjectServer(const std::string& server)
    {
        std::string name(server.size(), ' ');
        std::transform(server.begin(), server.end(), name.begin(), [](char c) { return char(std::tolower((unsigned char)c)); });
        // 31000: online::kDefaultPort, the port a name without one gets
        return name == kProjectServer || name == std::string(kProjectServer) + ":31000";
    }

    Settings load(const std::string& path)
    {
        Settings s;
        FILE* f = std::fopen(path.c_str(), "r");
        if (!f)
            return s; // first run: defaults
        char line[256];
        while (std::fgets(line, sizeof(line), f))
        {
            char* eq = std::strchr(line, '=');
            if (!eq)
                continue;
            std::string key = trim(std::string(line, eq));
            int value = std::atoi(eq + 1);
            if (key == "width") s.width = value;
            else if (key == "height") s.height = value;
            else if (key == "x") { s.x = value; s.hasPosition = true; }
            else if (key == "y") { s.y = value; s.hasPosition = true; }
            else if (key == "fullscreen") s.fullscreen = value != 0;
            else if (key == "resolution_scale")
            {
                std::string text = trim(eq + 1);
                char* end = nullptr;
                long n = std::strtol(text.c_str(), &end, 10);
                bool number = !text.empty() && *end == 0;
                long scale = number ? std::clamp(n, 1L, 4L) : 1;
                if (!number || scale != n)
                    warn("%s: resolution_scale=%s is not 1-4 - using %ld", path.c_str(), text.c_str(), scale);
                s.resolutionScale = uint32_t(scale);
            }
            else if (key == "anisotropy")
            {
                std::string text = trim(eq + 1);
                char* end = nullptr;
                long n = std::strtol(text.c_str(), &end, 10);
                bool number = !text.empty() && *end == 0;
                long level = number ? std::clamp(n, 1L, 16L) : long(Settings{}.anisotropy);
                if (!number || level != n)
                    warn("%s: anisotropy=%s is not 1-16 - using %ld", path.c_str(), text.c_str(), level);
                s.anisotropy = uint32_t(level);
            }
            else if (key == "skip_intro")
            {
                std::string text = trim(eq + 1);
                if (text == "0" || text == "1") s.skipIntro = text == "1";
                else warn("%s: skip_intro=%s is not 0 or 1 - using %d", path.c_str(), text.c_str(), int(s.skipIntro));
            }
            else if (key == "show_fps")
            {
                std::string text = trim(eq + 1);
                if (text == "0" || text == "1") s.showFps = text == "1";
                else warn("%s: show_fps=%s is not 0 or 1 - using %d", path.c_str(), text.c_str(), int(s.showFps));
            }
            else if (key == "show_achievements")
            {
                std::string text = trim(eq + 1);
                if (text == "0" || text == "1") s.showAchievements = text == "1";
                else warn("%s: show_achievements=%s is not 0 or 1 - using %d", path.c_str(), text.c_str(), int(s.showAchievements));
            }
            else if (key == "timing_reports")
            {
                std::string text = trim(eq + 1);
                if (text == "0" || text == "1") s.timingReports = text == "1";
                else warn("%s: timing_reports=%s is not 0 or 1 - using %d", path.c_str(), text.c_str(), int(s.timingReports));
            }
            else if (key == "memory_export")
            {
                std::string text = trim(eq + 1);
                if (!parse(text, s.memoryExport))
                    warn("%s: memory_export=%s is not auto, import or staging - using %s", path.c_str(), text.c_str(), name(s.memoryExport));
            }
            else if (key == "native_720p")
            {
                std::string text = trim(eq + 1);
                if (text == "0" || text == "1") s.native720p = text == "1";
                else warn("%s: native_720p=%s is not 0 or 1 - using %d", path.c_str(), text.c_str(), int(s.native720p));
            }
            else if (key == "online")
            {
                std::string text = trim(eq + 1);
                if (text == "0" || text == "1") s.online = text == "1";
                else warn("%s: online=%s is not 0 or 1 - using %d", path.c_str(), text.c_str(), int(s.online));
            }
            else if (key == "online_record")
            {
                std::string text = trim(eq + 1);
                if (text == "0" || text == "1") s.onlineRecord = text == "1";
                else warn("%s: online_record=%s is not 0 or 1 - using %d", path.c_str(), text.c_str(), int(s.onlineRecord));
            }
            else if (key == "online_name")
            {
                std::string text = trim(eq + 1);
                if (text.empty() || validOnlineName(text)) s.onlineName = text;
                else warn("%s: online_name is not 1 to %zu printable ASCII characters - using none", path.c_str(), kMaxOnlineName);
            }
            else if (key == "online_server")
            {
                std::string text = trim(eq + 1);
                if (text.empty() || validOnlineServer(text)) s.onlineServer = text;
                else warn("%s: online_server is not a host name or an address with an optional port - using none", path.c_str());
            }
            else if (key == "online_server_key")
            {
                std::string text = trim(eq + 1);
                if (text.empty() || validOnlineServerKey(text)) s.onlineServerKey = text;
                else warn("%s: online_server_key is not 64 hexadecimal characters - using none", path.c_str());
            }
            else if (key == "fps")
            {
                std::string text = trim(eq + 1);
                s.fps = text == "30" ? 30 : text == "60" ? 60 : Settings{}.fps;
                if (text != "30" && text != "60")
                    warn("%s: fps=%s is not 30 or 60 - using %u", path.c_str(), text.c_str(), s.fps);
            }
        }
        std::fclose(f);
        if (s.width <= 0 || s.height <= 0) { s.width = 1280; s.height = 720; }
        return s;
    }

    namespace
    {
        std::mutex g_saveLock;
        std::optional<std::string> g_chosenName; // the online name chosen in this run

        bool write(const Settings& s, const std::string& path)
        {
            FILE* f = std::fopen(path.c_str(), "w");
            if (!f)
            {
                warn("cannot write %s: %s", path.c_str(), std::strerror(errno));
                return false;
            }
            std::fprintf(f, "width=%d\nheight=%d\nx=%d\ny=%d\nfullscreen=%d\nresolution_scale=%u\nfps=%u\nanisotropy=%u\nnative_720p=%d\nskip_intro=%d\n"
                            "show_fps=%d\nshow_achievements=%d\ntiming_reports=%d\nmemory_export=%s\n",
                         s.width, s.height, s.x, s.y, int(s.fullscreen), s.resolutionScale, s.fps, s.anisotropy, int(s.native720p),
                         int(s.skipIntro), int(s.showFps), int(s.showAchievements), int(s.timingReports), name(s.memoryExport));
            // A value that was never valid is not written: the file's lines are read back as settings
            std::fprintf(f, "online=%d\nonline_name=%s\nonline_server=%s\nonline_server_key=%s\nonline_record=%d\n", int(s.online),
                         validOnlineName(s.onlineName) ? s.onlineName.c_str() : "", validOnlineServer(s.onlineServer) ? s.onlineServer.c_str() : "",
                         validOnlineServerKey(s.onlineServerKey) ? s.onlineServerKey.c_str() : "", int(s.onlineRecord));
            std::fclose(f);
            return true;
        }
    }

    bool save(const Settings& s, const std::string& path)
    {
        std::lock_guard guard(g_saveLock);
        if (!g_chosenName) return write(s, path);
        Settings chosen = s;
        chosen.onlineName = *g_chosenName;
        return write(chosen, path);
    }

    bool chooseOnlineName(const std::string& name, const std::string& path)
    {
        if (!validOnlineName(name)) return false;
        std::lock_guard guard(g_saveLock);
        g_chosenName = name;
        Settings s = load(path);
        s.onlineName = name;
        return write(s, path);
    }
}
