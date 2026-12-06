// #214, target 2: the host's QoS payload, as the game reads it after a search by ID (a friend
// code): sub_82678000 (Title Update 2) reads it into the search's entry and result, then
// sub_8266D9B8, which the game calls when it is done with a search, frees what that left. The input
// is the payload, which the host chooses. The session service keeps it and the runtime passes it on
// only when online::checkQosPayload takes it (runtime/online/qos_payload.h, runtime/kernel/xnet.cpp),
// so that check comes first here: the target fuzzes what reaches the game. An input the check
// refuses is not run, unless BB_FUZZ_QOS_UNCHECKED is set (to see what the check keeps out).
//
// The payload's last byte is the last before an inaccessible page, as in the runtime's copy (its
// own allocation). The search data is built as the game and the runtime leave it at that point: the
// game's 224 bytes (new), the by-ID flag at +17, one 624-byte entry at +8 set up by the game's own
// routine and then as the parse's caller fills it, at +204 the results buffer that
// XSessionSearchByID filled (a count, a pointer, one 92-byte XSESSION_SEARCHRESULT with no contexts
// or properties: the runtime gives a by-ID result none), and the XNQOSINFO of the lookup as
// XNetQosLookup writes it for an answer with data. Everything the destroy routine frees comes from
// the harness's heap (game_heap.cpp), so a free of anything else is a finding. So is a change to
// the entry or the result outside the fields the parse fills (the harness's guard pages can't see
// a write inside a block).
#include "harness.h"
#include "online/qos_payload.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

PPC_EXTERN_FUNC(sub_82678000); // reads the QoS payload into a search entry and its result
PPC_EXTERN_FUNC(sub_8266DE40); // sets up a search entry
PPC_EXTERN_FUNC(sub_8266D9B8); // the search data's destroy routine

namespace
{
    constexpr uint32_t kSearchSize = 224, kEntrySize = 624, kResultSize = 92;
    constexpr size_t kMaxPayload = 512;
    constexpr uint8_t kAnswered = 0x01 | 0x02 | 0x08; // complete, contacted, data received

    // The fields the parse fills in the entry and in the result (Title Update 2's layout)
    constexpr uint32_t kEntryUsers = 544, kEntryUserCount = 536;
    bool entryFieldOfTheParse(uint32_t at, unsigned users)
    {
        return (at >= kEntryUsers && at < kEntryUsers + 8 * users) || (at >= kEntryUserCount && at < kEntryUserCount + 4) ||
               at == 528 || (at >= 532 && at < 536) || (at >= 576 && at < 580);
    }
    bool resultFieldOfTheParse(uint32_t at) { return at >= 76 && at < 92; }

    void compare(const char* what, const uint8_t* before, const uint8_t* after, uint32_t size, auto fieldOfTheParse)
    {
        for (uint32_t at = 0; at < size; at++)
            if (before[at] != after[at] && !fieldOfTheParse(at))
                fuzz::finding("qos: the parse changed byte %u of the %s, outside the fields it fills", at, what);
    }
}

extern "C" int LLVMFuzzerInitialize(int*, char***)
{
    fuzz::setUp();
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    static const bool unchecked = std::getenv("BB_FUZZ_QOS_UNCHECKED") != nullptr;
    online::QosPayload shape;
    if (size == 0 || size > kMaxPayload || (!online::checkQosPayload(data, size, &shape) && !unchecked)) return -1;
    PPCContext& ctx = fuzz::reset();
    const uint32_t payload = fuzz::guardedBuffer(0, size);
    const uint32_t qos = fuzz::guardedBuffer(1, 24);
    fuzz::put(payload, data, size);
    fuzz::put8(qos + 0, kAnswered);
    fuzz::put16(qos + 2, 1);
    fuzz::put16(qos + 4, 1);
    fuzz::put16(qos + 6, uint16_t(size));
    fuzz::put32(qos + 8, payload);
    fuzz::put16(qos + 12, 30);
    fuzz::put16(qos + 14, 30);
    fuzz::put32(qos + 16, 5000000);
    fuzz::put32(qos + 20, 5000000);

    const uint32_t search = fuzz::heapAlloc(kSearchSize);
    const uint32_t entry = fuzz::heapAlloc(kEntrySize);
    const uint32_t results = fuzz::heapAlloc(8 + kResultSize);
    const uint32_t result = results + 8;
    fuzz::put8(search + 17, 1);  // by ID
    fuzz::put32(search + 12, 0); // the entry the parse fills
    fuzz::put32(search + 8, entry);
    fuzz::put32(search + 204, results);
    fuzz::put32(results + 0, 1);
    fuzz::put32(results + 4, result);

    ctx.r3.u64 = entry;
    if (!fuzz::call(sub_8266DE40, ctx)) fuzz::finding("qos: the game's entry setup stopped");
    // What the parse's caller (sub_826783E8) stores before it: the result's address, a quality
    // figure from the lookup, the median round trip, and the result's slots, all told
    fuzz::put32(entry + 580, result);
    fuzz::put32(entry + 520, 3);
    fuzz::put32(entry + 524, 30);
    fuzz::put32(entry + 532, 2);
    uint8_t entryBefore[kEntrySize], resultBefore[kResultSize];
    fuzz::get(entry, entryBefore, kEntrySize);
    fuzz::get(result, resultBefore, kResultSize);

    PPCContext& parse = fuzz::context();
    parse.r3.u64 = search;
    parse.r4.u64 = 0;
    parse.r5.u64 = qos;
    const bool read = fuzz::call(sub_82678000, parse);
    if (read)
    {
        uint8_t entryAfter[kEntrySize], resultAfter[kResultSize];
        fuzz::get(entry, entryAfter, kEntrySize);
        fuzz::get(result, resultAfter, kResultSize);
        const unsigned room = std::min(shape.users, online::kQosMostUsers);
        compare("search entry", entryBefore, entryAfter, kEntrySize, [&](uint32_t at) { return entryFieldOfTheParse(at, room); });
        compare("search result", resultBefore, resultAfter, kResultSize, resultFieldOfTheParse);
        if (fuzz::get32(entry + kEntryUserCount) != shape.users)
            fuzz::finding("qos: the entry counts %u users, the payload has %u", fuzz::get32(entry + kEntryUserCount), shape.users);
        if (fuzz::get32(result + 80) != shape.contexts || fuzz::get32(result + 76) != shape.properties)
            fuzz::finding("qos: the result has %u contexts and %u properties, the payload %u and %u", fuzz::get32(result + 80),
                          fuzz::get32(result + 76), shape.contexts, shape.properties);
        if (std::getenv("BB_FUZZ_VERBOSE"))
            std::fprintf(stderr, "qos: %u users, %u contexts, %u properties\n", shape.users, shape.contexts, shape.properties);

        PPCContext& done = fuzz::context();
        done.r3.u64 = search;
        fuzz::call(sub_8266D9B8, done);
    }
    if (std::getenv("BB_FUZZ_VERBOSE"))
        std::fprintf(stderr, "qos: %zu bytes, %s\n", size, read ? "read and the search destroyed" : "the game stopped itself");
    return 0;
}
