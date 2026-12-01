#pragma once
// The table indirect calls go through: one slot for every instruction of the game's code, holding
// the host function recompiled from the guest function that starts there (GuestFunctionTable,
// declared in ppc_hooks.h, which also has the checked call that reads it).
//
// XenonRecomp's own table (PPC_LOOKUP_FUNC) sits inside guest memory, after the image, readable and
// writable like the rest of the window: a guest store there changed where the next indirect call
// went on the host, and a guest load read a host code address. This one is host memory outside the
// 4 GB window, where no guest load or store can reach, and it is read-only once it is built (#111).
#include <ppc_config.h>
#include <ppc_context.h>

#include <cstddef>

namespace function_table
{
    // Slots the table has: the code's instructions
    constexpr size_t kSlots = PPC_CODE_SIZE / 4;

    // Every slot gets `missing`, then each mapping's slot its function, up to the entry with a null
    // host. Returns how many mappings there were. A mapping outside the code or not at an
    // instruction's address is fatal: a checked call could never reach it.
    size_t build(const PPCFuncMapping* mappings, PPCFunc* missing);

    // Makes the table read-only: a later write to it, from anywhere in the process, faults. False
    // if the system refused.
    bool protect();

    // The host memory the table takes up, whole pages: [begin, end)
    const void* begin();
    const void* end();
}
