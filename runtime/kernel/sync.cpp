// Thread-local storage, critical sections and spinlocks.
// Lock state lives in guest memory (big-endian), so updates use atomics on the raw words.
#include "import_support.h"
#include "kernel.h"
#include "../log.h"
#include "../debug/thread_times.h"

#include <atomic>
#include <iterator>
#include <mutex>
#include <sched.h>

using namespace mem;

namespace
{
    std::mutex g_tlsLock;
    uint64_t g_tlsUsed = 0; // 64 slots

    // One word at a guest address, for the atomic operations below (the list headers further down
    // are one 8-byte word each): like a load or store of the game's own, it names memory of the
    // window, or the guard after it for an address in its last bytes. No length comes with it (#113).
    inline uint32_t* raw32(uint32_t guest) { return (uint32_t*)host(guest); }
    inline uint32_t be(uint32_t v) { return __builtin_bswap32(v); }

    // Atomically replace guest word `expected` with `desired` (values in host order).
    bool cas32(uint32_t guest, uint32_t expected, uint32_t desired)
    {
        uint32_t e = be(expected);
        return __atomic_compare_exchange_n(raw32(guest), &e, be(desired), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    uint32_t self() { return kernel::currentThread()->kthread; }

    // RTL_CRITICAL_SECTION: header(0x10) LockCount(0x10) RecursionCount(0x14) OwningThread(0x18)
    constexpr uint32_t kCsLockCount = 0x10, kCsRecursion = 0x14, kCsOwner = 0x18;

    void csInit(uint32_t cs)
    {
        write8(cs + 0, 1); // Type = SynchronizationEvent
        write32(cs + kCsLockCount, 0xFFFFFFFF);
        write32(cs + kCsRecursion, 0);
        write32(cs + kCsOwner, 0);
    }

    // The locks a thread takes while its log is on (kernel.h, beginLockLog), with how deep this
    // thread held each before (0: not at all), so releaseLoggedLocks() can put it back. Each one
    // once in a guarded call; a call inside it logs its own first take again (from its floor).
    struct LockLog
    {
        struct Entry
        {
            uint32_t lock;
            uint32_t before; // a critical section's recursion count when first seen; 0 for a spinlock
            bool spin;
        };
        uint32_t depth = 0;  // guarded calls in each other
        uint32_t floor = 0;  // the innermost one's first entry
        bool full = false;
        uint32_t count = 0;
        Entry entries[64];
    };
    thread_local LockLog t_lockLog;

    void logLock(uint32_t lock, uint32_t before, bool spin)
    {
        LockLog& log = t_lockLog;
        for (uint32_t i = log.floor; i < log.count; i++)
            if (log.entries[i].lock == lock) return;
        if (log.count == std::size(log.entries))
        {
            log.full = true;
            return;
        }
        log.entries[log.count++] = { lock, before, spin };
    }

    // Before the take: how deep this thread holds `cs` now (0: not at all)
    uint32_t heldDepth(uint32_t cs, uint32_t me) { return read32(cs + kCsOwner) == me ? read32(cs + kCsRecursion) : 0; }
}

namespace kernel
{
    LockLogMark beginLockLog()
    {
        LockLog& log = t_lockLog;
        if (log.depth++ == 0)
        {
            log.count = 0;
            log.full = false;
        }
        const LockLogMark mark{ log.count, log.floor, log.depth - 1 };
        log.floor = log.count;
        return mark;
    }

    void endLockLog(const LockLogMark& mark)
    {
        LockLog& log = t_lockLog;
        log.floor = mark.floor;
        if (log.depth) log.depth--;
    }

    size_t releaseLoggedLocks(const LockLogMark& mark)
    {
        LockLog& log = t_lockLog;
        const uint32_t me = self();
        size_t changed = 0;
        for (uint32_t i = log.count; i-- > mark.at;)
        {
            const LockLog::Entry& e = log.entries[i];
            if (e.spin)
            {
                uint32_t mine = be(me);
                if (__atomic_compare_exchange_n(raw32(e.lock), &mine, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) changed++;
                continue;
            }
            if (read32(e.lock + kCsOwner) != me) continue; // let go already, or never got
            if (read32(e.lock + kCsRecursion) == e.before) continue;
            changed++;
            if (e.before)
            {
                write32(e.lock + kCsRecursion, e.before);
                continue;
            }
            write32(e.lock + kCsRecursion, 0);
            write32(e.lock + kCsLockCount, 0xFFFFFFFF);
            __atomic_store_n(raw32(e.lock + kCsOwner), 0u, __ATOMIC_RELEASE);
        }
        if (log.full) warn("[kernel] more than %zu locks were taken in a guest call that was ended early: those past them stay as they are",
                           std::size(log.entries));
        log.count = mark.at;
        log.full = false;
        // This call is over, and the calls inside it are gone with it
        log.floor = mark.floor;
        log.depth = mark.depth;
        return changed;
    }
}

// ---- TLS (64 dynamic slots per thread, stored in guest memory at PCR+0) ----
GUEST_IMPORT(KeTlsAlloc)
{
    std::lock_guard guard(g_tlsLock);
    for (uint32_t i = 0; i < 64; i++)
    {
        if (!(g_tlsUsed & (1ull << i)))
        {
            g_tlsUsed |= 1ull << i;
            ctx.r3.u64 = i;
            return;
        }
    }
    ctx.r3.u64 = 0xFFFFFFFF;
}

// Frees the slot and zeroes it in every thread, as Windows' TlsFree does (and Xenia's
// KernelState::FreeTLS): KeTlsAlloc hands the same index out again, and code takes 0 to mean "not
// set up on this thread yet". The game frees four slots when it leaves a match and allocates them
// again at the next match load; with the old values still there, the main thread got the first
// match's freed profiler data back (sub_8246D088 creates it only when the slot reads 0) and
// crashed on its empty entry list.
GUEST_IMPORT(KeTlsFree)
{
    std::lock_guard guard(g_tlsLock); // held until the slot is clear: no KeTlsAlloc takes it before
    uint32_t i = ctx.r3.u32;
    if (i < 64)
    {
        for (kernel::GuestThread* t : kernel::allThreads())
            write32(t->tlsSlots + i * 4, 0);
        g_tlsUsed &= ~(1ull << i);
    }
    ctx.r3.u64 = 1;
}

GUEST_IMPORT(KeTlsGetValue)
{
    uint32_t i = ctx.r3.u32;
    ctx.r3.u64 = i < 64 ? read32(kernel::currentThread()->tlsSlots + i * 4) : 0;
}

GUEST_IMPORT(KeTlsSetValue)
{
    uint32_t i = ctx.r3.u32;
    if (i < 64)
        write32(kernel::currentThread()->tlsSlots + i * 4, ctx.r4.u32);
    ctx.r3.u64 = i < 64;
}

// ---- Critical sections ----
GUEST_IMPORT(RtlInitializeCriticalSection) { csInit(ctx.r3.u32); }
GUEST_IMPORT(RtlInitializeCriticalSectionAndSpinCount) { csInit(ctx.r3.u32); ctx.r3.u64 = STATUS_SUCCESS; }

GUEST_IMPORT(RtlEnterCriticalSection)
{
    uint32_t cs = ctx.r3.u32, me = self();
    if (t_lockLog.depth) logLock(cs, heldDepth(cs, me), false);
    if (read32(cs + kCsOwner) == me)
    {
        write32(cs + kCsRecursion, read32(cs + kCsRecursion) + 1);
        return;
    }
    if (!cas32(cs + kCsOwner, 0, me))
    {
        // Held by another thread: spin until it is free (timed with BB_PERF, #146)
        debug::threadtimes::Timer timer(debug::threadtimes::kLockSpin, uint32_t(ctx.lr));
        while (!cas32(cs + kCsOwner, 0, me))
            sched_yield();
    }
    write32(cs + kCsRecursion, 1);
    write32(cs + kCsLockCount, 0);
}

GUEST_IMPORT(RtlTryEnterCriticalSection)
{
    uint32_t cs = ctx.r3.u32, me = self();
    if (t_lockLog.depth) logLock(cs, heldDepth(cs, me), false); // a try that fails changes nothing: put back as it is
    if (read32(cs + kCsOwner) == me)
    {
        write32(cs + kCsRecursion, read32(cs + kCsRecursion) + 1);
        ctx.r3.u64 = 1;
        return;
    }
    if (cas32(cs + kCsOwner, 0, me))
    {
        write32(cs + kCsRecursion, 1);
        write32(cs + kCsLockCount, 0);
        ctx.r3.u64 = 1;
        return;
    }
    ctx.r3.u64 = 0;
}

GUEST_IMPORT(RtlLeaveCriticalSection)
{
    uint32_t cs = ctx.r3.u32;
    uint32_t rec = read32(cs + kCsRecursion);
    if (rec > 1)
    {
        write32(cs + kCsRecursion, rec - 1);
        return;
    }
    write32(cs + kCsRecursion, 0);
    write32(cs + kCsLockCount, 0xFFFFFFFF);
    __atomic_store_n(raw32(cs + kCsOwner), 0u, __ATOMIC_RELEASE);
}

// ---- Spinlocks (u32 in guest memory; 0 = free) ----
GUEST_IMPORT(KfAcquireSpinLock)
{
    if (t_lockLog.depth) logLock(ctx.r3.u32, 0, true);
    while (!cas32(ctx.r3.u32, 0, self()))
        sched_yield();
    ctx.r3.u64 = 0; // previous IRQL
}

GUEST_IMPORT(KfReleaseSpinLock) { __atomic_store_n(raw32(ctx.r3.u32), 0u, __ATOMIC_RELEASE); }

GUEST_IMPORT(KeAcquireSpinLockAtRaisedIrql)
{
    if (t_lockLog.depth) logLock(ctx.r3.u32, 0, true);
    while (!cas32(ctx.r3.u32, 0, self()))
        sched_yield();
}

GUEST_IMPORT(KeReleaseSpinLockFromRaisedIrql) { __atomic_store_n(raw32(ctx.r3.u32), 0u, __ATOMIC_RELEASE); }

// Critical regions and L2 locking have no meaning on the host.
GUEST_IMPORT(KeEnterCriticalRegion) {}
GUEST_IMPORT(KeLeaveCriticalRegion) {}
GUEST_IMPORT(KeLockL2) { ctx.r3.u64 = 0; }

// ---- Interlocked singly linked lists (SLIST) ----
// X_SLIST_HEADER { u32 next; u16 depth; u16 sequence } (big-endian, 8 bytes; Xenia's xbox.h).
// Pop and flush as in Xenia's xboxkrnl_threading.cc: one 64-bit compare-and-swap of the whole
// header, which also works against the game's push (the compiler inlines it with reservations on
// the same memory, so InterlockedPushEntrySList is never imported). PhysX keeps its per-thread
// contexts in such a list: while pop was a stub that returned "empty", every simulation step
// allocated new ones (a 128 KB and a 64 KB cache each) and the game ran out of memory a minute
// into a match.

// PSINGLE_LIST_ENTRY InterlockedPopEntrySList(PSLIST_HEADER ListHead)
GUEST_IMPORT(InterlockedPopEntrySList)
{
    auto* header = reinterpret_cast<uint64_t*>(host(ctx.r3.u32));
    uint64_t raw = __atomic_load_n(header, __ATOMIC_SEQ_CST);
    for (;;)
    {
        uint64_t old = __builtin_bswap64(raw);
        uint32_t first = uint32_t(old >> 32);
        if (!first)
        {
            ctx.r3.u64 = 0;
            return;
        }
        uint16_t depth = uint16_t(old >> 16), sequence = uint16_t(old);
        uint64_t next = (uint64_t(read32(first)) << 32) | (uint64_t(uint16_t(depth - 1)) << 16) | sequence;
        if (__atomic_compare_exchange_n(header, &raw, __builtin_bswap64(next), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        {
            ctx.r3.u64 = first;
            return;
        }
    }
}

// PSINGLE_LIST_ENTRY InterlockedFlushSList(PSLIST_HEADER ListHead): empties the list (next, depth
// and sequence all 0, as Xenia) and returns the old first entry
GUEST_IMPORT(InterlockedFlushSList)
{
    auto* header = reinterpret_cast<uint64_t*>(host(ctx.r3.u32));
    uint64_t raw = __atomic_exchange_n(header, uint64_t(0), __ATOMIC_SEQ_CST);
    ctx.r3.u64 = uint32_t(__builtin_bswap64(raw) >> 32);
}
GUEST_IMPORT(KeUnlockL2) {}
