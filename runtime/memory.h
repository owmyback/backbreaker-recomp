#pragma once
// Guest address space: one 4 GB window of host memory, guest address == offset from mem::base,
// with another 4 GB reserved and inaccessible straight after it (kGuardAfter).
//
// One of the runtime kit's headers (see kernel/import_support.h): it may include only the
// standard library.
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <string>

namespace mem
{
    // Guest memory map (Xbox 360 layout, simplified)
    constexpr uint32_t kNullGuardEnd     = 0x00010000; // first 64 KB is inaccessible
    constexpr uint32_t kVirtualBase      = 0x40000000; // NtAllocateVirtualMemory, stacks
    constexpr uint32_t kVirtualEnd       = 0x7F000000;
    constexpr uint32_t kKernelBase       = 0x7F000000; // kernel objects owned by the runtime
    constexpr uint32_t kKernelEnd        = 0x7FC00000;
    constexpr uint32_t kDeviceBase       = 0x7F000000; // device register windows begin here (GPU 0x7FC80000, XMA 0x7FEA0000)
    constexpr uint32_t kDeviceEnd        = 0x80000000; // ... and end here; a store outside it is plain RAM, not MMIO
    // (the runtime's own kernel objects, kKernelBase-kKernelEnd, sit in the same range)
    constexpr uint32_t kGpuMmioBase      = 0x7FC80000; // GPU register file (CPU-visible MMIO window)
    constexpr uint32_t kPhysicalBase     = 0xA0000000; // MmAllocatePhysicalMemoryEx
    constexpr uint32_t kPhysicalEnd      = 0xC0000000;
    constexpr uint32_t kPhysicalSize     = 0x20000000; // 512 MB, also visible at 0xC0000000 and 0xE0000000

    // Guest virtual address in a physical view -> physical address
    inline uint32_t physicalAddress(uint32_t v) { return (v & 0x1FFFFFFF) + (v >= 0xE0000000 ? 0x1000 : 0); }

    extern uint8_t* base;

    // Host address space kept inaccessible straight after the window (#212). Host code that works on
    // a guest buffer computes base + a 32-bit address + a 32-bit length, which can pass the window's
    // end by up to 4 GB, and a 4- or 8-byte access at the last guest addresses passes it by a few
    // bytes. With nothing else able to be mapped there, such an overrun faults at the window's end
    // (a crash with the usual report, or EFAULT from a system call) instead of reading or writing
    // whatever the host put next. It is the net under the checks imports make themselves (#113),
    // and it doesn't cover offsets below base.
    constexpr uint64_t kGuardAfter = 0x100000000ull;

    void init();
    // False when init could reserve the window but not the guard with it (it says so in the log)
    bool guardedAfter();

    // Zeroed allocations; return a guest address. Abort on exhaustion.
    uint32_t kernelAlloc(size_t size, size_t align = 16);
    uint32_t virtualAlloc(size_t size, size_t align = 0x10000);
    // As virtualAlloc, but returns 0 instead of aborting when the address space is full
    uint32_t tryVirtualAlloc(size_t size, size_t align = 0x10000);
    uint32_t physicalAlloc(size_t size, size_t align = 0x1000);
    // Return an allocation to its heap (exact start address). False if it isn't one.
    bool virtualFree(uint32_t guest);
    bool physicalFree(uint32_t guest);
    void usage(uint64_t& virtualMb, uint64_t& physicalMb);

    constexpr uint32_t kProtectReadWrite = 0x04;

    // Allocation bookkeeping for NtQueryVirtualMemory / MmQueryAllocationSize. The caller and
    // its lr are kept so the crash/timeout report can show which import still holds memory.
    struct Allocation { uint32_t base, size, protect; const char* caller; uint32_t lr; };
    bool findAllocation(uint32_t addr, Allocation& out);
    void recordAllocation(uint32_t base, uint32_t size, uint32_t protect, const char* caller, uint32_t lr = 0);
    void forgetAllocation(uint32_t base);
    // Tracked allocations still held, grouped by (caller, lr), largest first
    void printAllocationStats();

    inline uint8_t* host(uint32_t guest) { return base + guest; }
    // Physical address (as the GPU sees it) -> host pointer
    inline uint8_t* physical(uint32_t p) { return base + kPhysicalBase + (p & 0x1FFFFFFF); }
    inline bool isGuest(const void* p) { return (const uint8_t*)p >= base && (const uint8_t*)p < base + 0x100000000ull; }

    // ---- Guest buffers handed to host code (#113) ----
    // host() and physical() turn an address into a pointer and know nothing of a length. The
    // accessors below (read32, write8, ...) are safe by themselves: the address is 32 bits, so it
    // names memory of the window (or the guard after it, for the last bytes). What is not safe by
    // itself is host code that takes a pointer and a length, both the guest's, and copies, fills,
    // scans or hands them to a system call: address + length can pass the window's end. Every such
    // place goes through one of these, which say "no" instead:
    constexpr uint64_t kWindowSize = 0x100000000ull;

    // [guest, guest + len) as host memory, or null when it is not all memory a guest address names:
    // it begins in the null guard or ends past the window. A length of 0 is always fine (and the
    // pointer is then not to be used).
    inline uint8_t* span(uint32_t guest, uint64_t len)
    {
        if (len == 0) return base + guest;
        return guest >= kNullGuardEnd && uint64_t(guest) + len <= kWindowSize ? base + guest : nullptr;
    }
    // What the window holds straight after any address physical() can return: the next view of the
    // same physical memory, on Linux and on Windows. So host code that starts at physical(p) and
    // reads or writes at most this much stays inside the window, wherever p is. The GPU and audio
    // code rely on it where a length is bounded by the width of a field (a 16-bit count, a 24-bit
    // size) and say so with a static_assert beside the read.
    constexpr uint64_t kPhysicalHeadroom = kPhysicalSize;
    static_assert(kPhysicalBase + 2ull * kPhysicalSize <= kWindowSize);

    // [p, p + len) of physical memory as host memory, or null when it does not fit in the 512 MB
    // there are. For the GPU's and the audio decoder's addresses, which are physical.
    inline uint8_t* physicalSpan(uint64_t p, uint64_t len)
    {
        return p <= kPhysicalSize && len <= kPhysicalSize - p ? base + kPhysicalBase + uint32_t(p) : nullptr;
    }
    // Copies into and out of guest memory, and a fill: false, with nothing touched, when the guest's
    // end of it is not a span
    inline bool copyIn(uint32_t guest, const void* src, uint64_t len)
    {
        uint8_t* p = span(guest, len);
        if (p && len) std::memcpy(p, src, size_t(len));
        return p != nullptr;
    }
    inline bool copyOut(void* dst, uint32_t guest, uint64_t len)
    {
        const uint8_t* p = span(guest, len);
        if (p && len) std::memcpy(dst, p, size_t(len));
        return p != nullptr;
    }
    inline bool fill(uint32_t guest, uint8_t value, uint64_t len)
    {
        uint8_t* p = span(guest, len);
        if (p && len) std::memset(p, value, size_t(len));
        return p != nullptr;
    }
    // The one log line for a buffer span() refused, naming who was given it (memory.cpp)
    void reportBadSpan(const char* who, uint32_t guest, uint64_t len);

    // The zero-terminated text at `guest`: up to its zero, `max` bytes or the window's end,
    // whichever comes first. Empty for an address in the null guard.
    inline std::string cstring(uint32_t guest, size_t max = 1024)
    {
        if (guest < kNullGuardEnd) return {};
        const uint64_t room = std::min<uint64_t>(max, kWindowSize - guest);
        const char* s = (const char*)(base + guest);
        return std::string(s, strnlen(s, size_t(room)));
    }

    // Write watch on physical memory (#73). The renderer used to read every texture every frame to
    // see whether it had changed. Now it protects a texture's pages (read-only, in all three
    // physical views) before reading them, and any write afterwards - by the game, a file read, the
    // runtime - faults once: the page gets a new stamp and becomes writable again. A texture whose
    // pages all still carry a stamp older than its own is unchanged without reading a byte.
    // Physical addresses, 4 KB pages. Every function but onFault is for the renderer thread.
    namespace watch
    {
        // Protect [start, end) and return the stamp to keep: a page written afterwards carries a
        // later one. Call it before reading the memory, so no write can slip in between.
        uint64_t protect(uint32_t start, uint32_t end);
        // No page of [start, end) written since `stamp` (all still protected)
        bool unchangedSince(uint32_t start, uint32_t end, uint64_t stamp);
        // The runtime is about to write [start, end) itself: unprotect and stamp it up front
        // (cheaper than a fault per page)
        void release(uint32_t start, uint32_t end);
        // SIGSEGV hook (crash handler): true if `addr` is a protected physical page, which is
        // writable again when it returns
        bool onFault(const void* addr);
        uint64_t faults();        // pages unprotected by a write, so far
        uint32_t protectedPages();
    }
    // pread() into guest memory. A syscall writing a protected page fails (EFAULT) instead of
    // faulting, so reads into physical memory go through a host buffer and memcpy.
    long readFile(int fd, uint32_t guest, uint32_t len, int64_t offset);

    // Big-endian accessors
    inline uint8_t read8(uint32_t a) { return base[a]; }
    inline uint32_t read32(uint32_t a) { return __builtin_bswap32(*(uint32_t*)(base + a)); }
    inline uint16_t read16(uint32_t a) { return __builtin_bswap16(*(uint16_t*)(base + a)); }
    inline uint64_t read64(uint32_t a) { return __builtin_bswap64(*(uint64_t*)(base + a)); }
    inline void write8(uint32_t a, uint8_t v) { base[a] = v; }
    inline void write16(uint32_t a, uint16_t v) { *(uint16_t*)(base + a) = __builtin_bswap16(v); }
    inline void write32(uint32_t a, uint32_t v) { *(uint32_t*)(base + a) = __builtin_bswap32(v); }
    inline void write64(uint32_t a, uint64_t v) { *(uint64_t*)(base + a) = __builtin_bswap64(v); }
}
