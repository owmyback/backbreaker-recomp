// XStringVerify: the XDK asks LIVE's string service whether text a player typed is fit to show
// others. The game asks it of a custom team's names in an online match, the other player's team
// included, and stars out every letter of a string the service turns down.
//
// The XDK's function is linked into the game (title update: sub_8265D340). It packs the strings
// into a request for the LIVE app (XMsgStartIORequest app 0xFC, message 0x0005000C), and the app
// writes the service's answer into the caller's STRING_VERIFY_RESPONSE. No LIVE service answers
// here, and the runtime used to complete that request without writing an answer: the game then
// read a null pointer for the results and crashed (a custom team in Quick Match, build 8457677).
// This takes the XDK function's place and gives every string the service's "fine" (S_OK).
//
// The layout, from the game's code (sub_8266AAE8 asks, sub_8266ABA0 reads the answer), packed:
//   STRING_DATA            { u16 wStringSize; u32 pszString; }        6 bytes each
//   STRING_VERIFY_RESPONSE { u16 wNumStrings; u32 pStringResult; }    then the HRESULTs,
// which the game sizes as 6 + 4 per string.
#include "kernel.h"
#include "import_support.h"
#include "../log.h"

#if BB_TU2
#include <atomic>

using namespace mem;

namespace
{
    constexpr uint32_t ERROR_INVALID_PARAMETER = 87, ERROR_INSUFFICIENT_BUFFER = 122;
    std::atomic<uint32_t> g_calls{ 0 };
}

// u32 XStringVerify(u32 Flags, const char* Locale, u32 NumStrings, const STRING_DATA* Strings,
//                   u32 ResultsSize, STRING_VERIFY_RESPONSE* Results, XOVERLAPPED* Overlapped)
PPC_FUNC(sub_8265D340)
{
    const uint32_t count = ctx.r5.u32, size = ctx.r7.u32, results = ctx.r8.u32, overlapped = ctx.r9.u32;
    const uint64_t needed = 6 + uint64_t(count) * 4;
    uint32_t status = 0;
    if (count > 0xFFFF || !results)
        status = ERROR_INVALID_PARAMETER;
    else if (size < needed)
        status = ERROR_INSUFFICIENT_BUFFER;
    else if (!span(results, needed))
    {
        badGuestBuffer("XStringVerify", results, needed);
        status = ERROR_INVALID_PARAMETER;
    }
    if (status)
    {
        warn("[xam] XStringVerify: %u string(s), an answer of %u bytes: refused (%u)", count, size, status);
        ctx.r3.u64 = status;
        return;
    }
    write16(results, uint16_t(count));
    write32(results + 2, results + 6);
    for (uint32_t i = 0; i < count; i++)
        write32(results + 6 + i * 4, 0); // S_OK
    if (g_calls.fetch_add(1) < 20)
        info("[xam] XStringVerify: %u string(s), all fine (no LIVE string service to ask)", count);
    // With an overlapped, the call returns ERROR_IO_PENDING and the answer is in the overlapped
    ctx.r3.u64 = kernel::completeOverlapped(overlapped, 0);
}
#endif
