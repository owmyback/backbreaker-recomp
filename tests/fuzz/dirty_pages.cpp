// Which pages a run wrote (#214): the read-only pages, the shadow copy, and the list of pages to put
// back. Standard C++ and POSIX only, so the fuzz harness can use it without the runtime.
//
// How the pieces are arranged, since onFault runs inside a signal handler:
//   - the regions are kept sorted by address, so onFault binary searches them (a handful of regions:
//     the image's writable sections, the heap, a stack);
//   - each region has one byte per page, and a list of page numbers whose capacity is the number of
//     pages in the region: both are allocated at track() time, so onFault never allocates and a page
//     written a hundred times is still recorded once;
//   - the shadow copy is its own anonymous mapping, made when track() runs, and is never written
//     after that, so restore() always goes back to the state that was captured.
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
        uintptr_t lo = 0;     // page-aligned, included
        uintptr_t hi = 0;     // page-aligned, excluded
        uint8_t* copy = nullptr;    // the state to go back to, one region's worth of bytes
        uint8_t* dirty = nullptr;   // one byte per page: recorded since the last restore
        uint32_t* pages = nullptr;  // which pages, in fault order, capacity pageCount
        uint32_t pageCount = 0;
        uint32_t count = 0;         // pages in use in `pages`
    };

    // The table is fuzz::dirty::kMaxRegions wide: track() runs a few times per process (the image's
    // sections, the harness heap, the guest stack) and nothing grows past that.
    Region g_regions[fuzz::dirty::kMaxRegions]; // sorted by lo, the first g_used of them in use
    std::size_t g_used = 0;
    long g_pageSize = 0;                     // 0 until the first track() asks the kernel

    uintptr_t pageOf(uintptr_t p) { return p & ~uintptr_t(g_pageSize - 1); }
    uintptr_t pageEnd(uintptr_t p) { return pageOf(p + uintptr_t(g_pageSize - 1)); }
    std::size_t flagsBytes(const Region& r) { return r.pageCount; }
    std::size_t listBytes(const Region& r) { return sizeof(uint32_t) * r.pageCount; }

    void forget(Region& r)
    {
        if (r.hi > r.lo)
            mprotect(reinterpret_cast<void*>(r.lo), r.hi - r.lo, PROT_READ | PROT_WRITE);
        if (r.copy) munmap(r.copy, r.hi - r.lo);
        if (r.dirty) munmap(r.dirty, flagsBytes(r));
        if (r.pages) munmap(r.pages, listBytes(r));
        r = Region{};
    }
}

namespace fuzz::dirty
{
    void track(void* start, std::size_t size)
    {
        if (g_pageSize <= 0)
        {
            const long p = sysconf(_SC_PAGESIZE);
            if (p <= 0 || (p & (p - 1)) != 0) return; // no usable page size to work with
            g_pageSize = p;
        }
        if (!start || size == 0 || g_used == fuzz::dirty::kMaxRegions) return;

        const uintptr_t lo = pageOf(reinterpret_cast<uintptr_t>(start));
        const uintptr_t hi = pageEnd(reinterpret_cast<uintptr_t>(start) + size - 1);
        if (hi <= lo) return;

        // Sorted insert, and nothing tracked twice: a range already covered, whole or in part, is
        // left as it is (its pages are already read-only and its copy already held).
        std::size_t at = 0;
        while (at < g_used && g_regions[at].lo < hi) at++;
        if (at > 0 && g_regions[at - 1].hi > lo) return;
        for (std::size_t i = g_used; i > at; i--) g_regions[i] = g_regions[i - 1];
        g_used++;
        Region& r = g_regions[at];
        r = Region{};

        const std::size_t bytes = hi - lo;
        r.pageCount = uint32_t(bytes / std::size_t(g_pageSize));
        r.copy = static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        r.dirty = static_cast<uint8_t*>(mmap(nullptr, flagsBytes(r), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        r.pages = static_cast<uint32_t*>(mmap(nullptr, listBytes(r), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (r.copy == MAP_FAILED || r.dirty == MAP_FAILED || r.pages == MAP_FAILED)
        {
            forget(r);
            for (std::size_t i = at + 1; i < g_used; i++) g_regions[i - 1] = g_regions[i]; // undo the hole
            g_used--;
            return;
        }

        std::memcpy(r.copy, reinterpret_cast<void*>(lo), bytes); // a fresh anon mapping reads as zeros
        if (mprotect(reinterpret_cast<void*>(lo), bytes, PROT_READ) != 0)
        {
            forget(r);
            for (std::size_t i = at + 1; i < g_used; i++) g_regions[i - 1] = g_regions[i];
            g_used--;
            return;
        }
        r.lo = lo;
        r.hi = hi;
    }

    bool onFault(void* address, bool write)
    {
        if (!write || g_used == 0) return false;
        const uintptr_t a = reinterpret_cast<uintptr_t>(address);

        // The last region whose lo is at or below a; only it can hold a, since regions do not overlap
        std::size_t low = 0, high = g_used;
        while (low < high)
        {
            const std::size_t mid = (low + high) / 2;
            if (g_regions[mid].lo <= a) low = mid + 1;
            else high = mid;
        }
        if (low == 0) return false;
        Region& r = g_regions[low - 1];
        if (a >= r.hi) return false;

        const uint32_t page = uint32_t((a - r.lo) / std::size_t(g_pageSize));
        if (!r.dirty[page])
        {
            r.dirty[page] = 1;
            r.pages[r.count++] = page;
        }
        return mprotect(reinterpret_cast<void*>(r.lo + uintptr_t(page) * std::size_t(g_pageSize)),
                        std::size_t(g_pageSize), PROT_READ | PROT_WRITE) == 0;
    }

    std::size_t restore()
    {
        std::size_t done = 0;
        for (std::size_t i = 0; i < g_used; i++)
        {
            Region& r = g_regions[i];
            if (r.count == 0) continue;

            std::sort(r.pages, r.pages + r.count); // adjacent pages: one copy, one mprotect
            for (uint32_t s = 0; s < r.count;)
            {
                uint32_t e = s;
                while (e + 1 < r.count && r.pages[e + 1] == r.pages[e] + 1) e++;
                const std::size_t offset = std::size_t(r.pages[s]) * std::size_t(g_pageSize);
                const std::size_t bytes = std::size_t(r.pages[e] - r.pages[s] + 1) * std::size_t(g_pageSize);
                std::memcpy(reinterpret_cast<void*>(r.lo + offset), r.copy + offset, bytes);
                mprotect(reinterpret_cast<void*>(r.lo + offset), bytes, PROT_READ);
                done += e - s + 1;
                s = e + 1;
            }
            for (uint32_t k = 0; k < r.count; k++) r.dirty[r.pages[k]] = 0;
            r.count = 0;
        }
        return done;
    }

    void clear()
    {
        for (std::size_t i = 0; i < g_used; i++) forget(g_regions[i]);
        g_used = 0;
    }
}
