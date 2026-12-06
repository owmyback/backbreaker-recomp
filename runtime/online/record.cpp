// The match recording (record.h). One file a run, written as datagrams come: a header, then a
// record for each datagram, all numbers big-endian (docs/testing.md, "A match's datagrams").
#include "record.h"
#include "online.h"
#include "../platform.h"
#include "../log.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace online::record
{
    namespace
    {
        constexpr char kMagic[8] = { 'B', 'B', 'O', 'N', 'L', 'R', 'E', 'C' };
        constexpr uint16_t kVersion = 2; // 2: each record says which side the game was
        constexpr uint64_t kMost = 256ull << 20; // a forgotten setting must not fill a disk: a match is about 7 MB
        constexpr auto kFlushEvery = std::chrono::seconds(1); // a crash loses a second at most

        std::mutex g_lock;
        FILE* g_file = nullptr;
        std::string g_path;
        std::chrono::steady_clock::time_point g_start, g_flushed;
        uint64_t g_bytes = 0, g_count = 0, g_dropped = 0;

        void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
        void put32(uint8_t* p, uint32_t v) { put16(p, uint16_t(v >> 16)); put16(p + 2, uint16_t(v)); }

        void closeLocked()
        {
            if (!g_file) return;
            std::fclose(g_file);
            g_file = nullptr;
            info("[online] recorded %llu match datagram(s) (%llu dropped by the checks) in %s", (unsigned long long)g_count,
                 (unsigned long long)g_dropped, g_path.c_str());
        }
    }

    bool start(const std::string& folder, const uint8_t game[16])
    {
        std::lock_guard guard(g_lock);
        if (g_file) return true;
        const std::time_t now = std::time(nullptr);
        std::tm utc{};
        gmtime_r(&now, &utc);
        char name[64];
        std::strftime(name, sizeof name, "online-record-%Y%m%d-%H%M%S.bin", &utc);
        g_path = (folder.empty() ? std::string(".") : folder) + "/" + name;
        // Its owner's only on Linux: it holds both players' names (Windows ignores the mode; the
        // logs folder is in the player's own profile there). Never over a file that is there already.
        const int fd = ::open(g_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        g_file = fd < 0 ? nullptr : fdopen(fd, "wb");
        if (!g_file)
        {
            if (fd >= 0) ::close(fd);
            warn("[online] the match recording could not be made: %s: %s", g_path.c_str(), std::strerror(errno));
            return false;
        }
        std::setvbuf(g_file, nullptr, _IOFBF, 1 << 16);
        uint8_t header[32] = {};
        std::memcpy(header, kMagic, 8);
        put16(header + 8, kVersion);
        put16(header + 10, kProtocol);
        put16(header + 12, kRevision);
        std::memcpy(header + 16, game, 16);
        std::fwrite(header, 1, sizeof header, g_file);
        g_start = g_flushed = std::chrono::steady_clock::now();
        g_bytes = sizeof header;
        g_count = g_dropped = 0;
        std::atexit(stop);
        info("[online] recording the match datagrams this game receives in %s", g_path.c_str());
        return true;
    }

    void datagram(uint32_t peer, const uint8_t* data, size_t size, bool given, Side side)
    {
        std::lock_guard guard(g_lock);
        if (!g_file) return;
        size = std::min<size_t>(size, 0xFFFF);
        if (g_bytes + 12 + size > kMost)
        {
            warn("[online] the match recording reached %llu MB: it stops here", (unsigned long long)(kMost >> 20));
            closeLocked();
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        // u32 milliseconds since the recording began, u32 peer, u8 handed to the game (1) or
        // dropped (0), u8 the game's side (0 not known, 1 the host, 2 the game that joined), u16
        // size, then the datagram
        uint8_t head[12] = {};
        put32(head, uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - g_start).count()));
        put32(head + 4, peer);
        head[8] = given ? 1 : 0;
        head[9] = uint8_t(side);
        put16(head + 10, uint16_t(size));
        if (std::fwrite(head, 1, sizeof head, g_file) != sizeof head || std::fwrite(data, 1, size, g_file) != size)
        {
            warn("[online] the match recording could not be written (%s): it stops here", std::strerror(errno));
            closeLocked();
            return;
        }
        g_bytes += sizeof head + size;
        g_count++;
        if (!given) g_dropped++;
        if (now - g_flushed >= kFlushEvery)
        {
            std::fflush(g_file);
            g_flushed = now;
        }
    }

    void stop()
    {
        // Also from the handler of a fatal signal (main.cpp, printExitSummary), which may have
        // interrupted a thread in the middle of a record: the lock is only tried, and if it is
        // held the file is left as it is (all but the last second is written already)
        std::unique_lock guard(g_lock, std::try_to_lock);
        if (guard.owns_lock()) closeLocked();
    }
}
