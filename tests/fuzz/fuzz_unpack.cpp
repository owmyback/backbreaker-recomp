// #214, target 1: the game's unpacker for packed match datagrams (sub_82670D20, Title Update 2),
// called as the receive path calls it: a destination of 1264 bytes, a guest word that holds its
// capacity and comes back with what was written, the source and the source's length, and 1.
// The input is the source, whole and exactly as long as the length says.
#include "harness.h"
#include "memory.h"

#include <cstdlib>

#include <cstdio>

PPC_EXTERN_FUNC(sub_82670D20);

namespace
{
    constexpr uint32_t kCapacity = 1264;
}

extern "C" int LLVMFuzzerInitialize(int*, char***)
{
    fuzz::setUp();
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    // Up to 1209 bytes: what the receive path hands it from a datagram of the game's own framing
    // (a length field of up to 1210, less the marker byte)
    if (size > 1209) return -1;
    PPCContext& ctx = fuzz::reset();
    const uint32_t src = fuzz::guardedBuffer(0, size);
    const uint32_t dst = fuzz::guardedBuffer(1, kCapacity);
    const uint32_t length = fuzz::guardedBuffer(2, 8);
    fuzz::put(src, data, size);
    fuzz::put32(length, kCapacity);
    ctx.r3.u64 = dst;
    ctx.r4.u64 = length;
    ctx.r5.u64 = src;
    ctx.r6.u64 = size;
    ctx.r7.u64 = 1;
    if (!fuzz::call(sub_82670D20, ctx))
    {
        if (std::getenv("BB_FUZZ_VERBOSE"))
            std::fprintf(stderr, "unpack: %zu bytes in, the game stopped itself\n", size);
        return 0;
    }
    const uint32_t written = fuzz::get32(length);
    if (written > kCapacity)
        fuzz::finding("unpack says it wrote %u bytes into %u", written, kCapacity);
    if (std::getenv("BB_FUZZ_VERBOSE"))
        std::fprintf(stderr, "unpack: %zu bytes in, returned %d, %u out\n", size, ctx.r3.s32, written);
    return 0;
}
