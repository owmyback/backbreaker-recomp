// --fuzz-capture (capture.h): the game's memory, the registers of the thread that runs the game's
// online update at that function's entry, and the runtime state outside guest memory that the fuzz
// harness needs to carry on from there (capture_format.h). The other threads go on running while
// the pages are copied: the harness copes with what they leave half done.
#include "capture.h"
#include "../log.h"

#if BB_ONLINE && BB_TU2 && !defined(_WIN32)

#include "capture_format.h"
#include "online.h"
#include "../kernel/kernel.h"
#include "../memory.h"
#include "../memory_state.h"

#include <ppc_config.h>
#include <ppc_context.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// The game's online update (sub_822FDBA8, which peer_guards.cpp hooks): every frame of a session
// it ticks the comms layer (sub_8266C3E8, then sub_82668228), whose update (sub_82676AF8) reads
// the match socket (sub_826717F8), and goes on with what came

namespace
{
    using namespace online::capture;

    constexpr uint32_t kEntry = 0x822FDBA8;
    constexpr int kSeeds = 256;

    std::mutex g_lock;
    std::string g_path;
    double g_after = 0;
    std::chrono::steady_clock::time_point g_armedAt;
    std::atomic<bool> g_armed{ false };
    std::atomic<uint32_t> g_peer{ 0 };
    std::atomic<int> g_seedsLeft{ 0 };
    int g_seedNumber = 0;

    bool allZero(const uint8_t* page)
    {
        uint64_t any = 0;
        for (size_t i = 0; i < kPageSize; i += 8)
        {
            uint64_t v;
            std::memcpy(&v, page + i, 8);
            any |= v;
        }
        return any == 0;
    }

    bool put(FILE* f, const void* p, size_t n) { return std::fwrite(p, 1, n, f) == n; }

    // The player's alone to read: the game's memory has both players' names in it
    FILE* create(const std::string& path)
    {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return nullptr;
        FILE* f = fdopen(fd, "wb");
        if (!f) ::close(fd);
        return f;
    }

    bool putPairs(FILE* f, const std::vector<std::pair<uint32_t, uint32_t>>& pairs)
    {
        for (auto [start, size] : pairs)
            if (!put(f, &start, 4) || !put(f, &size, 4)) return false;
        return true;
    }

    // Returns the size written, 0 on failure (`why` says what)
    uint64_t writeCapture(const PPCContext& ctx, std::string& why)
    {
        kernel::GuestThread* t = kernel::currentThread();
        if (!t)
        {
            why = "the online update is not on a guest thread";
            return 0;
        }
        const mem::HeapState heaps = mem::heapState();

        // Touched pages below kEnd that aren't all zeros, above the null guard (the game's own stop
        // is a store there)
        const size_t pages = kEnd / kPageSize;
        std::vector<uint8_t> touched;
        if (!mem::touchedPages(kEnd, touched))
        {
            why = "the kernel didn't say which pages are in use";
            return 0;
        }
        struct Run { uint32_t first, count; };
        std::vector<Run> runs;
        uint64_t dataPages = 0;
        for (size_t p = mem::kNullGuardEnd / kPageSize; p < pages; p++)
        {
            if (!touched[p] || allZero(mem::base + p * kPageSize)) continue;
            dataPages++;
            if (!runs.empty() && runs.back().first + runs.back().count == p)
                runs.back().count++;
            else
                runs.push_back({ uint32_t(p), 1 });
        }

        Header h{};
        std::memcpy(h.magic, kMagic, sizeof h.magic);
        h.version = kVersion;
        h.contextSize = sizeof(PPCContext);
        h.entry = kEntry;
        h.peer = g_peer.load();
        h.timeBase = ppcQueryTimeBase();
        h.systemTime = kernel::systemTime();
        h.pcr = t->pcr;
        h.kthread = t->kthread;
        h.stackBase = t->stackBase;
        h.stackLimit = t->stackLimit;
        h.stackSize = t->stackSize;
        h.tlsSlots = t->tlsSlots;
        h.threadId = t->id;
        h.kernelNext = heaps.kernelNext;
        h.virtualCount = uint32_t(heaps.virtualUsed.size());
        h.physicalCount = uint32_t(heaps.physicalUsed.size());
        h.recordCount = uint32_t(heaps.records.size());
        h.runCount = uint32_t(runs.size());
        h.address = online::address();
        const std::vector<uint32_t> peers = online::peers();
        h.peerCount = uint32_t(peers.size());
        kernel::currentSessionId(h.sessionId);

        const std::string part = g_path + ".part";
        FILE* f = create(part);
        if (!f)
        {
            why = part + ": " + std::strerror(errno);
            return 0;
        }
        bool ok = put(f, &h, sizeof h) && put(f, &ctx, sizeof ctx) && putPairs(f, heaps.virtualUsed) &&
                  putPairs(f, heaps.physicalUsed);
        for (const mem::HeapState::Record& r : heaps.records)
            ok = ok && put(f, &r.base, 4) && put(f, &r.size, 4) && put(f, &r.protect, 4);
        for (uint32_t p : peers)
            ok = ok && put(f, &p, 4);
        for (const Run& r : runs)
        {
            if (!ok) break;
            const uint32_t guest = r.first * kPageSize;
            ok = put(f, &guest, 4) && put(f, &r.count, 4) && put(f, mem::base + guest, size_t(r.count) * kPageSize);
        }
        ok = std::fclose(f) == 0 && ok;
        std::error_code ec;
        if (ok) std::filesystem::rename(part, g_path, ec);
        if (!ok || ec)
        {
            why = "writing " + part + " failed";
            std::filesystem::remove(part, ec);
            return 0;
        }
        info("[capture] %s: %llu pages in %zu runs, thread %u at %08X, the other player %u.%u.%u.%u", g_path.c_str(),
             (unsigned long long)dataPages, runs.size(), t->id, kEntry, h.peer >> 24, (h.peer >> 16) & 0xFF,
             (h.peer >> 8) & 0xFF, h.peer & 0xFF);
        return dataPages * kPageSize;
    }
}

namespace online::capture
{
    void beforeUpdate(PPCContext& ctx)
    {
        if (g_armed.load(std::memory_order_relaxed) && g_peer.load(std::memory_order_relaxed))
        {
            std::lock_guard guard(g_lock);
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_armedAt).count();
            if (g_armed && elapsed >= g_after)
            {
                g_armed = false;
                std::string why;
                if (const uint64_t size = writeCapture(ctx, why))
                {
                    info("[capture] %llu MB of guest memory; the next %d datagrams go to %s.seeds/",
                         (unsigned long long)(size >> 20), kSeeds, g_path.c_str());
                    ::mkdir((g_path + ".seeds").c_str(), 0700);
                    g_seedsLeft = kSeeds;
                }
                else
                    warn("[capture] not written: %s", why.c_str());
            }
        }
    }

    bool arm(const std::string& spec)
    {
        std::lock_guard guard(g_lock);
        g_path = spec;
        g_after = 0;
        if (const size_t at = spec.rfind('@'); at != std::string::npos && at + 1 < spec.size())
        {
            char* end = nullptr;
            const double seconds = std::strtod(spec.c_str() + at + 1, &end);
            if (end && *end == 0 && seconds >= 0)
            {
                g_path = spec.substr(0, at);
                g_after = seconds;
            }
        }
        if (g_path.empty())
        {
            warn("--fuzz-capture: no file named");
            return false;
        }
        g_armedAt = std::chrono::steady_clock::now();
        g_armed = true;
        info("[capture] armed: %s, at the first online update %.0f s from now once the other player is heard from",
             g_path.c_str(), g_after);
        return true;
    }

    void received(uint32_t peer, const uint8_t* data, size_t size)
    {
        g_peer.store(peer, std::memory_order_relaxed);
        if (g_seedsLeft.load(std::memory_order_relaxed) <= 0) return;
        std::lock_guard guard(g_lock);
        if (g_seedsLeft <= 0) return;
        g_seedsLeft--;
        char name[32];
        std::snprintf(name, sizeof name, "/seed-%04d", g_seedNumber++);
        if (FILE* f = create(g_path + ".seeds" + name))
        {
            std::fwrite(data, 1, size, f);
            std::fclose(f);
        }
        if (g_seedsLeft == 0) info("[capture] %d datagrams kept in %s.seeds/", g_seedNumber, g_path.c_str());
    }
}

#else

namespace online::capture
{
    bool arm(const std::string&)
    {
        warn("--fuzz-capture: only in an online test build of Title Update 2 on Linux (-DBB_EXECUTABLE=tu2 -DBB_ONLINE=ON)");
        return false;
    }

    void received(uint32_t, const uint8_t*, size_t) {}
    void beforeUpdate(PPCContext&) {}
}

#endif
