// Which pages a run wrote (#214): the read-only pages, what goes back into them, and the list of
// pages to put back. Standard C++ and POSIX only, so the fuzz harness can use it without the runtime.
//
// How the pieces are arranged, since onFault runs inside a signal handler:
//   - the regions are kept sorted by address, so onFault binary searches them (a handful of regions:
//     the image's writable sections, the heap, a stack, the untouched pages of guest memory);
//   - each region has a bitmap, one bit per page, mapped at track() time: onFault allocates nothing,
//     and a page written a hundred times is still recorded once. A bitmap, not a byte per page and
//     not a per-region page list, because one trackZero() region covers gigabytes of guest memory
//     that was never touched (a few gigabytes of pages cost an eighth of a byte per page);
//   - the recorded pages go into one shared list, sized once for fuzz::dirty::kMaxDirtyPages and
//     holding page addresses; when it is full onFault says the fault is not its own, which is how a
//     harness stops a run that dirtied more than it was given room for;
//   - a tracked region either keeps a shadow copy (track) or keeps nothing at all (trackZero, whose
//     pages were zeros): restore() memcpy's from the copy or writes zeros, then takes the page
//     read-only again.
#include "dirty_pages.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

namespace
{
    struct Region
    {
        uintptr_t lo = 0;       // page-aligned, included
        uintptr_t hi = 0;       // page-aligned, excluded
        uint8_t* copy = nullptr;    // the bytes to go back to; null for a zero region
        uint8_t* bits = nullptr;    // one bit per page: recorded since the last restore
        uint32_t pageCount = 0;
    };

    Region g_regions[fuzz::dirty::kMaxRegions]; // sorted by lo, the first g_used of them in use
    std::size_t g_used = 0;

    uintptr_t* g_list = nullptr;    // the pages to put back, sorted by restore(); null until tracked
    uint32_t g_count = 0;

    long g_pageSize = 0;            // 0 until the first track() asks the kernel

    uintptr_t pageOf(uintptr_t p) { return p & ~uintptr_t(g_pageSize - 1); }
    uintptr_t pageEnd(uintptr_t p) { return pageOf(p + uintptr_t(g_pageSize - 1)); }
    std::size_t bitsBytes(const Region& r) { return (std::size_t(r.pageCount) + 7) / 8; }

    bool recorded(const Region& r, uint32_t p) { return (r.bits[p >> 3] >> (p & 7)) & 1u; }
    void mark(Region& r, uint32_t p) { r.bits[p >> 3] |= uint8_t(1u << (p & 7)); }
    void unmark(Region& r, uint32_t p) { r.bits[p >> 3] &= uint8_t(~(1u << (p & 7))); }

    // The region holding `a`, or null: the last one starting at or below it.
    Region* regionOf(uintptr_t a)
    {
        std::size_t low = 0, high = g_used;
        while (low < high)
        {
            const std::size_t mid = (low + high) / 2;
            if (g_regions[mid].lo <= a) low = mid + 1;
            else high = mid;
        }
        if (low == 0) return nullptr;
        Region& r = g_regions[low - 1];
        return a < r.hi ? &r : nullptr;
    }

    void forget(Region& r)
    {
        if (r.hi > r.lo)
            mprotect(reinterpret_cast<void*>(r.lo), r.hi - r.lo, PROT_READ | PROT_WRITE);
        if (r.copy) munmap(r.copy, r.hi - r.lo);
        if (r.bits) munmap(r.bits, bitsBytes(r));
        r = Region{};
    }

    bool trackRange(void* start, std::size_t size, bool keepCopy)
    {
        if (g_pageSize <= 0)
        {
            const long p = sysconf(_SC_PAGESIZE);
            if (p <= 0 || (p & (p - 1)) != 0) return false; // no usable page size to work with
            g_pageSize = p;
        }
        if (!start || size == 0 || g_used == fuzz::dirty::kMaxRegions) return false;

        const uintptr_t lo = pageOf(reinterpret_cast<uintptr_t>(start));
        const uintptr_t hi = pageEnd(reinterpret_cast<uintptr_t>(start) + size - 1);
        if (hi <= lo) return false;

        // Sorted insert, and nothing tracked twice: a range already covered, whole or in part, is
        // left as it is (its pages are already read-only and its bookkeeping already in place).
        std::size_t at = 0;
        while (at < g_used && g_regions[at].lo < hi) at++;
        if (at > 0 && g_regions[at - 1].hi > lo) return false;

        if (!g_list)
        {
            g_list = static_cast<uintptr_t*>(mmap(nullptr, sizeof(uintptr_t) * fuzz::dirty::kMaxDirtyPages,
                                                  PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            if (g_list == MAP_FAILED) { g_list = nullptr; return false; }
            g_count = 0;
        }

        for (std::size_t i = g_used; i > at; i--) g_regions[i] = g_regions[i - 1];
        g_used++;
        Region& r = g_regions[at];
        r = Region{};
        r.lo = lo;                          // set before anything can fail, so forget() lets go of
        r.hi = hi;                          // the right number of bytes

        const std::size_t bytes = hi - lo;
        r.pageCount = uint32_t(bytes / std::size_t(g_pageSize));
        r.bits = static_cast<uint8_t*>(mmap(nullptr, bitsBytes(r), PROT_READ | PROT_WRITE,
                                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (r.bits == MAP_FAILED)
        {
            r.bits = nullptr;
            forget(r);
            for (std::size_t i = at + 1; i < g_used; i++) g_regions[i - 1] = g_regions[i]; // undo the hole
            g_used--;
            return false;
        }
        if (keepCopy)
        {
            r.copy = static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            if (r.copy == MAP_FAILED)
            {
                r.copy = nullptr;
                forget(r);
                for (std::size_t i = at + 1; i < g_used; i++) g_regions[i - 1] = g_regions[i];
                g_used--;
                return false;
            }
            std::memcpy(r.copy, reinterpret_cast<void*>(lo), bytes); // the state to come back to
        }
        if (mprotect(reinterpret_cast<void*>(lo), bytes, PROT_READ) != 0)
        {
            forget(r);
            for (std::size_t i = at + 1; i < g_used; i++) g_regions[i - 1] = g_regions[i];
            g_used--;
            return false;
        }
        return true;
    }
}

namespace fuzz::dirty
{
    void track(void* start, std::size_t size) { trackRange(start, size, true); }

    void trackZero(void* start, std::size_t size) { trackRange(start, size, false); }

    bool onFault(void* address, bool write)
    {
        if (!write || g_used == 0) return false;
        const uintptr_t a = reinterpret_cast<uintptr_t>(address);
        Region* r = regionOf(a);
        if (!r) return false;

        const uintptr_t page = pageOf(a);
        const uint32_t index = uint32_t((page - r->lo) / std::size_t(g_pageSize));
        if (!recorded(*r, index))
        {
            if (g_count == kMaxDirtyPages) return false; // no room left to remember it: a fault
            mark(*r, index);
            g_list[g_count++] = page;
        }
        return mprotect(reinterpret_cast<void*>(page), std::size_t(g_pageSize), PROT_READ | PROT_WRITE) == 0;
    }

    std::size_t restore()
    {
        if (g_count == 0) return 0;

        // Page addresses ascending: a run of consecutive pages of one region is one copy (or one
        // clearing) and one mprotect. The list holds addresses rather than region indices because a
        // sorted insert shifts the regions, and their indices with them.
        std::sort(g_list, g_list + g_count);
        std::size_t done = 0;
        for (uint32_t s = 0; s < g_count;)
        {
            Region* r = regionOf(g_list[s]);
            uint32_t e = s;
            while (e + 1 < g_count && g_list[e + 1] == g_list[e] + std::size_t(g_pageSize) &&
                   regionOf(g_list[e + 1]) == r)
                e++;
            const std::size_t bytes = std::size_t(e - s + 1) * std::size_t(g_pageSize);
            if (r && r->copy) std::memcpy(reinterpret_cast<void*>(g_list[s]), r->copy + (g_list[s] - r->lo), bytes);
            else std::memset(reinterpret_cast<void*>(g_list[s]), 0, bytes);
            mprotect(reinterpret_cast<void*>(g_list[s]), bytes, PROT_READ);
            done += e - s + 1;
            s = e + 1;
        }
        for (uint32_t k = 0; k < g_count; k++)
        {
            Region* r = regionOf(g_list[k]);
            if (r) unmark(*r, uint32_t((g_list[k] - r->lo) / std::size_t(g_pageSize)));
        }
        g_count = 0;
        return done;
    }

    void clear()
    {
        for (std::size_t i = 0; i < g_used; i++) forget(g_regions[i]);
        g_used = 0;
        if (g_list) munmap(g_list, sizeof(uintptr_t) * kMaxDirtyPages);
        g_list = nullptr;
        g_count = 0;
    }
}
