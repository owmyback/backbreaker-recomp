// #214, target 3: a datagram from the other player in a match, as the game takes it in. It runs
// the game's online update (sub_822FDBA8, Title Update 2: it ticks the comms layer, whose update
// reads the match socket, and goes on with what came) of a game captured in a match
// (BB_FUZZ_CAPTURE: --fuzz-capture, or scripts/online_test.sh with ONLINE_TEST_CAPTURE), and the
// match socket gives the input as the one datagram that has arrived, from the other player's
// address, as the runtime's WSARecvFrom would. The game's calls to send go nowhere and succeed.
// The capture's .seeds/ folder has the datagrams that came after it: the corpus to start from.
// BB_FUZZ_VERBOSE=1 says what each run did, and lists the import calls of the first.
// BB_FUZZ_RECOVER=1 runs the update under the guard a match has (online/peer_guards.h): an input
// that makes it fault in guest memory ends the update, as in a match, and is no finding.
// BB_FUZZ_AFTER=N then runs N more updates with nothing more arriving, as the game goes on once
// the other player is cut off: an input that makes one of those fault is a finding.
#include "harness.h"
#include "kernel/kernel.h"
#include "online/capture_format.h"
#include "online/packet_check.h"
#include "online/online.h"
#include "online/peer_guards.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

extern "C" PPC_FUNC(__imp__sub_822FDBA8); // the game's online update (the capture's entry)

namespace
{
    constexpr uint32_t kEntry = 0x822FDBA8;
    constexpr uint32_t kWouldBlock = 10035; // WSAEWOULDBLOCK
    constexpr uint16_t kInet = 2;           // AF_INET

    fuzz::Capture g_capture;
    std::vector<uint8_t> g_datagram;
    online::Side g_side = online::Side::Unknown; // the captured game's, as its own flags say
    bool g_given = false;
    uint32_t g_lastError = 0, g_sends = 0;
    bool g_verbose = false;
    bool g_ended = false; // BB_FUZZ_RECOVER: the guard ended this run's update

    // The update under the guard, as in a match (BB_FUZZ_RECOVER)
    void guardedUpdate(PPCContext& __restrict ctx, uint8_t* base)
    {
        const uint64_t before = online::peer_guard::ended(); // any of its frames (the update, the comms tick, a message)
        online::peer_guard::run(__imp__sub_822FDBA8, ctx, base, true);
        g_ended = online::peer_guard::ended() != before;
    }
}

// The game's wrappers of the socket calls (Title Update 2), each the import's arguments without its
// first: WSARecvFrom(socket, buffers, count, received*, flags*, from*, fromLen*, overlapped,
// completion). The input once, then nothing more has arrived.
PPC_FUNC(sub_8265FA78)
{
    (void)base;
    const uint32_t buffers = ctx.r4.u32, count = std::min<uint32_t>(ctx.r5.u32, 16), received = ctx.r6.u32;
    const uint32_t flags = ctx.r7.u32, from = ctx.r8.u32, fromLen = ctx.r9.u32;
    if (g_given)
    {
        if (received) fuzz::put32(received, 0);
        g_lastError = kWouldBlock;
        ctx.r3.s64 = -1;
        return;
    }
    g_given = true;
    size_t copied = 0;
    for (uint32_t i = 0; i < count && copied < g_datagram.size(); i++)
    {
        const size_t n = std::min<size_t>(fuzz::get32(buffers + i * 8), g_datagram.size() - copied);
        fuzz::put(fuzz::get32(buffers + i * 8 + 4), g_datagram.data() + copied, n);
        copied += n;
    }
    if (received) fuzz::put32(received, uint32_t(copied));
    if (flags) fuzz::put32(flags, 0);
    if (from)
    {
        for (uint32_t i = 0; i < 16; i += 4) fuzz::put32(from + i, 0);
        fuzz::put16(from + 0, kInet);
        fuzz::put16(from + 2, uint16_t(online::capture::kPeerPort));
        fuzz::put32(from + 4, g_capture.peer);
    }
    if (fromLen) fuzz::put32(fromLen, 16);
    ctx.r3.u64 = 0;
}

// WSAGetLastError
PPC_FUNC(sub_8265FB48)
{
    (void)base;
    ctx.r3.u64 = g_lastError;
}

// WSASendTo(socket, buffers, count, sent*, flags, to*, toLen, overlapped, completion): all of it sent
PPC_FUNC(sub_8265FAE8)
{
    (void)base;
    const uint32_t buffers = ctx.r4.u32, count = std::min<uint32_t>(ctx.r5.u32, 16), sent = ctx.r6.u32;
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; i++) total += fuzz::get32(buffers + i * 8);
    if (sent) fuzz::put32(sent, total);
    g_sends++;
    ctx.r3.u64 = 0;
}

extern "C" int LLVMFuzzerInitialize(int*, char***)
{
    g_capture = fuzz::setUpFromCapture();
    g_verbose = std::getenv("BB_FUZZ_VERBOSE") != nullptr;
    if (g_capture.entry != kEntry)
    {
        std::fprintf(stderr, "fuzz_receive: the capture is at %08X, not the online update (%08X)\n", g_capture.entry, kEntry);
        std::exit(2);
    }
    // Which side of the match the captured game is: the runtime checks packets as that side
    // (kernel/xnet.cpp, matchSide)
    uint8_t hosting = 0, joined = 0;
    fuzz::get(0x82B7FF00, &hosting, 1);
    fuzz::get(0x82B7A88B, &joined, 1);
    g_side = hosting == joined ? online::Side::Unknown : hosting ? online::Side::Host : online::Side::Joined;
    std::fprintf(stderr, "fuzz_receive: the captured game is %s\n", g_side == online::Side::Host ? "the host" : g_side == online::Side::Joined ? "the game that joined" : "neither side");
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > online::kMaxDatagram) return -1;
    // What the runtime would hand the game (runtime/online/packet_check.h): a datagram the checks
    // refuse never reaches the parse, so the fuzzer doesn't explore it either, and one that passes
    // reaches it unpacked. Set BB_FUZZ_UNCHECKED=1 to hand the game the input as it is, for finding
    // what the checks should catch.
    static const bool unchecked = std::getenv("BB_FUZZ_UNCHECKED") != nullptr;
    uint8_t plain[online::packets::kMaxPlain];
    size_t plainSize = 0;
    if (!unchecked && !online::prepareDatagram(data, size, g_side, plain, plainSize)) return -1;
    PPCContext& ctx = fuzz::resetToCapture();
    if (unchecked) g_datagram.assign(data, data + size);
    else g_datagram.assign(plain, plain + plainSize);
    g_given = false;
    g_lastError = 0;
    g_sends = 0;
    static const bool recover = std::getenv("BB_FUZZ_RECOVER") != nullptr;
    static const int after = std::getenv("BB_FUZZ_AFTER") ? std::atoi(std::getenv("BB_FUZZ_AFTER")) : 0;
    g_ended = false;
    const bool ran = fuzz::call(recover ? guardedUpdate : __imp__sub_822FDBA8, ctx);
    if (ran && g_ended && after > 0)
    {
        g_given = true; // nothing more arrives
        for (int i = 0; i < after; i++)
        {
            g_ended = false;
            if (!fuzz::call(guardedUpdate, ctx)) fuzz::finding("update %d after the guard ended one: the game stopped itself", i + 1);
            if (g_ended) fuzz::finding("update %d after the guard ended one was ended too", i + 1);
        }
        if (g_verbose) std::fprintf(stderr, "receive: %d updates after it returned\n", after);
        g_ended = true;
    }
    static bool checked = false;
    if (g_verbose)
    {
        std::fprintf(stderr, "receive: %zu bytes, %s, %s, %u sends (%zu pages put back before it)\n", size,
                     g_given ? "read" : "not read",
                     !ran ? "the game stopped itself" : g_ended ? "the guard ended the update" : "the update returned", g_sends,
                     fuzz::restoredPages());
        if (!checked) kernel::printTrace(0, 400);
    }
    if (!checked && ran && !g_ended && !g_given)
    {
        std::fprintf(stderr, "fuzz_receive: the online update didn't read the match socket: the capture is of another state\n");
        std::exit(2);
    }
    checked = true;
    return 0;
}
