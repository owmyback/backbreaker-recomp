#pragma once
// Force-included into every recompiled file (see CMakeLists.txt) before ppc_context.h, where it
// replaces two of that header's defaults. Runtime code that calls a guest address includes it too,
// after ppc_context.h, for PPC_CALL_INDIRECT_CHECKED alone.
#include <cstdint>

// An indirect call (bctr/bctrl) finds its host function in a table with one slot for every
// instruction of the game's code. ppc_context.h's own way has two holes:
// - Its PPC_CALL_INDIRECT_FUNC takes the slot from the target with no check, so a target that isn't
//   in the code makes the host call whatever 8 bytes sit at that offset: for some values that is the
//   guest heap, for others memory outside the 4 GB window, and a target that isn't a multiple of 4
//   reads across two slots. A function pointer or vtable changed in guest memory would be enough to
//   send the host anywhere (#210). So the target is checked first: inside the code and a multiple
//   of 4, or the call goes to GuestBadIndirectCall, which reports it and ends the game.
// - Its table (PPC_LOOKUP_FUNC) is in guest memory, where guest code can write it and read host
//   addresses from it (#111). The table used here, GuestFunctionTable, is host memory outside the
//   guest's window, read-only once built (function_table.h).
// Every slot a checked call can reach holds a recompiled function, an import or missingFunction.
struct PPCContext;
[[noreturn]] void GuestBadIndirectCall(PPCContext& ctx, uint8_t* base, uint32_t target);
extern void (*GuestFunctionTable[])(PPCContext&, uint8_t*);

// PPC_CODE_BASE and PPC_CODE_SIZE (ppc_config.h) are 64-bit, so a target below the code wraps to a
// huge number and fails the same comparison
#define PPC_INDIRECT_TARGET_OK(x) \
    (uint64_t(uint32_t(x)) - PPC_CODE_BASE < PPC_CODE_SIZE && (uint32_t(x) & 3) == 0)

// The slot of a target that passed the check
#define PPC_INDIRECT_SLOT(x) GuestFunctionTable[(uint32_t(x) - uint32_t(PPC_CODE_BASE)) >> 2]

// The target is read once: what is checked is what is called, also when `x` is a variable another
// thread can change
#define PPC_CALL_INDIRECT_CHECKED(ctx, base, x) \
    do \
    { \
        const uint32_t ppcTarget_ = uint32_t(x); \
        if (__builtin_expect(PPC_INDIRECT_TARGET_OK(ppcTarget_), 1)) \
            (PPC_INDIRECT_SLOT(ppcTarget_))(ctx, base); \
        else \
            GuestBadIndirectCall(ctx, base, ppcTarget_); \
    } while (0)

#ifndef PPC_CONTEXT_H_INCLUDED // a recompiled file: these stand in for ppc_context.h's defaults

// XenonRecomp emits PPC_MM_STORE_* for stores followed by `eieio`, i.e. MMIO writes.
void GuestMmioStore32(uint8_t* base, uint32_t address, uint32_t value);

#define PPC_MM_STORE_U32(x, y) GuestMmioStore32(base, uint32_t(x), uint32_t(y))

#define PPC_CALL_INDIRECT_FUNC(x) PPC_CALL_INDIRECT_CHECKED(ctx, base, x)

#endif
