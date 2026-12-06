#pragma once
// A capture of a running game, for fuzzing the code online play reaches (#214): what
// runtime/online/capture.cpp writes (--fuzz-capture) and tests/fuzz loads. Standard C++ only. The
// file is read on the machine and build that wrote it, so it is in that machine's byte order and
// holds the writer's PPCContext as it is in memory.
//
//   Header
//   PPCContext (contextSize bytes): the thread's registers at the entry of `entry`
//   virtualCount + physicalCount pairs of u32: the runtime heaps' allocations, start and size
//   recordCount triples of u32: the memory imports' records of them, base, size and protection
//   peerCount u32: the peers the online client knew (what XNetInAddrToXnAddr and the like translate)
//   runCount runs: u32 guest address, u32 pages, then pages * kPageSize bytes
//
// The runs are the guest pages below 0xC0000000 that had been touched and are not all zeros; the
// views of physical memory above it repeat 0xA0000000's. Everything else was zeros.
#include <cstdint>

namespace online::capture
{
    constexpr char kMagic[8] = { 'B', 'B', 'C', 'A', 'P', 'T', 'R', '1' };
    constexpr uint32_t kVersion = 2;
    constexpr uint32_t kPageSize = 0x1000;
    constexpr uint32_t kEnd = 0xC0000000; // where the captured range ends
    constexpr uint32_t kPeerPort = 1000;  // every machine's match socket is on this port

    struct Header
    {
        char magic[8];
        uint32_t version;
        uint32_t contextSize;
        uint32_t entry;      // the guest function the registers are at the entry of
        uint32_t peer;       // the other player's virtual address, as WSARecvFrom gives it
        uint64_t timeBase;   // the guest time base at the capture
        uint64_t systemTime; // the system time at the capture (FILETIME)
        // The thread (kernel::GuestThread)
        uint32_t pcr, kthread, stackBase, stackLimit, stackSize, tlsSlots, threadId;
        uint32_t kernelNext; // the runtime's kernel heap
        uint32_t virtualCount, physicalCount, recordCount, runCount;
        // The online client and the session (its ID all zeros when there was none)
        uint32_t address, peerCount;
        uint8_t sessionId[8];
    };
    static_assert(sizeof(Header) == 104, "the capture header's layout is the file's");
}
