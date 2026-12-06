// The harness's setup and per-run reset (harness.h)
#include "harness.h"
#include "dirty_pages.h"

#include "function_table.h"
#include "kernel/kernel.h"
#include "kernel/objects.h"
#include "memory.h"
#include "memory_state.h"
#include "online/capture_format.h"
#include "online/online.h"
#include "online/peer_guards.h"

#include <algorithm>
#include <csetjmp>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <ucontext.h>

namespace
{
    // The harness's own places, below the runtime's heaps (memory.h: virtual from 0x40000000), so a
    // capture of a running game never has anything there
    constexpr uint32_t kPage = 0x1000;
    constexpr uint32_t kStackBottom = 0x30000000, kStackSize = 0x100000; // 1 MB, a page below it inaccessible
    constexpr uint32_t kSlotBase = 0x20000000, kSlotStride = 0x01000000, kSlotEnd = 0x00800000;
    constexpr int kSlots = 4;
    constexpr uint32_t kHeapBase = 0x10000000, kHeapEnd = 0x1F000000; // the game's heap, as the harness gives it
    constexpr uint32_t kOwnStart = kHeapBase, kOwnEnd = kStackBottom + kStackSize;

    uint32_t pages(uint32_t bytes) { return (bytes + kPage - 1) & ~(kPage - 1); }

    void protect(uint32_t guest, uint32_t size, bool accessible)
    {
        if (size && mprotect(mem::host(guest), size, accessible ? PROT_READ | PROT_WRITE : PROT_NONE) != 0)
            fuzz::finding("harness: mprotect of %08X (%u bytes) failed", guest, size);
    }

    struct Section { uint32_t rva, size; };
    std::vector<Section> g_writable;        // the image's writable sections
    std::vector<uint8_t> g_imageAfterSetUp; // the image once the game's own setup has run
    PPCContext g_ctx;

    // The guest thread the targets run as, as the game's main thread is made (main.cpp): its
    // processor control region (r13: the current thread at +0x100, which the game's own locks
    // read), kernel thread and TLS slots, put back before each run. Its stack is the harness's.
    kernel::GuestThread* g_thread = nullptr;
    constexpr uint32_t kPcrSize = 0x2D8, kKthreadSize = 0xAB0, kTlsSize = 64 * 4;
    std::vector<uint8_t> g_pcrAtSetUp, g_kthreadAtSetUp, g_tlsAtSetUp;

    // The heap (harness.h, heapAlloc): each block the end of its own run of pages, 16-byte aligned,
    // the bytes between its end and the page's filled with kSlackByte
    constexpr uint32_t kAlign = 16;
    constexpr uint8_t kSlackByte = 0xFD;
    struct Block { uint32_t at, size, rounded, pagesAt, pagesSize; bool kept, freed; std::vector<uint8_t> atSetUp; };
    std::vector<Block> g_blocks;
    uint32_t g_heapTop = kHeapBase, g_heapKeptTop = kHeapBase;
    bool g_settingUp = false;

    void checkSlack(const Block& b)
    {
        const uint8_t* p = mem::host(b.at);
        for (uint32_t i = b.size; i < b.rounded; i++)
            if (p[i] != kSlackByte)
                fuzz::finding("a write past the end of a heap block of %u bytes at %08X (byte %u)", b.size, b.at, i);
    }

    uint32_t allocate(uint64_t size)
    {
        if (size == 0 || size > kHeapEnd - kHeapBase)
            return 0;
        const uint32_t rounded = uint32_t((size + kAlign - 1) & ~uint64_t(kAlign - 1));
        const uint32_t span = pages(rounded);
        if (uint64_t(g_heapTop) + span + kPage > kHeapEnd)
            return 0; // out of memory, as the game's own heap can be
        const uint32_t pagesAt = g_heapTop;
        g_heapTop += span + kPage; // the page after it stays inaccessible
        protect(pagesAt, span, true);
        std::memset(mem::host(pagesAt), 0, span);
        const uint32_t at = pagesAt + span - rounded;
        std::memset(mem::host(at) + size, kSlackByte, rounded - size);
        g_blocks.push_back(Block{ at, uint32_t(size), rounded, pagesAt, span, g_settingUp, false, {} });
        return at;
    }

    void release(uint32_t at)
    {
        if (!at) return;
        for (Block& b : g_blocks)
            if (b.at == at)
            {
                if (b.freed) fuzz::finding("a heap block at %08X is freed twice", at);
                checkSlack(b);
                b.freed = true;
                protect(b.pagesAt, b.pagesSize, false);
                return;
            }
        fuzz::finding("free of %08X, which no allocation returned", at);
    }

    struct Slot { uint32_t start = 0, end = 0, guardBefore = 0; };
    Slot g_slots[kSlots];

    // A capture (setUpFromCapture): its pages as they were, put back before each run
    struct CapturedRun { uint32_t guest, size; size_t offset; };
    std::vector<CapturedRun> g_captured;
    std::vector<uint8_t> g_capturedData;
    PPCContext g_capturedCtx;
    mem::HeapState g_capturedHeaps;  // the runtime heaps' bookkeeping, outside guest memory
    uint64_t g_heapChangesSeen = 0;  // mem::heapChanges() when it was last put back
    fuzz::Capture g_capture{};
    bool g_captureMode = false;
    // BB_FUZZ_CHECK_RESTORE=N: every Nth resetToCapture also checks that it put everything back
    long g_checkEvery = 0, g_resets = 0;
    bool g_restoreAll = false; // BB_FUZZ_RESTORE=all: the slow way, without the page tracker
    size_t g_restored = 0;
    // BB_FUZZ_VIEWS=read or open: the views of physical memory above the captured range readable,
    // or as the game has them, instead of inaccessible. For looking at one input: what a run writes
    // through them is not put back (the page tracker sees only the view below).
    int g_viewsProt = PROT_NONE;

    bool allZero(const uint8_t* page)
    {
        uint64_t any = 0;
        for (uint32_t i = 0; i < kPage; i += 8)
        {
            uint64_t v;
            std::memcpy(&v, page + i, 8);
            any |= v;
        }
        return any == 0;
    }

    // The parts of the captured range that no captured run covers, outside the null guard and the
    // harness's own places: zeros in the capture. f(from, to) for each, in order.
    template <typename F>
    void forEachGap(F f)
    {
        const auto gap = [&](uint32_t from, uint32_t to) {
            if (from < kOwnStart) f(from, std::min(to, kOwnStart));
            if (to > kOwnEnd) f(std::max(from, kOwnEnd), to);
        };
        uint32_t at = mem::kNullGuardEnd;
        for (const CapturedRun& r : g_captured)
        {
            if (r.guest > at) gap(at, r.guest);
            at = r.guest + r.size;
        }
        if (at < online::capture::kEnd) gap(at, online::capture::kEnd);
    }

    // With the views open (BB_FUZZ_VIEWS): how many of their pages the run before reached, which
    // nothing else here records, from this process's page table; then those entries go, so that
    // the next run's count is its own (the memory file behind them keeps its bytes)
    void reportViews()
    {
        constexpr uint64_t kViewsEnd = 0x100000000ull;
        const uint32_t start = online::capture::kEnd;
        const size_t pages = size_t((kViewsEnd - start) / kPage);
        static std::vector<uint64_t> entries(pages);
        const int fd = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        const off_t at = off_t((reinterpret_cast<uintptr_t>(mem::host(start)) / kPage) * sizeof(uint64_t));
        const bool ok = fd >= 0 && ::pread(fd, entries.data(), pages * sizeof(uint64_t), at) == ssize_t(pages * sizeof(uint64_t));
        if (fd >= 0) ::close(fd);
        if (!ok)
        {
            std::fprintf(stderr, "harness: the kernel didn't say which view pages are in use\n");
            return;
        }
        size_t count = 0;
        uint32_t first = 0, last = 0;
        for (size_t i = 0; i < pages; i++)
            if (entries[i] >> 63)
            {
                const uint32_t guest = uint32_t(start + i * kPage);
                if (!count++) first = guest;
                last = guest;
            }
        if (count)
            std::fprintf(stderr, "harness: the run before reached %zu pages through the views of physical memory, %08X to %08X\n",
                         count, first, last + kPage - 1);
        madvise(mem::host(start), size_t(kViewsEnd - start), MADV_DONTNEED);
    }

    void touched(std::vector<uint8_t>& out)
    {
        if (!mem::touchedPages(online::capture::kEnd, out))
        {
            std::fprintf(stderr, "harness: the kernel didn't say which pages are in use\n");
            std::exit(3);
        }
    }

    // The capture put back the slow way (BB_FUZZ_RESTORE=all), to compare the page tracker with:
    // every captured run's bytes, and zeros in each touched page outside them
    void restoreAll()
    {
        for (const CapturedRun& r : g_captured)
            std::memcpy(mem::host(r.guest), g_capturedData.data() + r.offset, r.size);
        static std::vector<uint8_t> pages;
        touched(pages);
        g_restored = 0;
        forEachGap([&](uint32_t from, uint32_t to) {
            for (uint32_t g = from; g < to; g += kPage)
                if (pages[g / kPage] && !allZero(mem::host(g)))
                {
                    std::memset(mem::host(g), 0, kPage);
                    g_restored++;
                }
        });
    }

    // Every page of the captured range outside the null guard and the harness's own places is a
    // captured run's again, or zeros: exits with a message if any isn't. Slow (reads all the
    // capture's pages), for trying out the restore.
    void checkRestored()
    {
        static std::vector<uint8_t> pages;
        touched(pages);
        size_t differ = 0;
        uint32_t first = 0;
        const auto bad = [&](uint32_t guest) {
            if (!differ++) first = guest;
        };
        for (const CapturedRun& r : g_captured)
            for (uint32_t o = 0; o < r.size; o += kPage)
                if (std::memcmp(mem::host(r.guest + o), g_capturedData.data() + r.offset + o, kPage) != 0) bad(r.guest + o);
        forEachGap([&](uint32_t from, uint32_t to) {
            for (uint32_t g = from; g < to; g += kPage)
                if (pages[g / kPage] && !allZero(mem::host(g))) bad(g);
        });
        if (differ)
        {
            std::fprintf(stderr, "harness: after reset %ld, %zu pages are not the capture's, the first at %08X\n", g_resets, differ, first);
            std::exit(3);
        }
    }

    sigjmp_buf g_stopped;
    volatile sig_atomic_t g_inCall = 0;
    struct sigaction g_previous;
    // BB_FUZZ_NULL=stop: a fault in the first 64 KB (mem::kNullGuardEnd), which the game has as
    // well, ends the run as the game's own stop does instead of being a finding. For long runs
    // once those places are sorted: each is a crash the game would have too, and a job that ends
    // at the first of them leaves the fuzzer little time past it.
    bool g_nullStops = false;
    // BB_FUZZ_RECOVER=1: a fault in guest memory inside the game's guard (online/peer_guards.h,
    // which a target runs the update under then) ends the update the way it does in a match. A
    // run that faults that way is no finding: what the game would do with that input.
    bool g_recover = false;

    // A write to exactly guest address 0 during a call: the game's own stop. Anything else goes to
    // the handler that was there before (libFuzzer's, a sanitizer's), as if this one weren't.
    void onFault(int sig, siginfo_t* info, void* context)
    {
        const bool write = (((ucontext_t*)context)->uc_mcontext.gregs[REG_ERR] & 2) != 0;
        if (fuzz::dirty::onFault(info->si_addr, write)) return; // a capture's page, written for the first time this run
        const uintptr_t at = (uintptr_t)info->si_addr, from = (uintptr_t)mem::base;
        if (g_recover && online::peer_guard::takeFault(at, write))
        {
            // As main.cpp's handler: on at land(), below the fault's stack
            auto* uc = (ucontext_t*)context;
            greg_t& rsp = uc->uc_mcontext.gregs[REG_RSP];
            rsp = ((rsp - 512) & ~greg_t(15)) - 8;
            uc->uc_mcontext.gregs[REG_RIP] = (greg_t)&online::peer_guard::land;
            return;
        }
        if (g_inCall && ((write && at == from) || (g_nullStops && at >= from && at - from < mem::kNullGuardEnd)))
        {
            g_inCall = 0;
            siglongjmp(g_stopped, 1);
        }
        // A fault, which the handler before this one reports: say first what it was in the guest's
        // terms (a sanitizer gives only the host address)
        if (at >= from && at - from < 0x100000000ull)
            std::fprintf(stderr, "harness: a %s of guest %08X\n", write ? "write" : "read", uint32_t(at - from));
        else if (at >= from && at - from < 0x200000000ull)
            std::fprintf(stderr, "harness: a %s %llu bytes past the end of guest memory\n", write ? "write" : "read",
                         (unsigned long long)(at - from - 0x100000000ull));
        sigaction(SIGSEGV, &g_previous, nullptr); // the fault happens again on return, there
        (void)sig;
    }

    void installFaultHandler()
    {
        static std::vector<uint8_t> altStack(1 << 16); // the host stack may be what ran out
        stack_t ss{};
        ss.ss_sp = altStack.data();
        ss.ss_size = altStack.size();
        sigaltstack(&ss, nullptr);
        struct sigaction a{};
        a.sa_sigaction = onFault;
        a.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        sigemptyset(&a.sa_mask);
        sigaction(SIGSEGV, &a, &g_previous);
        const char* null = std::getenv("BB_FUZZ_NULL");
        g_nullStops = null && std::strcmp(null, "stop") == 0;
        g_recover = std::getenv("BB_FUZZ_RECOVER") != nullptr;
    }

    std::string imagePath()
    {
        if (const char* p = std::getenv("BB_FUZZ_IMAGE")) return p;
        const char* data = std::getenv("BB_FUZZ_DATA");
        return std::string(data ? data : "game") + "/extracted/tu2/default.pe";
    }

    // The PE headers are little-endian. The file is the image as loaded (main.cpp's loadImage), so
    // a section's RVA is its offset in the file too.
    void findWritableSections(const uint8_t* img, size_t size)
    {
        auto u16 = [&](size_t o) { return uint32_t(img[o] | img[o + 1] << 8); };
        auto u32 = [&](size_t o) { return uint32_t(u16(o) | u16(o + 2) << 16); };
        const size_t pe = u32(0x3C);
        const uint32_t count = u16(pe + 6), optional = u16(pe + 20);
        for (uint32_t i = 0; i < count; i++)
        {
            const size_t s = pe + 24 + optional + i * 40;
            const uint32_t vsize = u32(s + 8), rva = u32(s + 12), flags = u32(s + 36);
            if ((flags & 0x80000000u) && rva < size) // IMAGE_SCN_MEM_WRITE
                g_writable.push_back({ rva, uint32_t(std::min<size_t>(vsize, size - rva)) });
        }
        if (g_writable.empty())
            g_writable.push_back({ 0, uint32_t(size) });
    }

    PPCContext& freshContext()
    {
        g_ctx = PPCContext{};
        g_ctx.fpscr.loadFromHost();
        g_ctx.r1.u64 = g_captureMode ? g_capturedCtx.r1.u64 : kStackBottom + kStackSize - 0x100;
        g_ctx.r13.u64 = g_thread ? g_thread->pcr : 0;
        return g_ctx;
    }
}

// What the checked indirect call (ppc_hooks.h) and the table's empty slots lead to: a finding
void GuestBadIndirectCall(PPCContext& ctx, uint8_t*, uint32_t target)
{
    fuzz::finding("indirect call to %08X, which is not a function (caller lr %08X)", target, uint32_t(ctx.lr));
}

namespace
{
    PPC_FUNC(missingFunction)
    {
        (void)base;
        fuzz::finding("indirect call to %08X: no recompiled function starts there (caller lr %08X)", ctx.ctr.u32, uint32_t(ctx.lr));
    }
}

PPC_EXTERN_FUNC(sub_82670AA8); // the comms layer's compression setup: two inflate and two deflate streams

namespace fuzz
{
    void finding(const char* what, ...)
    {
        va_list a;
        va_start(a, what);
        std::fputs("\n==== #214 finding: ", stderr);
        std::vfprintf(stderr, what, a);
        std::fputs(" ====\n", stderr);
        va_end(a);
        std::abort();
    }

    void setUp()
    {
        mem::init();
        const std::string path = imagePath();
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f)
        {
            std::fprintf(stderr, "harness: no image at %s (set BB_FUZZ_IMAGE or BB_FUZZ_DATA)\n", path.c_str());
            std::exit(2);
        }
        const size_t size = f.tellg();
        if (size != PPC_IMAGE_SIZE)
        {
            std::fprintf(stderr, "harness: %s is 0x%zX bytes, not the Title Update 2 image (0x%llX)\n", path.c_str(), size,
                         (unsigned long long)PPC_IMAGE_SIZE);
            std::exit(2);
        }
        f.seekg(0);
        f.read((char*)mem::host(PPC_IMAGE_BASE), size);
        findWritableSections(mem::host(PPC_IMAGE_BASE), size);
        function_table::build(PPCFuncMappings, missingFunction);
        function_table::protect();
        kernel::patchImports(); // the import table's slots and the kernel's variables, as at startup
        protect(kStackBottom - kPage, kPage, false);

        g_thread = kernel::createGuestThread(g_ctx, 0x10000);
        kernel::setCurrentThread(g_thread);
        kernel::adoptCurrentThread(g_thread, &g_ctx);
        // its stack is the harness's (a page below it inaccessible): say so where the game looks
        put32(g_thread->pcr + 0x70, kStackBottom + kStackSize); // PCR stack base
        put32(g_thread->pcr + 0x74, kStackBottom);              // and limit
        put32(g_thread->kthread + 0x5C, kStackBottom + kStackSize);
        put32(g_thread->kthread + 0x60, kStackBottom);
        protect(kHeapBase, kHeapEnd - kHeapBase, false); // pages become accessible as blocks are made
        installFaultHandler();

        // The game's own setup of what the targets use, as it runs before any session exists
        g_settingUp = true;
        if (!call(sub_82670AA8, freshContext()))
            finding("harness: the comms layer's compression setup stopped the game");
        g_settingUp = false;
        g_heapKeptTop = g_heapTop;
        for (Block& b : g_blocks)
            b.atSetUp.assign(mem::host(b.at), mem::host(b.at) + b.size);
        g_imageAfterSetUp.assign(mem::host(PPC_IMAGE_BASE), mem::host(PPC_IMAGE_BASE) + size);
        g_pcrAtSetUp.assign(mem::host(g_thread->pcr), mem::host(g_thread->pcr) + kPcrSize);
        g_kthreadAtSetUp.assign(mem::host(g_thread->kthread), mem::host(g_thread->kthread) + kKthreadSize);
        g_tlsAtSetUp.assign(mem::host(g_thread->tlsSlots), mem::host(g_thread->tlsSlots) + kTlsSize);
    }

    PPCContext& reset()
    {
        for (const Section& s : g_writable)
            std::memcpy(mem::host(PPC_IMAGE_BASE + s.rva), g_imageAfterSetUp.data() + s.rva, s.size);
        // the heap: the run's own blocks go, the kept ones come back as they were after setUp
        for (const Block& b : g_blocks)
            if (!b.freed)
                checkSlack(b); // a block the run wrote past and never freed
        while (!g_blocks.empty() && !g_blocks.back().kept)
        {
            protect(g_blocks.back().pagesAt, g_blocks.back().pagesSize, false);
            g_blocks.pop_back();
        }
        g_heapTop = g_heapKeptTop;
        for (Block& b : g_blocks)
        {
            if (b.freed)
            {
                protect(b.pagesAt, b.pagesSize, true);
                b.freed = false;
            }
            std::memcpy(mem::host(b.at), b.atSetUp.data(), b.size);
        }
        std::memcpy(mem::host(g_thread->pcr), g_pcrAtSetUp.data(), kPcrSize);
        std::memcpy(mem::host(g_thread->kthread), g_kthreadAtSetUp.data(), kKthreadSize);
        std::memcpy(mem::host(g_thread->tlsSlots), g_tlsAtSetUp.data(), kTlsSize);
        std::memset(mem::host(kStackBottom + kStackSize - 0x10000), 0, 0x10000); // the part a run uses
        for (Slot& s : g_slots)
            if (s.end)
                std::memset(mem::host(s.start), 0, s.end - s.start);
        return freshContext();
    }

    const Capture& setUpFromCapture()
    {
        namespace cap = online::capture;
        const char* path = std::getenv("BB_FUZZ_CAPTURE");
        if (!path)
        {
            std::fprintf(stderr, "harness: BB_FUZZ_CAPTURE names no capture (make one with --fuzz-capture)\n");
            std::exit(2);
        }
        const auto bad = [&](const char* why) {
            std::fprintf(stderr, "harness: %s: %s\n", path, why);
            std::exit(2);
        };
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) bad("can't be read");
        const uint64_t fileSize = uint64_t(f.tellg());
        f.seekg(0);
        cap::Header h{};
        if (!f.read((char*)&h, sizeof h) || std::memcmp(h.magic, cap::kMagic, sizeof h.magic) != 0) bad("not a capture");
        if (h.version != cap::kVersion || h.contextSize != sizeof(PPCContext)) bad("a capture of another kind of build");
        if (!f.read((char*)&g_capturedCtx, sizeof g_capturedCtx)) bad("cut short");
        mem::HeapState heaps;
        heaps.kernelNext = h.kernelNext;
        const auto pairs = [&](uint32_t n, std::vector<std::pair<uint32_t, uint32_t>>& out) {
            for (uint32_t i = 0; i < n; i++)
            {
                uint32_t p[2];
                if (!f.read((char*)p, sizeof p)) bad("cut short");
                out.emplace_back(p[0], p[1]);
            }
        };
        pairs(h.virtualCount, heaps.virtualUsed);
        pairs(h.physicalCount, heaps.physicalUsed);
        for (uint32_t i = 0; i < h.recordCount; i++)
        {
            uint32_t r[3];
            if (!f.read((char*)r, sizeof r)) bad("cut short");
            heaps.records.push_back({ r[0], r[1], r[2] });
        }
        std::vector<uint32_t> peers(h.peerCount);
        if (h.peerCount && !f.read((char*)peers.data(), std::streamsize(peers.size() * 4))) bad("cut short");

        mem::init();
        g_capturedData.reserve(fileSize);
        for (uint32_t i = 0; i < h.runCount; i++)
        {
            uint32_t run[2];
            if (!f.read((char*)run, sizeof run)) bad("cut short");
            const uint64_t size = uint64_t(run[1]) * cap::kPageSize;
            if (run[0] % cap::kPageSize || run[0] < mem::kNullGuardEnd || run[0] + size > cap::kEnd)
                bad("a run of pages outside the captured range");
            if (run[0] < kOwnEnd && run[0] + size > kOwnStart) bad("memory where the harness keeps its own");
            if (!g_captured.empty() && run[0] < g_captured.back().guest + g_captured.back().size)
                bad("runs out of order");
            const size_t offset = g_capturedData.size();
            g_capturedData.resize(offset + size);
            if (!f.read((char*)g_capturedData.data() + offset, std::streamsize(size))) bad("cut short");
            std::memcpy(mem::host(run[0]), g_capturedData.data() + offset, size);
            g_captured.push_back({ run[0], uint32_t(size), offset });
        }
        if (!mem::setHeapState(heaps)) bad("the runtime heaps' bookkeeping doesn't fit this build's");
        g_capturedHeaps = std::move(heaps);
        g_heapChangesSeen = mem::heapChanges();
        function_table::build(PPCFuncMappings, missingFunction);
        function_table::protect();
        // Not kernel::patchImports: the captured image has its import slots and kernel variables

        g_thread = new kernel::GuestThread{};
        g_thread->pcr = h.pcr;
        g_thread->kthread = h.kthread;
        g_thread->stackBase = h.stackBase;
        g_thread->stackLimit = h.stackLimit;
        g_thread->stackSize = h.stackSize;
        g_thread->tlsSlots = h.tlsSlots;
        g_thread->id = h.threadId;
        kernel::setCurrentThread(g_thread);
        kernel::adoptCurrentThread(g_thread, &g_ctx);
        kernel::freezeTime(h.timeBase, h.systemTime);
        online::setIdentity(h.address, peers);
        if (std::any_of(std::begin(h.sessionId), std::end(h.sessionId), [](uint8_t b) { return b != 0; }))
            kernel::setCurrentSessionId(h.sessionId);
        // The views of physical memory above the captured range repeat 0xA0000000's: nothing under
        // test should reach them, and a write through one would get past the restore
        if (const char* views = std::getenv("BB_FUZZ_VIEWS"))
            g_viewsProt = std::strcmp(views, "open") == 0 ? PROT_READ | PROT_WRITE : std::strcmp(views, "read") == 0 ? PROT_READ : PROT_NONE;
        if (mprotect(mem::host(cap::kEnd), size_t(0x100000000ull - cap::kEnd), g_viewsProt) != 0) bad("mprotect failed");
        protect(kHeapBase, kHeapEnd - kHeapBase, false);
        installFaultHandler();
        g_capture = { h.entry, h.peer };
        g_captureMode = true;
        if (const char* every = std::getenv("BB_FUZZ_CHECK_RESTORE")) g_checkEvery = std::max(1L, std::atol(every));
        const char* restore = std::getenv("BB_FUZZ_RESTORE");
        g_restoreAll = restore && std::strcmp(restore, "all") == 0;
        const size_t capturedMb = g_capturedData.size() >> 20;

        // Last, so that the state each run starts from is this one: from now on only the pages a
        // run writes go back (dirty_pages.h), a captured run's to its bytes, any other to zeros
        if (!g_restoreAll)
        {
            bool tracked = true;
            for (const CapturedRun& r : g_captured)
                tracked = tracked && fuzz::dirty::track(mem::host(r.guest), r.size);
            forEachGap([&](uint32_t from, uint32_t to) { tracked = tracked && fuzz::dirty::trackZero(mem::host(from), to - from); });
            if (!tracked) bad("the page tracker didn't take its memory");
            if (!g_checkEvery) std::vector<uint8_t>().swap(g_capturedData); // the tracker has its own copy
        }
        std::fprintf(stderr, "harness: %s: %zu MB in %zu runs, thread %u, at %08X, %s\n", path, capturedMb, g_captured.size(),
                     h.threadId, h.entry, g_restoreAll ? "put back whole before each run" : "put back page by page");
        return g_capture;
    }

    PPCContext& resetToCapture()
    {
        // The harness's heap: in a capture every block is the run's own
        for (const Block& b : g_blocks)
        {
            if (!b.freed) checkSlack(b);
            protect(b.pagesAt, b.pagesSize, false);
        }
        g_blocks.clear();
        g_heapTop = g_heapKeptTop = kHeapBase;
        for (Slot& s : g_slots)
            if (s.end)
                std::memset(mem::host(s.start), 0, s.end - s.start);
        if (g_viewsProt != PROT_NONE) reportViews();
        if (g_restoreAll)
            restoreAll();
        else
            g_restored = fuzz::dirty::restore();
        if (mem::heapChanges() != g_heapChangesSeen)
        {
            mem::setHeapState(g_capturedHeaps); // took it once already
            g_heapChangesSeen = mem::heapChanges();
        }
        if (g_checkEvery && ++g_resets % g_checkEvery == 0) checkRestored();
        g_ctx = g_capturedCtx;
        return g_ctx;
    }

    bool captureMode() { return g_captureMode; }
    size_t restoredPages() { return g_restored; }
    bool isHarnessBlock(uint32_t guest) { return guest >= kHeapBase && guest < kHeapEnd; }

    uint32_t guardedBuffer(int slot, size_t size)
    {
        if (slot < 0 || slot >= kSlots || size > kSlotEnd - 2 * kPage)
            finding("harness: buffer slot %d of %zu bytes", slot, size);
        Slot& s = g_slots[slot];
        const uint32_t end = kSlotBase + slot * kSlotStride + kSlotEnd;
        if (!s.end)
            protect(end, kPage, false); // after it: fixed
        const uint32_t start = end - uint32_t(size);
        const uint32_t before = (start & ~(kPage - 1)) - kPage;
        if (s.guardBefore != before)
        {
            if (s.guardBefore) protect(s.guardBefore, kPage, true);
            protect(before, kPage, false);
            s.guardBefore = before;
        }
        s.start = before + kPage; // what this run may write: from the start of the buffer's first page
        s.end = end;
        std::memset(mem::host(s.start), 0, s.end - s.start);
        return start;
    }

    bool call(PPCFunc* fn, PPCContext& ctx)
    {
        if (sigsetjmp(g_stopped, 1))
            return false;
        g_inCall = 1;
        fn(ctx, mem::base);
        g_inCall = 0;
        return true;
    }

    PPCContext& context() { return freshContext(); }

    uint32_t heapAlloc(uint64_t size) { return allocate(size); }
    void heapFree(uint32_t block) { release(block); }

    void put(uint32_t guest, const void* data, size_t size) { std::memcpy(mem::host(guest), data, size); }
    void get(uint32_t guest, void* out, size_t size) { std::memcpy(out, mem::host(guest), size); }
    void put8(uint32_t guest, uint8_t value) { *mem::host(guest) = value; }
    void put16(uint32_t guest, uint16_t value) { value = __builtin_bswap16(value); std::memcpy(mem::host(guest), &value, 2); }
    void put32(uint32_t guest, uint32_t value) { value = __builtin_bswap32(value); std::memcpy(mem::host(guest), &value, 4); }
    uint32_t get32(uint32_t guest)
    {
        uint32_t v;
        std::memcpy(&v, mem::host(guest), 4);
        return __builtin_bswap32(v);
    }
}
