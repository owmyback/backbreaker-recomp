#pragma once
// Which pages a fuzz run wrote, so that restoring a captured game state copies back only those
// pages instead of the whole of guest memory (#214). The tracked pages are made read-only; the first
// write to one of them takes a SIGSEGV, which records the page and lets the write through.
//
// Single-threaded use only: one caller, no locks, and the state here is not safe against a second
// thread faulting at the same time. The harness is single-threaded (see harness.h).
//
// One thing a caller must not do: no syscall may write into a tracked page while it is read-only.
// The kernel does not deliver a protection fault for a kernel-side write; `read`, `recv`, `readv`
// and friends aimed at a tracked page fail with EFAULT instead. So read into a scratch buffer and
// memcpy it across (the memcpy faults, and is handled), which is what a fuzz harness does anyway.
//
// No game files, no runtime headers: standard C++ and POSIX only.

#include <cstddef>

namespace fuzz::dirty
{
    // How many separate ranges track() holds: the image's writable sections, the harness's heap, a
    // guest stack - a handful. A range asked for past this is not tracked (see track()).
    inline constexpr std::size_t kMaxRegions = 32;

    // Keeps a copy of [start, start + size) as it is now and makes it read-only. The range is
    // widened to page boundaries (sysconf(_SC_PAGESIZE)), so the caller must own every page it is
    // widened to: a range ending part-way into a page takes that whole page over, and a guard page
    // right after such a range would be part of it. Ranges never overlap, and a range already
    // covered - whole or in part - is left alone, so calling this again for the same pages is
    // harmless. Returns quietly without tracking anything if a copy or the protection change fails,
    // or if the table of regions (a few dozen) is full: the pages stay writable, so a run that
    // should have been restorable is not, and that is checked by the caller's own restore count.
    void track(void* start, size_t size);

    // For a SIGSEGV handler: true when `address` is in a tracked page and `write` is set. The page
    // is recorded and made writable again, so returning from the handler lets the write happen.
    // False for anything else, which leaves the fault to whoever asked for it.
    // Async-signal-safe: no allocation, no locks, no stdio, and a binary search over the regions.
    bool onFault(void* address, bool write);

    // Every page written since the last restore (or track) gets its copy back and becomes
    // read-only again. Adjacent pages share one copy and one mprotect. Returns how many pages.
    std::size_t restore();

    // Makes every tracked region writable again and forgets the regions and their copies. The bytes
    // a run left behind stay where they are: this stops the tracking, it does not undo the run.
    // Tracked pages stay tracked until this is called, so nothing tracked may be munmapped before
    // it: restore() would then be copying into pages that are gone.
    void clear();
}
