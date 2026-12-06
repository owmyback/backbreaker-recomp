#pragma once
// The runtime heaps' bookkeeping, which lives outside guest memory: what a capture of a running game
// keeps (runtime/online/capture.cpp) and the fuzz harness that loads one puts back (tests/fuzz, #214).
// Not a kit header: nothing the recompiled code includes.
#include <cstdint>
#include <utility>
#include <vector>

namespace mem
{
    struct HeapState
    {
        // What the memory imports recorded of an allocation (memory.h, Allocation; what
        // MmQueryAllocationSize and the like answer from)
        struct Record { uint32_t base, size, protect; };

        uint32_t kernelNext = 0;                                              // the kernel heap's next address
        std::vector<std::pair<uint32_t, uint32_t>> virtualUsed, physicalUsed; // start, size
        std::vector<Record> records;
    };

    HeapState heapState();
    // Makes the heaps hold exactly these allocations, and the records exactly these: after init.
    // False when an allocation is outside its heap or overlaps another, or a record is empty.
    bool setHeapState(const HeapState& state);
    // Goes up with every allocation, free and record: a caller that holds a heapState() can tell
    // whether the heaps still match it
    uint64_t heapChanges();

    // Which pages of guest memory below `end` (at most kPhysicalEnd) may hold something other than
    // zeros: out[page] is 1 for each that has been touched, in memory or swapped out. Linux only;
    // false elsewhere or when the kernel won't say.
    bool touchedPages(uint32_t end, std::vector<uint8_t>& out);
}
