// Tests what an indirect call goes through (runtime/ppc_hooks.h, runtime/function_table.cpp):
// - the check in front of it (#210): a target that isn't an instruction of the game's code must end
//   in GuestBadIndirectCall with nothing looked up for it, and a target in the code must reach the
//   function in its slot;
// - the table itself (#111): host memory outside the guest's 4 GB window, so nothing the guest
//   writes changes a call, and read-only once built, so a write to it faults.
//
// Built against the runtime's own copies of the two executables' layouts, so the addresses are the
// real ones, and with ppc_hooks.h force-included ahead of ppc_context.h as the recompiled files are.
// No game files. For each of runtime/sdk (the disc) and runtime/sdk/tu2 (Title Update 2):
//
//   X=third_party/XenonRecomp
//   clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -Wextra -I runtime/sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde \
//       -include runtime/ppc_hooks.h tests/indirect_call_test.cpp runtime/function_table.cpp -o build/indirect_call_test && build/indirect_call_test

#include "function_table.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0, checks = 0;
static void ok(bool good, const std::string& what)
{
    checks++;
    if (!good) failures++, std::printf("FAIL %s\n", what.c_str());
}

// The runtime's reports the target and ends the game; here it is thrown back to the test
struct BadCall { uint32_t target; };
void GuestBadIndirectCall(PPCContext&, uint8_t*, uint32_t target) { throw BadCall{ target }; }
void GuestMmioStore32(uint8_t*, uint32_t, uint32_t) {}

// 1: a mapped function, 2: the function every other slot holds, 3: what a lookup in guest memory
// would have called
static int g_called = 0;
static PPC_FUNC(goodFunction) { (void)ctx, (void)base; g_called = 1; }
static PPC_FUNC(missingFunction) { (void)ctx, (void)base; g_called = 2; }
static PPC_FUNC(poison) { (void)ctx, (void)base; g_called = 3; }

// What a bctrl is recompiled to
static void callThroughCtr(PPCContext& ctx, uint8_t* base, uint32_t target)
{
    ctx.ctr.u64 = target;
    PPC_CALL_INDIRECT_FUNC(ctx.ctr.u32);
}

enum class Result { Called, Missing, Refused, Poison };
static Result tryCall(PPCContext& ctx, uint8_t* base, uint32_t target)
{
    g_called = 0;
    try
    {
        callThroughCtr(ctx, base, target);
    }
    catch (const BadCall& b)
    {
        ok(b.target == target, "the report names the target");
        return g_called == 0 ? Result::Refused : Result::Poison;
    }
    return g_called == 1 ? Result::Called : g_called == 2 ? Result::Missing : Result::Poison;
}

// Runs `f` in a child process and returns the signal that ended it (0 if it exited by itself)
template <typename F> static int signalOf(F f)
{
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0)
    {
        std::fclose(stderr); // a fatal error's line is expected here
        f();
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

int main()
{
    // The 4 GB guest window with nothing mapped around it that the test knows of: a lookup outside
    // it would be a crash, which fails the test as well
    void* p = mmap(nullptr, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { std::printf("cannot reserve 4 GB\n"); return 1; }
    uint8_t* base = (uint8_t*)p;
    PPCContext ctx{};

    const uint32_t codeBase = uint32_t(PPC_CODE_BASE), codeEnd = uint32_t(PPC_CODE_BASE + PPC_CODE_SIZE);
    const uint32_t oldTable = uint32_t(PPC_IMAGE_BASE + PPC_IMAGE_SIZE); // where XenonRecomp's table would be, in guest memory

    // A mapping that isn't an instruction of the code is refused before anything is written for it
    {
        const PPCFuncMapping below[] = { { codeBase - 4, goodFunction }, { 0, nullptr } };
        const PPCFuncMapping after[] = { { codeEnd, goodFunction }, { 0, nullptr } };
        const PPCFuncMapping odd[] = { { codeBase + 2, goodFunction }, { 0, nullptr } };
        const PPCFuncMapping wide[] = { { 0x100000000ull + codeBase, goodFunction }, { 0, nullptr } };
        ok(signalOf([&] { function_table::build(below, missingFunction); }) == SIGABRT, "a mapping below the code is fatal");
        ok(signalOf([&] { function_table::build(after, missingFunction); }) == SIGABRT, "a mapping after the code is fatal");
        ok(signalOf([&] { function_table::build(odd, missingFunction); }) == SIGABRT, "a mapping between two instructions is fatal");
        ok(signalOf([&] { function_table::build(wide, missingFunction); }) == SIGABRT, "a mapping past 32 bits is fatal");
    }

    // The table as the runtime builds it, with a function at the first, a middle and the last
    // instruction
    const uint32_t good[] = { codeBase, codeBase + 0x1000, codeEnd - 4 };
    const PPCFuncMapping mappings[] = { { good[0], goodFunction }, { good[1], goodFunction }, { good[2], goodFunction }, { 0, nullptr } };
    ok(function_table::build(mappings, missingFunction) == 3, "build counts the mappings");

    // It is not guest memory: no address of the window is inside it
    const uint8_t* tableBegin = (const uint8_t*)function_table::begin();
    const uint8_t* tableEnd = (const uint8_t*)function_table::end();
    ok(size_t(tableEnd - tableBegin) >= function_table::kSlots * sizeof(PPCFunc*), "the table has a slot for every instruction");
    ok((uintptr_t(tableBegin) & 0xFFF) == 0 && (uintptr_t(tableEnd) & 0xFFF) == 0, "the table is whole pages");
    ok(tableEnd <= base || tableBegin >= base + 0x100000000ull, "the table is outside the guest's window");

    for (uint32_t a : good)
        ok(tryCall(ctx, base, a) == Result::Called, "a target in the code is called");
    ok(tryCall(ctx, base, codeBase + 4) == Result::Missing, "an instruction no function starts at gets the missing-function report");
    ok(tryCall(ctx, base, codeEnd - 8) == Result::Missing, "the same near the end of the code");

    // Where XenonRecomp's lookup would read a target's slot from guest memory, as PPC_LOOKUP_FUNC
    // computes it (wrapping)
    auto oldSlot = [&](uint32_t target) { return PPC_IMAGE_BASE + PPC_IMAGE_SIZE + (uint64_t(target) - PPC_CODE_BASE) * 2; };

    // Guest memory holds nothing a call depends on: fill the whole range the old table took with
    // pointers to `poison`, as a guest that can write anywhere might, and the same calls land where
    // they did
    for (uint64_t a = codeBase; a < codeEnd; a += 4)
    {
        PPCFunc* f = poison;
        std::memcpy(base + oldSlot(uint32_t(a)), &f, sizeof f);
    }
    for (uint32_t a : good)
        ok(tryCall(ctx, base, a) == Result::Called, "a target in the code is called, whatever guest memory holds");
    ok(tryCall(ctx, base, codeBase + 4) == Result::Missing, "the missing-function report, whatever guest memory holds");

    // Outside the code. A pointer to `poison` waits where the unchecked lookup would have read it.
    auto refuse = [&](uint32_t target, const char* what) {
        const uint64_t slot = oldSlot(target);
        if (slot + sizeof(PPCFunc*) <= 0x100000000ull)
        {
            PPCFunc* f = poison;
            std::memcpy(base + slot, &f, sizeof f);
        }
        ok(tryCall(ctx, base, target) == Result::Refused, what);
    };
    // The old slot for a target is at guest 2 * target - (2 * code base - old table); targets whose
    // slot would be in the guest heap (0x40000000-0x7F000000) are the ones an attacker wants
    const uint64_t bias = 2 * PPC_CODE_BASE - oldTable;
    const uint32_t heapLow = uint32_t((0x40000000ull + bias) / 2), heapHigh = uint32_t((0x7F000000ull + bias) / 2) - 4;
    ok(heapLow < codeBase && heapHigh < codeBase, "the heap's targets are below the code");
    refuse(heapLow, "a target whose old slot is the start of the guest heap");
    refuse(heapLow + 0x123454, "a target whose old slot is inside the guest heap");
    refuse(heapHigh, "a target whose old slot is the end of the guest heap");
    refuse(codeBase - 4, "the instruction before the code");
    refuse(codeEnd, "the instruction after the code");
    refuse(codeEnd + 0x10000, "a target past the code");
    refuse(uint32_t(PPC_IMAGE_BASE), "the image's first address");
    refuse(oldTable, "the old table's own address");

    // Old slots outside the 4 GB window, below it and above it
    refuse(0, "target 0");
    refuse(0x00010000, "a low target");
    refuse(0x40000000, "a heap address as the target");
    refuse(0xC0A40000, "a high target");
    refuse(0xFFFFFFFC, "the last aligned target");
    refuse(0xFFFFFFFF, "target 0xFFFFFFFF");

    // Not a multiple of 4
    for (uint32_t off : { 1u, 2u, 3u })
    {
        refuse(codeBase + off, "an unaligned target at the start of the code");
        refuse(codeBase + 0x1000 + off, "an unaligned target beside a function");
        refuse(codeEnd - 4 + off, "an unaligned target at the end of the code");
    }

    // The same check for a guest address the runtime calls (a thread's start routine, a callback),
    // from a variable
    {
        uint32_t target = codeBase + 0x1000;
        g_called = 0;
        PPC_CALL_INDIRECT_CHECKED(ctx, base, target);
        ok(g_called == 1, "the runtime's checked call reaches a function");
        bool refused = false;
        target = heapLow;
        g_called = 0;
        try { PPC_CALL_INDIRECT_CHECKED(ctx, base, target); }
        catch (const BadCall&) { refused = true; }
        ok(refused && g_called == 0, "the runtime's checked call refuses a target outside the code");
    }

    // The argument is evaluated once: what was checked is what is called
    {
        int reads = 0;
        auto next = [&] { reads++; return codeBase; };
        g_called = 0;
        PPC_CALL_INDIRECT_CHECKED(ctx, base, next());
        ok(reads == 1 && g_called == 1, "the target is read once");
    }

    // Before it is protected the table can be written (the child's write succeeds); afterwards a
    // write to its first, a middle or its last slot faults, and calls work as before
    ok(signalOf([] { PPC_INDIRECT_SLOT(PPC_CODE_BASE) = poison; }) == 0, "the table is writable while it is built");
    ok(function_table::protect(), "protect succeeds");
    ok(signalOf([] { PPC_INDIRECT_SLOT(PPC_CODE_BASE) = poison; }) == SIGSEGV, "a write to the first slot faults");
    ok(signalOf([] { PPC_INDIRECT_SLOT(PPC_CODE_BASE + 0x1000) = poison; }) == SIGSEGV, "a write to a middle slot faults");
    ok(signalOf([] { PPC_INDIRECT_SLOT(PPC_CODE_BASE + PPC_CODE_SIZE - 4) = poison; }) == SIGSEGV, "a write to the last slot faults");
    ok(signalOf([&] { *((volatile uint8_t*)tableEnd - 1) = 1; }) == SIGSEGV, "a write to the table's last byte faults");
    for (uint32_t a : good)
        ok(tryCall(ctx, base, a) == Result::Called, "a target in the code is called after the table is protected");
    ok(tryCall(ctx, base, codeBase + 4) == Result::Missing, "the missing-function report after the table is protected");

    std::printf("%d checks, %d failed (code %08X-%08X, %zu slots)\n", checks, failures, codeBase, codeEnd, function_table::kSlots);
    return failures ? 1 : 0;
}
