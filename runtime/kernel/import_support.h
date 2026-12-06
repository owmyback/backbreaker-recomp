#pragma once
// Glue between recompiled code and the runtime's kernel implementations.
#include <ppc_config.h>
#include <ppc_context.h>

// This header is one of the runtime kit's (CMakeLists.txt installs it with memory.h and
// ppc_hooks.h): the installer compiles the import glue against it on the player's machine, with
// nothing else of runtime/ there. It may include only those two and the standard library;
// tests/kit_headers.sh checks that.
#include "../memory.h"

struct ImportFunction { uint32_t thunk; const char* name; };
struct ImportVariable { uint32_t slot; const char* name; };
struct ImportFunctionPointer { uint32_t slot; uint32_t thunk; const char* name; };

extern const ImportFunction g_importFunctions[];
extern const ImportVariable g_importVariables[];
extern const ImportFunctionPointer g_importFunctionPointers[];

// Called by every import that has no real implementation yet: logs, returns 0.
void UnimplementedImport(const char* name, PPCContext& ctx);
// Records an implemented import call in the trace ring (for crash reports).
void TraceImport(const char* name, PPCContext& ctx);

// Weak default for every import; a GUEST_IMPORT definition elsewhere replaces it.
#define PPC_WEAK_IMPORT(name) \
    __attribute__((weak)) PPC_FUNC(__imp__##name) { UnimplementedImport(#name, ctx); }

// How many of the runtime's imports the calling thread is in (kernel/trace.cpp). A guest call
// that is ended early (online/peer_guards.cpp) is never ended from inside one: an import may hold
// a lock of the host's.
extern thread_local int g_importDepth;
struct ImportDepth
{
    ImportDepth() { g_importDepth++; }
    ~ImportDepth() { g_importDepth--; }
    ImportDepth(const ImportDepth&) = delete;
    ImportDepth& operator=(const ImportDepth&) = delete;
};

// Define a real implementation: GUEST_IMPORT(KeTlsAlloc) { ... ctx.r3.u64 = ...; }
#define GUEST_IMPORT(name) \
    static void impl_##name(PPCContext& ctx, uint8_t* base); \
    PPC_FUNC(__imp__##name) { TraceImport(#name, ctx); ImportDepth depth; impl_##name(ctx, base); } \
    static void impl_##name(PPCContext& ctx, [[maybe_unused]] uint8_t* base)

// Arguments past the 8th live in the caller's parameter save area (8-byte slots, low word).
// index is 0-based: stackArg(ctx, 8) is the 9th argument.
inline uint32_t stackArg(PPCContext& ctx, int index) { return mem::read32(ctx.r1.u32 + 0x54 + (index - 8) * 8); }

// An import was given a buffer that is not inside guest memory (mem::span said no, #113): the one
// log line for it. The import then fails with a status of its own choosing and touches nothing.
inline void badGuestBuffer(const char* import, uint32_t guest, uint64_t len) { mem::reportBadSpan(import, guest, len); }

// Xbox NTSTATUS values
constexpr uint32_t STATUS_SUCCESS = 0x00000000;
constexpr uint32_t STATUS_ACCESS_VIOLATION = 0xC0000005;
constexpr uint32_t STATUS_UNSUCCESSFUL = 0xC0000001;
constexpr uint32_t STATUS_NOT_IMPLEMENTED = 0xC0000002;
constexpr uint32_t STATUS_NO_MEMORY = 0xC0000017;
constexpr uint32_t STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034;
