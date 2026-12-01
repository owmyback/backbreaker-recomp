// Tests the check in front of every indirect call (runtime/ppc_hooks.h, #210): a target that isn't
// an instruction of the game's code must end in GuestBadIndirectCall without the table being read
// for it, and a target in the code must reach the function in its slot.
//
// Built against the runtime's own copies of the two executables' layouts, so the addresses are the
// real ones, and with ppc_hooks.h force-included ahead of ppc_context.h as the recompiled files are.
// No game files. For each of runtime/sdk (the disc) and runtime/sdk/tu2 (Title Update 2):
//
//   X=third_party/XenonRecomp
//   clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -Wextra -I runtime/sdk -I $X/XenonUtils -I $X/thirdparty/simde \
//       -include runtime/ppc_hooks.h tests/indirect_call_test.cpp -o build/indirect_call_test && build/indirect_call_test

#include <ppc_config.h>
#include <ppc_context.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/mman.h>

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

static int g_called = 0;  // 1: the function in the slot, 2: what an unchecked lookup would have called
static PPC_FUNC(goodFunction) { (void)ctx, (void)base; g_called = 1; }
static PPC_FUNC(poison) { (void)ctx, (void)base; g_called = 2; }

// What a bctrl is recompiled to
static void callThroughCtr(PPCContext& ctx, uint8_t* base, uint32_t target)
{
    ctx.ctr.u64 = target;
    PPC_CALL_INDIRECT_FUNC(ctx.ctr.u32);
}

enum class Result { Called, Refused, Poison };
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
    return g_called == 1 ? Result::Called : Result::Poison;
}

int main()
{
    // The 4 GB guest window with nothing mapped around it that the test knows of: an unchecked
    // lookup outside it is a crash, which fails the test as well
    void* p = mmap(nullptr, 0x100000000ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { std::printf("cannot reserve 4 GB\n"); return 1; }
    uint8_t* base = (uint8_t*)p;
    PPCContext ctx{};

    const uint32_t codeBase = uint32_t(PPC_CODE_BASE), codeEnd = uint32_t(PPC_CODE_BASE + PPC_CODE_SIZE);
    const uint32_t tableStart = uint32_t(PPC_IMAGE_BASE + PPC_IMAGE_SIZE);

    // The table as buildFunctionTable leaves it, with one function at the first, a middle and the
    // last instruction
    for (uint64_t a = codeBase; a < codeEnd; a += 4)
        PPC_LOOKUP_FUNC(base, a) = poison;
    const uint32_t good[] = { codeBase, codeBase + 0x1000, codeEnd - 4 };
    for (uint32_t a : good)
        PPC_LOOKUP_FUNC(base, a) = goodFunction;

    for (uint32_t a : good)
        ok(tryCall(ctx, base, a) == Result::Called, "a target in the code is called");

    // Outside the code. Where the unchecked lookup would have read from guest memory, a pointer to
    // `poison` waits there: it must not be called.
    auto refuse = [&](uint32_t target, const char* what) {
        const uint64_t slot = PPC_IMAGE_BASE + PPC_IMAGE_SIZE + (uint64_t(target) - PPC_CODE_BASE) * 2; // as PPC_LOOKUP_FUNC, wrapping
        const bool inWindow = slot + sizeof(PPCFunc*) <= 0x100000000ull;
        uint8_t before[sizeof(PPCFunc*)];
        if (inWindow)
        {
            PPCFunc* f = poison;
            std::memcpy(before, base + slot, sizeof before);
            std::memcpy(base + slot, &f, sizeof f);
        }
        ok(tryCall(ctx, base, target) == Result::Refused, what);
        if (inWindow) // an unaligned target's slot lies across two real ones: put them back
            std::memcpy(base + slot, before, sizeof before);
    };
    // The lookup's slot for a target is at guest 2 * target - (2 * code base - table start); targets
    // whose slot would be in the guest heap (0x40000000-0x7F000000) are the ones an attacker wants
    const uint64_t bias = 2 * PPC_CODE_BASE - tableStart;
    const uint32_t heapLow = uint32_t((0x40000000ull + bias) / 2), heapHigh = uint32_t((0x7F000000ull + bias) / 2) - 4;
    ok(heapLow < codeBase && heapHigh < codeBase, "the heap's targets are below the code");
    refuse(heapLow, "a target whose slot is the start of the guest heap");
    refuse(heapLow + 0x123454, "a target whose slot is inside the guest heap");
    refuse(heapHigh, "a target whose slot is the end of the guest heap");
    refuse(codeBase - 4, "the instruction before the code");
    refuse(codeEnd, "the instruction after the code");
    refuse(codeEnd + 0x10000, "a target past the code");
    refuse(uint32_t(PPC_IMAGE_BASE), "the image's first address");
    refuse(tableStart, "the table's own address");

    // Slots outside the 4 GB window, below it and above it: reading one would fault
    refuse(0, "target 0");
    refuse(0x00010000, "a low target (slot below the window)");
    refuse(0x40000000, "a heap address as the target (slot below the window)");
    refuse(0xC0A40000, "a high target (slot above the window)");
    refuse(0xFFFFFFFC, "the last aligned target (slot above the window)");
    refuse(0xFFFFFFFF, "target 0xFFFFFFFF");

    // Not a multiple of 4: the slot would straddle two functions' pointers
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

    std::printf("%d checks, %d failed (code %08X-%08X, table at %08X)\n", checks, failures, codeBase, codeEnd, tableStart);
    return failures ? 1 : 0;
}
