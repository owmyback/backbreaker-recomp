// Recomp Achievements (#178): the connection to RecompLauncher. See recomp_achievements.h.
//
// The launcher's end is a local stream socket (Linux) or a named pipe in byte mode (Windows),
// named by RL_SESSION. Everything sent is a few lines over the whole run, so the sends are plain
// blocking writes under one lock, with a time limit on Linux: a launcher that stops reading can
// cost one unlock a second, once, and then the connection is closed. Reads never wait. A broken
// connection is closed and not opened again: the game plays on, and the unlock store on disk
// (game/achievements) has everything for the next session's "earlier" messages.
#include "recomp_achievements.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace recomp_achievements
{
    namespace
    {
        std::mutex g_lock;                 // the connection, g_pending and g_ids
        std::atomic<bool> g_open{false};   // the connection is up (read without the lock)
        std::atomic<bool> g_quiet{false};
        std::atomic<uint64_t> g_frame{0};
        std::vector<uint32_t> g_ids;       // the list sent, sorted: only these are reported
        std::string g_pending;             // bytes of a line from the launcher that hasn't ended yet
        bool g_started = false;

#ifdef _WIN32
        HANDLE g_conn = INVALID_HANDLE_VALUE;

        bool openConnection(const char* session, std::string& why)
        {
            // The full pipe name, or the part after \\.\pipe\ (the library takes both)
            std::string path = session;
            if (path.rfind("\\\\.\\pipe\\", 0) != 0) path = "\\\\.\\pipe\\" + path;
            // The launcher keeps a spare instance of the pipe; while it brings the next one up,
            // opening it says "busy" and a short wait gets in.
            for (int attempt = 0; attempt < 4; attempt++)
            {
                g_conn = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                if (g_conn != INVALID_HANDLE_VALUE) break;
                if (GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeA(path.c_str(), 1000)) break;
            }
            if (g_conn == INVALID_HANDLE_VALUE)
            {
                why = "error " + std::to_string(GetLastError());
                return false;
            }
            DWORD mode = PIPE_READMODE_BYTE;
            SetNamedPipeHandleState(g_conn, &mode, nullptr, nullptr);
            return true;
        }

        void closeConnection()
        {
            if (g_conn != INVALID_HANDLE_VALUE) CloseHandle(g_conn);
            g_conn = INVALID_HANDLE_VALUE;
        }

        bool writeAll(const char* data, size_t size)
        {
            while (size)
            {
                DWORD wrote = 0;
                if (!WriteFile(g_conn, data, DWORD(std::min<size_t>(size, 1 << 16)), &wrote, nullptr) || !wrote) return false;
                data += wrote;
                size -= wrote;
            }
            return true;
        }

        // What has arrived, without waiting. false: the connection is gone.
        bool readAvailable(std::string& out)
        {
            for (;;)
            {
                DWORD waiting = 0;
                if (!PeekNamedPipe(g_conn, nullptr, 0, nullptr, &waiting, nullptr)) return false;
                if (!waiting) return true;
                char buf[4096];
                DWORD got = 0;
                if (!ReadFile(g_conn, buf, std::min<DWORD>(waiting, sizeof buf), &got, nullptr) || !got) return false;
                out.append(buf, got);
            }
        }
#else
        int g_conn = -1;

        bool openConnection(const char* session, std::string& why)
        {
            sockaddr_un address{};
            if (std::strlen(session) >= sizeof address.sun_path)
            {
                why = "the path is too long for a socket";
                return false;
            }
            g_conn = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (g_conn < 0)
            {
                why = std::strerror(errno);
                return false;
            }
            address.sun_family = AF_UNIX;
            std::strcpy(address.sun_path, session);
            if (connect(g_conn, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0)
            {
                why = std::strerror(errno);
                close(g_conn);
                g_conn = -1;
                return false;
            }
            timeval limit{ 1, 0 }; // a send waits this long for a launcher that isn't reading, no longer
            setsockopt(g_conn, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
            return true;
        }

        void closeConnection()
        {
            if (g_conn >= 0) close(g_conn);
            g_conn = -1;
        }

        bool writeAll(const char* data, size_t size)
        {
            while (size)
            {
                ssize_t wrote = send(g_conn, data, size, MSG_NOSIGNAL);
                if (wrote < 0 && errno == EINTR) continue;
                if (wrote <= 0) return false;
                data += wrote;
                size -= size_t(wrote);
            }
            return true;
        }

        bool readAvailable(std::string& out)
        {
            for (;;)
            {
                char buf[4096];
                ssize_t got = recv(g_conn, buf, sizeof buf, MSG_DONTWAIT);
                if (got > 0) { out.append(buf, size_t(got)); continue; }
                if (got == 0) return false; // the launcher closed its end
                if (errno == EINTR) continue;
                return errno == EAGAIN || errno == EWOULDBLOCK;
            }
        }
#endif

        // With g_lock held
        void dropLocked(const char* what)
        {
            if (!g_open.load(std::memory_order_relaxed)) return;
            closeConnection();
            g_open.store(false, std::memory_order_release);
            g_quiet.store(false, std::memory_order_release); // no launcher, no toast of its: ours again
            warn("[launcher] the connection to RecompLauncher ended (%s): unlocks are kept here and reported next time", what);
        }

        void sendLocked(std::string line)
        {
            if (!g_open.load(std::memory_order_relaxed)) return;
            line += '\n';
            if (!writeAll(line.data(), line.size())) dropLocked("a message could not be sent");
        }

        void readLocked()
        {
            if (!g_open.load(std::memory_order_relaxed)) return;
            std::string bytes;
            const bool alive = readAvailable(bytes);
            for (const std::string& type : wire::takeTypes(g_pending, bytes))
                if (type == "quiet" && !g_quiet.exchange(true, std::memory_order_acq_rel))
                    info("[launcher] RecompLauncher shows the unlock toasts: the game's own pop-up stays away");
            if (!alive) dropLocked("the launcher closed it");
        }
    }

    bool start(const std::vector<Native>& list, const std::vector<uint32_t>& earlier)
    {
        std::lock_guard guard(g_lock);
        if (g_started) return g_open.load(std::memory_order_relaxed);
        g_started = true;
        const char* session = std::getenv("RL_SESSION");
        if (!session || !*session) return false; // not started from RecompLauncher
        std::string why;
        if (!openConnection(session, why))
        {
            warn("[launcher] RL_SESSION is set but RecompLauncher's channel did not open (%s): achievements are not reported this session",
                 why.c_str());
            return false;
        }
        g_open.store(true, std::memory_order_release);
        for (const Native& a : list) g_ids.push_back(a.id);
        std::sort(g_ids.begin(), g_ids.end());
        sendLocked(wire::hello("x360"));
        sendLocked(wire::nativeList(list));
        size_t sent = 0;
        for (uint32_t id : earlier)
            if (std::binary_search(g_ids.begin(), g_ids.end(), id))
            {
                sendLocked(wire::nativeEarlier(id));
                sent++;
            }
        readLocked();
        if (g_open.load(std::memory_order_relaxed))
            info("[launcher] reporting achievements to RecompLauncher: %zu in the list, %zu earned before this session", list.size(), sent);
        return g_open.load(std::memory_order_relaxed);
    }

    void unlocked(uint32_t id)
    {
        if (!g_open.load(std::memory_order_acquire)) return;
        std::lock_guard guard(g_lock);
        if (!std::binary_search(g_ids.begin(), g_ids.end(), id)) return; // not in the list the launcher has
        sendLocked(wire::native(id, g_frame.load(std::memory_order_relaxed)));
    }

    void saveLoaded()
    {
        if (!g_open.load(std::memory_order_acquire)) return;
        std::lock_guard guard(g_lock);
        sendLocked(wire::saveLoaded(g_frame.load(std::memory_order_relaxed)));
    }

    void frame(uint64_t number)
    {
        if (!g_open.load(std::memory_order_acquire)) return;
        g_frame.store(number, std::memory_order_relaxed);
        std::lock_guard guard(g_lock);
        readLocked();
    }

    bool quietToasts() { return g_quiet.load(std::memory_order_acquire); }

    bool connected() { return g_open.load(std::memory_order_acquire); }
}
