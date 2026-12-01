#include "function_table.h"
#include "ppc_hooks.h"
#include "log.h"

#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace
{
    constexpr size_t kPage = 0x1000;
    // Whole pages of its own, so that protecting it protects nothing else
    constexpr size_t kBytes = (function_table::kSlots * sizeof(PPCFunc*) + kPage - 1) & ~(kPage - 1);
}

alignas(0x1000) PPCFunc* GuestFunctionTable[kBytes / sizeof(PPCFunc*)];

namespace function_table
{
    size_t build(const PPCFuncMapping* mappings, PPCFunc* missing)
    {
        for (size_t i = 0; i < kSlots; i++)
            GuestFunctionTable[i] = missing;
        size_t n = 0;
        for (const PPCFuncMapping* m = mappings; m->host; m++, n++)
        {
            if (m->guest > 0xFFFFFFFFull || !PPC_INDIRECT_TARGET_OK(m->guest))
                fatal("function mapping %08llX is not an instruction of the game's code (%08llX-%08llX)",
                      (unsigned long long)m->guest, PPC_CODE_BASE, PPC_CODE_BASE + PPC_CODE_SIZE);
            PPC_INDIRECT_SLOT(m->guest) = m->host;
        }
        return n;
    }

    bool protect()
    {
#ifdef _WIN32
        DWORD old = 0;
        return VirtualProtect(GuestFunctionTable, kBytes, PAGE_READONLY, &old) != 0;
#else
        return mprotect(GuestFunctionTable, kBytes, PROT_READ) == 0;
#endif
    }

    const void* begin() { return GuestFunctionTable; }
    const void* end() { return (const uint8_t*)GuestFunctionTable + kBytes; }
}
