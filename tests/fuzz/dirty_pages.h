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
// Bookkeeping stays small next to the memory it watches: one bit per tracked page, plus a list of
// recorded pages capped at kMaxDirtyPages for all regions together. So a trackZero() region of
// several gigabytes costs a fraction of a megabyte and touches none of that memory at track time.
//
// No game files, no runtime headers: standard C++ and POSIX only.

#include <cstddef>
#include <cstdint>

namespace fuzz::dirty
{
    // How many separate ranges track() and trackZero() hold: the image's writable sections, the
    // harness's heap, a guest stack, the untouched pages of guest memory - a handful. A range asked
    // for past this is not tracked (see track()).
    inline constexpr std::size_t kMaxRegions = 32;

    // How many pages the list of pages to put back holds, for all ranges together: eight bytes each,
    // so a few megabytes. Once it is full, onFault() reports the fault as not its own (see onFault()),
    // which is how a harness stops a run that dirtied far more than it was given room for.
    inline constexpr std::uint32_t kMaxDirtyPages = 1u << 20;

    // Keeps a copy of [start, start + size) as it is now and makes it read-only. The range is
    // widened to page boundaries (sysconf(_SC_PAGESIZE)), so the caller must own every page it is
    // widened to: a range ending part-way into a page takes that whole page over, and a guard page
    // right after such a range would be part of it. Ranges never overlap, and a range already
    // covered - whole or in part - is left alone, so calling this again for the same pages is
    // harmless. Returns quietly without tracking anything if a copy or the protection change fails,
    // or if the table of regions is full: the pages stay writable, so a run that should have been
    // restorable is not, and that shows up in the caller's own restore count.
    void track(void* start, size_t size);

    // Like track(), for memory whose original contents are all zeros - the pages of guest memory the
    // capture never touched: no copy is kept (nothing is read at track time and no shadow is mapped),
    // and restore() writes zeros to its written pages instead of copying. The caller asserts they are
    // zero; this does not check. Ranges of the two kinds never overlap either: asking for a range
    // already covered by the other kind is refused like any other overlap.
    void trackZero(void* start, size_t size);

    // For a SIGSEGV handler: true when `address` is in a tracked page and `write` is set. The page
    // is recorded and made writable again, so returning from the handler lets the write happen.
    // False for anything else, which leaves the fault to whoever asked for it - including when the
    // page was already recorded and made writable, when the page could not be made writable, and when
    // the list of recorded pages is full (kMaxDirtyPages): a harness treats that as a fault, which
    // ends the run.
    // Async-signal-safe: no allocation, no locks, no stdio, and a binary search over the regions.
    bool onFault(void* address, bool write);

    // Every page written since the last restore (or track) gets its original bytes back - copied from
    // the shadow of a track() region, zeros for a trackZero() region - and becomes read-only again.
    // Adjacent pages of the same region share one copy and one mprotect. Returns how many pages.
    std::size_t restore();

    // Makes every tracked region writable again and forgets the regions, their copies and their
    // bookkeeping. The bytes a run left behind stay where they are: this stops the tracking, it does
    // not undo the run. Tracked pages stay tracked until this is called, so nothing tracked may be
    // munmapped before it: restore() would then be writing into pages that are gone.
    void clear();
}
