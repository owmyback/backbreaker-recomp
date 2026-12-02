// The harness's heap in place of the game's (harness.h, heapAlloc). The recompiled functions are
// weak definitions, so these replace them in every fuzz target linked with this file, the way the
// runtime's hooks replace others in the game. Title Update 2's addresses. In a capture of a running
// game (setUpFromCapture) the blocks a run makes still come from the harness's heap, and a block
// the game made before the capture goes back to the game's own free.
#include "harness.h"

#include <cstdio>
#include <cstdlib>

namespace
{
    // BB_FUZZ_HEAP=1: each allocation and free, with who asked (for finding which block a fault is in)
    bool trace()
    {
        static const bool on = std::getenv("BB_FUZZ_HEAP") != nullptr;
        return on;
    }

    uint32_t give(uint64_t size, const PPCContext& ctx, const char* what)
    {
        const uint32_t block = fuzz::heapAlloc(size);
        if (trace())
            std::fprintf(stderr, "heap: %s %llu bytes at %08X (lr %08X)\n", what, (unsigned long long)size, block, uint32_t(ctx.lr));
        return block;
    }

    void take(uint32_t block, PPCContext& ctx, uint8_t* base, const char* what, PPCFunc* gameOwn)
    {
        if (trace())
            std::fprintf(stderr, "heap: %s %08X (lr %08X)\n", what, block, uint32_t(ctx.lr));
        if (block && fuzz::captureMode() && !fuzz::isHarnessBlock(block))
            gameOwn(ctx, base);
        else
            fuzz::heapFree(block);
    }
}

extern "C" PPC_FUNC(__imp__sub_8264E730);
extern "C" PPC_FUNC(__imp__sub_8264E680);
extern "C" PPC_FUNC(__imp__sub_82651690);

// The game's allocation entry points: alloc(size, file, function, ?, line), free(block),
// new(size) and delete(block), over its memory manager. The game asks for 16-byte alignment and
// takes a size of 0 as 1.
PPC_FUNC(sub_8264E6D8)
{
    (void)base;
    ctx.r3.u64 = give(ctx.r3.u32 ? ctx.r3.u32 : 1, ctx, "alloc");
}

PPC_FUNC(sub_8264E730)
{
    take(ctx.r3.u32, ctx, base, "free", __imp__sub_8264E730);
}

PPC_FUNC(sub_8264E7D8)
{
    (void)base;
    ctx.r3.u64 = give(ctx.r3.u32 ? ctx.r3.u32 : 1, ctx, "new");
}

PPC_FUNC(sub_8264E680)
{
    take(ctx.r3.u32, ctx, base, "delete", __imp__sub_8264E680);
}

// zlib's allocator and free in the game (NmgZlib::zcalloc and zcfree): zcalloc(opaque, items,
// size), zcfree(opaque, block)
PPC_FUNC(sub_82651628)
{
    (void)base;
    ctx.r3.u64 = give(uint64_t(ctx.r4.u32) * ctx.r5.u32, ctx, "zcalloc");
}

PPC_FUNC(sub_82651690)
{
    take(ctx.r4.u32, ctx, base, "zcfree", __imp__sub_82651690);
}
