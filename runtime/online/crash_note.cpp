// The note a crash in an online match leaves for the next start (crash_note.h).
#include "crash_note.h"
#include "../platform.h"
#include "../log.h"

#include <atomic>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <fcntl.h>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace online::crash_note
{
    namespace
    {
        // Read by the crash handlers, which take no lock: the path never changes after init(), and
        // the match is two words that arm() and disarm() write
        char g_path[1024] = {};
        std::atomic<uint64_t> g_session{0}, g_player{0}; // g_player 0: no match on
        // A run's first note is the one that says why: a crash handler that runs after a
        // deliberate stop (peer_guards.cpp) leaves that note as it is
        std::atomic<bool> g_written{ false };
    }

    void init(const std::string& folder)
    {
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        const std::string path = folder + "/online-crash.txt";
        if (path.size() >= sizeof g_path)
        {
            warn("[online] the logs folder's name is too long for a note after a crash: none will be left");
            return;
        }
        std::memcpy(g_path, path.c_str(), path.size() + 1);
    }

    void arm(const uint8_t session[8], uint64_t player)
    {
        uint64_t id = 0;
        for (int i = 0; i < 8; i++) id = id << 8 | session[i];
        g_player.store(0);
        g_session.store(id);
        g_player.store(player);
    }

    void disarm(uint64_t player)
    {
        uint64_t was = player;
        if (player == 0) g_player.store(0);
        else g_player.compare_exchange_strong(was, 0);
    }

    bool armed() { return g_player.load() != 0; }

    bool write(const char* crash)
    {
        if (g_written.load()) return true;
        const uint64_t player = g_player.load(), session = g_session.load();
        if (!player || !g_path[0]) return false;
        char text[512];
        const size_t n = format(text, sizeof text, int64_t(std::time(nullptr)), session, player, crash);
        const int fd = ::open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        const bool ok = ::write(fd, text, unsigned(n)) == ssize_t(n);
        ::close(fd);
        if (ok) g_written.store(true);
        return ok;
    }

    bool read(Note& out)
    {
        if (!g_path[0]) return false;
        std::ifstream f(g_path, std::ios::binary);
        if (!f) return false;
        std::ostringstream text;
        text << f.rdbuf();
        if (parse(text.str(), out)) return true;
        warn("[online] %s is not a note this game left after a crash: removed", g_path);
        remove();
        return false;
    }

    void remove()
    {
        std::error_code ec;
        if (g_path[0]) std::filesystem::remove(g_path, ec);
        g_written.store(false);
    }
}
