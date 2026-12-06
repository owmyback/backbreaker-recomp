// Checks tests/fuzz/dirty_pages.{h,cpp}: the pages a run wrote, caught as they are written and put
// back before the next run (#214). No game files and no runtime headers - it needs pages, a signal
// handler and a fork.
//
// Build and run:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/fuzz/dirty_pages_test.cpp tests/fuzz/dirty_pages.cpp \
//       -o build/dirty_pages_test && build/dirty_pages_test
//   clang++ -std=c++20 -Wall -Wextra -O2 -fsanitize=address,undefined tests/fuzz/dirty_pages_test.cpp \
//       tests/fuzz/dirty_pages.cpp -o build/dirty_pages_test_asan \
//       && ASAN_OPTIONS=handle_segv=0 build/dirty_pages_test_asan
// handle_segv=0 matters: otherwise the sanitizer takes SIGSEGV first and the tracker never sees the
// write it is there to record.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dirty_pages.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <signal.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
    int checks = 0, failures = 0;

    void expect(bool ok, const std::string& what)
    {
        checks++;
        if (!ok)
        {
            failures++;
            printf("FAIL %s\n", what.c_str());
        }
    }

    long page = 0;
    volatile sig_atomic_t seenFaults = 0; // every SIGSEGV that reached our handler
    volatile sig_atomic_t oursFaults = 0; // the ones onFault took

    // The harness's handler, as the fuzz harness will have it: SA_SIGINFO, the write bit out of the
    // error code, and the default put back when the tracker says the fault is not its own.
    void onSigsegv(int, siginfo_t* info, void* vc)
    {
        __atomic_fetch_add(&seenFaults, 1, __ATOMIC_RELAXED);
        const auto* regs = static_cast<const ucontext_t*>(vc);
        const bool write = (regs->uc_mcontext.gregs[REG_ERR] & 2) != 0;
        if (fuzz::dirty::onFault(info->si_addr, write))
        {
            __atomic_fetch_add(&oursFaults, 1, __ATOMIC_RELAXED);
            return; // the page is writable again: the instruction runs as it was
        }
        signal(SIGSEGV, SIG_DFL); // not ours: let the same fault kill the process, as it would have
    }

    void installHandler()
    {
        struct sigaction sa{};
        sa.sa_sigaction = onSigsegv;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        expect(sigaction(SIGSEGV, &sa, nullptr) == 0, "the SIGSEGV handler is installed");
    }

    // `count` pages of read-write memory, page-aligned like everything here
    uint8_t* pagesOf(std::size_t count)
    {
        void* p = mmap(nullptr, count * std::size_t(page), PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        expect(p != MAP_FAILED, "the test's " + std::to_string(count) + "-page buffer is mapped");
        return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
    }

    // A different byte on every page, so a put-back page is told from a written one
    void paint(uint8_t* p, std::size_t count, int seed)
    {
        for (std::size_t i = 0; i < count; i++)
            std::memset(p + i * std::size_t(page), uint8_t(seed + int(i)), std::size_t(page));
    }

    bool sameByte(const uint8_t* p, std::size_t offset, int value) { return p[offset] == uint8_t(value); }

    // How many mappings this process has (/proc/self/maps): every region that needs a shadow copy or
    // out-of-line bits costs one, which is what a capture of thousands of runs would run into.
    long mapCount()
    {
        FILE* f = fopen("/proc/self/maps", "r");
        if (!f) return -1;
        long n = 0;
        char line[512];
        while (fgets(line, sizeof line, f)) n++;
        fclose(f);
        return n;
    }

    // Bytes of this process actually in memory (/proc/self/statm, field 2), to show that tracking
    // gigabytes of zeros does not put gigabytes into the process.
    long residentBytes()
    {
        FILE* f = fopen("/proc/self/statm", "r");
        if (!f) return -1;
        long virtualPages = 0, residentPages = 0;
        const int got = fscanf(f, "%ld %ld", &virtualPages, &residentPages);
        fclose(f);
        return got == 2 ? residentPages * sysconf(_SC_PAGESIZE) : -1;
    }

    // Run `body` in a child and report the signal it died of (-1 if it survived)
    int dieOf(void (*body)())
    {
        const pid_t kid = fork();
        if (kid == 0)
        {
            body();
            _exit(0);
        }
        int status = 0;
        waitpid(kid, &status, 0);
        return WIFSIGNALED(status) ? WTERMSIG(status) : -1;
    }

    void* guard = nullptr; // one PROT_NONE page: nobody's tracked memory

    volatile int sink = 0; // so a read of the guard page is not optimised away

    volatile uint8_t* unrecordable = nullptr; // a tracked page the list had no room for

    void writeGuard() { *static_cast<volatile int*>(guard) = 1; }
    void writeUnrecordable() { *unrecordable = 0x5A; }
    void readGuard() { sink = *static_cast<volatile int*>(guard); }
}

int main()
{
    page = sysconf(_SC_PAGESIZE);
    expect(page > 0, "the page size is known");
    if (page <= 0) return 1;
    installHandler();

    // ---- Reads record nothing ----
    uint8_t* buf = pagesOf(4);
    if (buf)
    {
        paint(buf, 4, 0x10); // pages hold 0x10, 0x11, 0x12, 0x13
        fuzz::dirty::track(buf, 4 * std::size_t(page));

        unsigned sum = 0;
        for (std::size_t i = 0; i < 4; i++) sum += buf[i * std::size_t(page)];
        expect(seenFaults == 0, "reading a tracked page takes no fault (it is still readable)");
        expect(fuzz::dirty::restore() == 0, "a run that only reads puts no page back");
        expect(sum == 0x10 + 0x11 + 0x12 + 0x13, "and the bytes are untouched");

        // ---- One page written ----
        buf[2 * std::size_t(page)] = 0xEE;
        expect(seenFaults == 1 && oursFaults == 1, "the first write to a tracked page reached the handler");
        expect(fuzz::dirty::restore() == 1, "one written page counts one");
        expect(sameByte(buf, 2 * std::size_t(page), 0x12), "and its bytes are the ones track() kept");

        // ---- Many writes to one page ----
        for (int i = 0; i < 50; i++) buf[2 * std::size_t(page) + std::size_t(i)] = uint8_t(i);
        expect(seenFaults == 2, "a page already recorded stays writable, so it faults once more at most");
        expect(fuzz::dirty::restore() == 1, "a page written fifty times is recorded once");
        expect(sameByte(buf, 2 * std::size_t(page), 0x12), "and one page put back, not fifty");

        // ---- After a restore, a fresh write is recorded again ----
        buf[0] = 0x01;
        expect(fuzz::dirty::restore() == 1, "after restore() a new write is recorded again");
        expect(sameByte(buf, 0, 0x10), "and that page goes back too");
    }

    // ---- Two separate regions ----
    uint8_t* other = pagesOf(3);
    if (buf && other)
    {
        paint(other, 3, 0x40);
        fuzz::dirty::track(other, 3 * std::size_t(page)); // track() a second time, a second region

        buf[1 * std::size_t(page)] = 0xAA;
        other[2 * std::size_t(page)] = 0xBB;
        expect(fuzz::dirty::restore() == 2, "one page in each of two regions counts two");
        expect(sameByte(buf, std::size_t(page), 0x11) && sameByte(other, 2 * std::size_t(page), 0x42),
               "and each page goes back to its own copy");

        // A range already covered is not tracked twice, so a page of it still counts once
        fuzz::dirty::track(buf, 4 * std::size_t(page));
        buf[3 * std::size_t(page)] = 0xCC;
        expect(fuzz::dirty::restore() == 1, "tracking the same range again does not track it twice");

        // ---- A memcpy across a page boundary ----
        // The last 8 bytes of page 1 and the first 8 of page 2: two faults, two pages recorded, and
        // restore() puts both back (as one run of adjacent pages).
        const std::size_t off = 2 * std::size_t(page) - 8;
        std::memset(buf + off, 0x77, 16);
        expect(fuzz::dirty::restore() == 2, "a memcpy across a page boundary records both pages");
        expect(sameByte(buf, off, 0x11) && sameByte(buf, off + 8, 0x12), "and puts both back");
    }

    // ---- A fault that is not the tracker's ----
    guard = mmap(nullptr, std::size_t(page), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    expect(guard != MAP_FAILED, "the guard page is mapped");
    if (guard != MAP_FAILED)
    {
        expect(dieOf(writeGuard) == SIGSEGV, "a write outside every tracked region is not handled: the child died of SIGSEGV");
        expect(dieOf(readGuard) == SIGSEGV, "a read fault outside every tracked region is not handled either");
        munmap(guard, std::size_t(page));
    }

    // ---- clear() stops the tracking ----
    if (buf && other)
    {
        fuzz::dirty::clear();
        const auto before = seenFaults;
        paint(buf, 4, 0x90);
        paint(other, 3, 0x90);
        expect(seenFaults == before, "after clear() writes take no fault at all");
        expect(fuzz::dirty::restore() == 0, "and restore() has nothing left to put back");
        munmap(buf, 4 * std::size_t(page));
        munmap(other, 3 * std::size_t(page));
    }

    // ---- The edges a harness can hit ----
    {
        expect(!fuzz::dirty::onFault(nullptr, true), "onFault naming no address is not ours");
        expect(!fuzz::dirty::onFault(reinterpret_cast<void*>(1), false), "and a read is never ours");
        expect(fuzz::dirty::restore() == 0, "with nothing tracked, restore() returns 0");
        fuzz::dirty::track(nullptr, 0); // asked for nothing
        expect(fuzz::dirty::restore() == 0, "tracking nothing tracks nothing");

        // A range that does not begin on a page boundary: the whole page it sits in is taken over,
        // which is what a page-level tracker has to do.
        uint8_t* mid = pagesOf(2);
        if (mid)
        {
            paint(mid, 2, 0x20);
            fuzz::dirty::track(mid + 100, 50);
            const auto before = seenFaults;
            mid[0] = 0x77; // a byte the caller never named, but the same page
            expect(seenFaults == before + 1, "an unaligned range still takes over its whole page");
            expect(fuzz::dirty::restore() == 1, "and that one page goes back");
            expect(mid[0] == 0x20 && mid[100] == 0x20 && mid[std::size_t(page)] == 0x21,
                   "with the page it does not cover left alone");
            fuzz::dirty::clear(); // tracked pages are unmapped only after this
            munmap(mid, 2 * std::size_t(page));
        }

        // A range that overlaps one already tracked is refused with false, whichever kind asks, and
        // changes nothing - the harness refuses to run on false rather than run and count restores.
        uint8_t* one = pagesOf(2);
        if (one)
        {
            paint(one, 2, 0x20);
            expect(fuzz::dirty::track(one, 2 * std::size_t(page)), "a fresh range is tracked, and says so");
            expect(!fuzz::dirty::track(one, 2 * std::size_t(page)), "the same range asked again says false");
            expect(!fuzz::dirty::trackZero(one + std::size_t(page), std::size_t(page)),
                   "and so does a range inside it, asked as the other kind");
            one[0] = 0x33;
            expect(fuzz::dirty::restore() == 1, "so the page is still tracked once, not twice");
            fuzz::dirty::clear(); // before unmapping: tracked pages must not go away while tracked
            munmap(one, 2 * std::size_t(page));
        }
        expect(!fuzz::dirty::track(nullptr, 0), "a call with no range says false and tracks nothing");

        // A page already recorded that reports another write fault is made writable again and answered
        // with true. It cannot happen inside a run - only restore() puts a recorded page back to
        // read-only, and it unmarks it first - so it is checked by calling onFault() twice.
        uint8_t* twice = pagesOf(1);
        if (twice)
        {
            fuzz::dirty::track(twice, std::size_t(page));
            *twice = 0x01; // the write that gets caught: recorded, and writable again
            expect(fuzz::dirty::onFault(twice, true), "a second fault on a recorded page is ours too, and leaves it writable");
            *twice = 0x02; // writable: no fault behind this one
            expect(fuzz::dirty::restore() == 1, "and the page is still recorded once, not twice");
            fuzz::dirty::clear();
            munmap(twice, std::size_t(page));
        }
    }

    // ---- A capture's shape: 5,000 short runs of pages, alternating kinds ----
    // One mapping carved into runs of one to eight pages: even runs hold bytes and are track()'d, odd
    // runs were never touched and are trackZero()'d. A few hundred random writes, then every page of
    // every run is checked to hold its copy or a zero. This is what the region table is really for,
    // and it is where per-region bookkeeping would show up as memory.
    {
        std::vector<std::pair<std::size_t, std::size_t>> runs; // page offset, length, in order
        std::size_t total = 0;
        for (int i = 0; i < 5000; i++)
        {
            const std::size_t len = std::size_t(1 + i % 8);
            runs.push_back({total, len});
            total += len;
        }
        uint8_t* span = pagesOf(total);
        if (span)
        {
            const long mapsBefore = mapCount(), rssBefore = residentBytes();
            bool tracked = true;
            // Four passes over the runs, so the table is inserted into in the middle as well as at the
            // end: a capture would not be handed over in address order.
            for (int pass = 0; pass < 4; pass++)
                for (std::size_t i = std::size_t(pass); i < runs.size(); i += 4)
                {
                    const auto [off, len] = runs[i];
                    uint8_t* at = span + off * std::size_t(page);
                    if (i % 2 == 0)
                    {
                        paint(at, len, 0xA0);
                        tracked = tracked && fuzz::dirty::track(at, len * std::size_t(page));
                    }
                    else tracked = tracked && fuzz::dirty::trackZero(at, len * std::size_t(page));
                }
            expect(tracked, "all 5,000 regions were tracked, alternating kinds");
            printf("5,000 regions (half of them copied): %ld more mappings, %ld KiB more resident\n",
                   mapCount() - mapsBefore, (residentBytes() - rssBefore) / 1024);

            std::vector<bool> wrote(total, false);
            uint64_t state = 0x5EED1234u;
            auto rnd = [&]() { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return state; };
            const auto before = seenFaults;
            std::size_t distinct = 0;
            for (int w = 0; w < 600; w++)
            {
                const std::size_t pg = rnd() % total;
                span[pg * std::size_t(page) + (w % 8)] = uint8_t(w);
                if (!wrote[pg]) { wrote[pg] = true; distinct++; }
            }
            expect(seenFaults == before + sig_atomic_t(distinct),
                   "every written page faulted exactly once, whichever kind it belongs to");
            expect(fuzz::dirty::restore() == distinct, "and restore() puts back exactly the pages written");

            bool ok = true;
            for (std::size_t i = 0; i < runs.size() && ok; i++)
            {
                const auto [off, len] = runs[i];
                for (std::size_t p = 0; p < len && ok; p++)
                    for (std::size_t b = 0; b < std::size_t(page); b += 128)
                    {
                        const uint8_t got = span[(off + p) * std::size_t(page) + b];
                        ok = ok && (i % 2 == 0 ? got == uint8_t(0xA0 + int(p)) : got == 0);
                    }
            }
            expect(ok, "every page of every run holds what its kind owes: the painted byte, or a zero");
            fuzz::dirty::clear();
            munmap(span, total * std::size_t(page));
        }
    }

    // ---- trackZero(): pages that are zeros, with no copy behind them ----
    {
        const std::size_t gib = 1024 * 1024 * 1024;
        const std::size_t zPages = 4 * gib / std::size_t(page);
        uint8_t* z = static_cast<uint8_t*>(mmap(nullptr, 4 * gib, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        expect(z != MAP_FAILED, "the 4 GiB zero region is mapped");
        if (z)
        {
            const long rssBefore = residentBytes();
            const auto before = seenFaults;
            fuzz::dirty::trackZero(z, 4 * gib);
            const long rssAfterTrack = residentBytes();
            printf("4 GiB zero region: RSS grew %ld KiB to track it, %ld MiB of it is in memory\n",
                   rssAfterTrack >= 0 && rssBefore >= 0 ? (rssAfterTrack - rssBefore) / 1024 : -1,
                   rssAfterTrack >= 0 ? rssAfterTrack / (1024 * 1024) : -1);
            expect(rssAfterTrack >= 0 && rssAfterTrack - rssBefore < 16 * 1024 * 1024,
                   "tracking 4 GiB of zeros costs bookkeeping, not memory: RSS grew under 16 MiB");

            for (std::size_t i = 0; i < 100; i++) // 100 pages, far apart
                z[(i * 104729) % zPages * std::size_t(page)] = 0x5C;
            expect(seenFaults == before + 100, "each of the 100 written pages faulted once");
            expect(fuzz::dirty::restore() == 100, "restore() puts all 100 back");

            bool allZero = true;
            for (std::size_t i = 0; i < 100; i++)
                for (std::size_t b = 0; b < std::size_t(page); b += 64)
                    allZero = allZero && z[((i * 104729) % zPages) * std::size_t(page) + b] == 0;
            expect(allZero, "and what came back into them was zeros");
            const long rssAfter = residentBytes();
            expect(rssAfter - rssBefore < 64 * 1024 * 1024,
                   "after writing and restoring 100 pages, RSS is still under 64 MiB above where it started");

            // The two kinds side by side: one mapping, half of it copied and half of it zeros.
            uint8_t* both = pagesOf(8);
            if (both)
            {
                paint(both, 4, 0x60); // pages 0..3 have bytes, pages 4..7 were never touched
                fuzz::dirty::track(both, 4 * std::size_t(page));
                fuzz::dirty::trackZero(both + 4 * std::size_t(page), 4 * std::size_t(page));
                const auto b2 = seenFaults;
                both[0] = 0x11;                    // in the copied half
                both[5 * std::size_t(page)] = 0x22; // in the zero half
                expect(seenFaults == b2 + 2, "a page of either kind faults");
                expect(fuzz::dirty::restore() == 2, "and both go back");
                expect(sameByte(both, 0, 0x60) && sameByte(both, 5 * std::size_t(page), 0x00),
                       "each kind gets its own kind of back: the bytes track() kept, or zeros");
                fuzz::dirty::trackZero(both + 3 * std::size_t(page), 2 * std::size_t(page)); // straddles both
                both[3 * std::size_t(page)] = 0x33;
                expect(fuzz::dirty::restore() == 1,
                       "a range already covered is refused whichever kind asked, so the page counts once");
                fuzz::dirty::clear(); // before unmapping, as always
                munmap(both, 8 * std::size_t(page));
            }

            fuzz::dirty::clear(); // the 4 GiB region is done with: stop tracking before unmapping
            munmap(z, 4 * gib);

            // The list of pages to put back is capped, and a full list is a fault the caller keeps.
            // Filled through onFault() directly, over a region with more pages than the cap, and in
            // address order (a page-by-page mprotect out of order would split the region into more
            // mappings than the kernel allows). Nothing is written, so it costs the bookkeeping and a
            // million mprotects rather than gigabytes of memory.
            const std::size_t capPages = std::size_t(fuzz::dirty::kMaxDirtyPages);
            const std::size_t capBytes = (capPages + 8) * std::size_t(page);
            uint8_t* cap = static_cast<uint8_t*>(mmap(nullptr, capBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
            expect(cap != MAP_FAILED, "the region for the cap check is mapped");
            if (cap != MAP_FAILED)
            {
                fuzz::dirty::trackZero(cap, capBytes);
                bool allTrue = true;
                for (std::size_t i = 0; i < capPages; i++)
                    allTrue = allTrue && fuzz::dirty::onFault(cap + i * std::size_t(page), true);
                expect(allTrue, "every page up to the cap is recorded");
                expect(!fuzz::dirty::onFault(cap + capPages * std::size_t(page), true),
                       "with the list full, onFault() says the fault is not its own");
                unrecordable = cap + capPages * std::size_t(page); // still read-only, so it still faults
                expect(dieOf(writeUnrecordable) == SIGSEGV,
                       "and that page was left read-only: writing it takes a real SIGSEGV");
                fuzz::dirty::clear(); // not restore(): that would clear four gigabytes
                munmap(cap, capBytes);
            }
        }
    }

    // ---- Speed: 512 MiB tracked, 10,000 rounds of 50 random page writes and a restore ----
    {
        const std::size_t mib = 1024 * 1024;
        const std::size_t bigPages = 512 * mib / std::size_t(page);
        uint8_t* big = pagesOf(bigPages);
        if (big)
        {
            std::memset(big, 0x5A, bigPages * std::size_t(page)); // in the pages before track() copies them
            fuzz::dirty::track(big, bigPages * std::size_t(page));

            constexpr int kRounds = 10000, kWrites = 50;
            uint64_t state = 0x2545F4964914F1C5ull; // fixed seed: the same pages every run
            auto rnd = [&]() {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                return state;
            };

            const auto t0 = std::chrono::steady_clock::now();
            std::size_t pages = 0;
            int rounds = 0;
            for (; rounds < kRounds; rounds++)
            {
                for (int w = 0; w < kWrites; w++) big[(rnd() % bigPages) * std::size_t(page)] = uint8_t(rnd());
                pages += fuzz::dirty::restore();
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const double rate = secs > 0 ? double(rounds) / secs : 0.0;
            printf("speed: %d rounds of %d random writes, %zu pages put back, in %.3f s: %.0f rounds a second\n",
                   kRounds, kWrites, pages, secs, rate);
            expect(pages <= std::size_t(kRounds) * kWrites && pages >= std::size_t(kRounds),
                   "every round records at least one and at most fifty pages");
            expect(rate >= 1000.0, "at least 1,000 rounds a second, which is the fuzz harness's budget");
            fuzz::dirty::clear();
            munmap(big, bigPages * std::size_t(page));
        }
    }

    // ---- Speed again, with the two kinds next to each other: 512 MiB copied, 3 GiB of zeros ----
    // Half of each round's writes land in the copied region and half in the zero region, where they
    // land in the first 64 MiB of it: enough to exercise both paths at speed, and it keeps this
    // test's own memory bounded instead of touching gigabytes.
    {
        const std::size_t mib = 1024 * 1024;
        const std::size_t bigPages = 512 * mib / std::size_t(page);
        const std::size_t zeroPages = 3 * 1024 * mib / std::size_t(page);
        const std::size_t windowPages = 64 * mib / std::size_t(page);
        uint8_t* big = pagesOf(bigPages);
        uint8_t* zer = static_cast<uint8_t*>(mmap(nullptr, zeroPages * std::size_t(page), PROT_READ | PROT_WRITE,
                                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        if (big && zer != MAP_FAILED)
        {
            std::memset(big, 0x5A, bigPages * std::size_t(page));
            fuzz::dirty::track(big, bigPages * std::size_t(page));
            fuzz::dirty::trackZero(zer, zeroPages * std::size_t(page));

            constexpr int kRounds = 10000, kWrites = 50;
            uint64_t state = 0x0DDC0DCCAA94A3L; // a different fixed seed from the run above
            auto rnd = [&]() {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                return state;
            };

            const long rssBefore = residentBytes();
            const auto t0 = std::chrono::steady_clock::now();
            std::size_t pages = 0;
            int rounds = 0;
            for (; rounds < kRounds; rounds++)
            {
                for (int w = 0; w < kWrites; w += 2)
                {
                    big[(rnd() % bigPages) * std::size_t(page)] = uint8_t(rnd());
                    zer[(rnd() % windowPages) * std::size_t(page)] = uint8_t(rnd());
                }
                pages += fuzz::dirty::restore();
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            const double rate = secs > 0 ? double(rounds) / secs : 0.0;
            const long rssGrew = residentBytes() - rssBefore;
            printf("speed, copied next to zeros: %d rounds of %d random writes, %zu pages put back, in %.3f s: "
                   "%.0f rounds a second (RSS grew %ld MiB over a 3 GiB zero region)\n",
                   kRounds, kWrites, pages, secs, rate, rssGrew / (1024 * 1024));
            // Not exactly fifty per round: the zero-region writes share a 64 MiB window, so a few
            // hundred of the 250,000 of them land on a page this round already dirtied.
            expect(pages <= std::size_t(kRounds) * kWrites && pages >= std::size_t(kRounds) * kWrites * 99 / 100,
                   "with both kinds in reach, 99% or more of the fifty writes per round land on a fresh page");
            expect(rate >= 1000.0, "still at least 1,000 rounds a second with 3 GiB of zeros alongside");
            expect(rssGrew < 512 * 1024 * 1024, "and the 3 GiB zero region never came into memory");
            fuzz::dirty::clear();
            munmap(zer, zeroPages * std::size_t(page));
            munmap(big, bigPages * std::size_t(page));
        }
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
