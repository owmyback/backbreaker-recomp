// The harness's setup and per-run reset (harness.h)
#include "harness.h"

#include "function_table.h"
#include "kernel/kernel.h"
#include "kernel/objects.h"
#include "memory.h"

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

#include <sys/mman.h>
#include <ucontext.h>

namespace
{
    constexpr uint32_t kPage = 0x1000;
    constexpr uint32_t kStackBottom = 0x70000000, kStackSize = 0x100000; // 1 MB, a page below it inaccessible
    constexpr uint32_t kSlotBase = 0x60000000, kSlotStride = 0x01000000, kSlotEnd = 0x00800000;
    constexpr int kSlots = 4;
    constexpr uint32_t kHeapBase = 0x50000000, kHeapEnd = 0x5F000000; // the game's heap, as the harness gives it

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

    sigjmp_buf g_stopped;
    volatile sig_atomic_t g_inCall = 0;
    struct sigaction g_previous;

    // A write to exactly guest address 0 during a call: the game's own stop. Anything else goes to
    // the handler that was there before (libFuzzer's, a sanitizer's), as if this one weren't.
    void onFault(int sig, siginfo_t* info, void* context)
    {
        const bool write = (((ucontext_t*)context)->uc_mcontext.gregs[REG_ERR] & 2) != 0;
        if (g_inCall && write && (uint8_t*)info->si_addr == mem::base)
        {
            g_inCall = 0;
            siglongjmp(g_stopped, 1);
        }
        sigaction(SIGSEGV, &g_previous, nullptr); // the fault happens again on return, there
        (void)sig;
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
        g_ctx.r1.u64 = kStackBottom + kStackSize - 0x100;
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
