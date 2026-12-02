// #214: does the harness catch what it says it catches? Each case runs in a child process, with
// the game's own code doing the touching (its memcpy, its zlib and zlib's allocator), and must end
// the way it says: by a fault, or not. A harness that misses these would report nothing found.
#include "harness.h"
#include "memory.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include <csignal>

#include <sys/wait.h>
#include <unistd.h>

PPC_EXTERN_FUNC(sub_8240CA88); // the game's memcpy(dst, src, n)
PPC_EXTERN_FUNC(sub_82651628); // zcalloc(opaque, items, size), the harness's (harness.cpp)
PPC_EXTERN_FUNC(sub_82651690); // zcfree(opaque, block)
PPC_EXTERN_FUNC(sub_82670D20); // the comms layer's unpack
PPC_EXTERN_FUNC(sub_8264E6D8); // the game's alloc(size, ...), the harness's (game_heap.cpp)
PPC_EXTERN_FUNC(sub_8264E730); // the game's free(block)
PPC_EXTERN_FUNC(sub_8264E7D8); // the game's new(size)
PPC_EXTERN_FUNC(sub_8264E680); // the game's delete(block)

namespace
{
    // A zlib stream of 300 bytes of 'B' (Python: zlib.compress(b'B' * 300))
    const uint8_t kPacked[] = { 0x78, 0x9C, 0x73, 0x72, 0x1A, 0x05, 0xC4, 0x02, 0x00, 0x7C, 0x0B, 0x4D, 0x59 };

    // All in the run the caller started with fuzz::reset(): a reset takes back the run's heap blocks
    void copy(PPCContext& ctx, uint32_t dst, uint32_t src, uint32_t n)
    {
        ctx.r3.u64 = dst;
        ctx.r4.u64 = src;
        ctx.r5.u64 = n;
        fuzz::call(sub_8240CA88, ctx);
    }

    uint32_t heapBlock(PPCContext& ctx, uint32_t size)
    {
        ctx.r4.u64 = 1;
        ctx.r5.u64 = size;
        sub_82651628(ctx, mem::base);
        return ctx.r3.u32;
    }

    void heapFree(PPCContext& ctx, uint32_t block)
    {
        ctx.r4.u64 = block;
        sub_82651690(ctx, mem::base);
    }

    // unpack(dst, &dstLen, src, n, 1) as the receive path calls it; the bytes it wrote
    bool unpack(const uint8_t* data, size_t n, std::vector<uint8_t>& out)
    {
        PPCContext& ctx = fuzz::reset();
        const uint32_t src = fuzz::guardedBuffer(0, n), dst = fuzz::guardedBuffer(1, 1264), len = fuzz::guardedBuffer(2, 8);
        fuzz::put(src, data, n);
        fuzz::put32(len, 1264);
        ctx.r3.u64 = dst;
        ctx.r4.u64 = len;
        ctx.r5.u64 = src;
        ctx.r6.u64 = n;
        ctx.r7.u64 = 1;
        if (!fuzz::call(sub_82670D20, ctx))
            return false;
        const uint32_t written = std::min<uint32_t>(fuzz::get32(len), 1264);
        out.assign(mem::host(dst), mem::host(dst) + written);
        return true;
    }

    struct Case { const char* name; bool faults; std::function<void()> run; };

    int failures = 0;

    void check(const Case& c)
    {
        std::fflush(nullptr);
        const pid_t pid = fork();
        if (pid == 0)
        {
            c.run();
            std::fflush(nullptr);
            _exit(0);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        const bool faulted = WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGABRT); // a fault, or a finding (abort)
        const bool clean = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        const bool ok = c.faults ? faulted : clean;
        if (!ok) failures++;
        std::printf("%s %s (%s)\n", ok ? "ok  " : "FAIL", c.name,
                    faulted ? "faulted" : clean ? "returned" : WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : ("exit " + std::to_string(WEXITSTATUS(status))).c_str());
    }
}

int main()
{
    // The sanitizer runtime reports a fault and exits 1; here a child must die of the signal itself,
    // so that what ended it is plain. (Under libFuzzer the report is what is wanted.)
    signal(SIGSEGV, SIG_DFL);
    fuzz::setUp();
    const std::vector<Case> cases = {
        { "the game's memcpy reads a guarded buffer whole", false, [] {
              const uint32_t b = fuzz::guardedBuffer(0, 100), d = fuzz::guardedBuffer(1, 100);
              copy(fuzz::reset(), d, b, 100);
          } },
        { "the game's memcpy reads one byte past a guarded buffer", true, [] {
              const uint32_t b = fuzz::guardedBuffer(0, 100), d = fuzz::guardedBuffer(1, 200);
              copy(fuzz::reset(), d, b, 101);
          } },
        { "the game's memcpy writes one byte past a guarded buffer", true, [] {
              const uint32_t s = fuzz::guardedBuffer(0, 200), d = fuzz::guardedBuffer(1, 100);
              copy(fuzz::reset(), d, s, 101);
          } },
        { "the game's memcpy reads one byte before a guarded buffer's page", true, [] {
              const uint32_t b = fuzz::guardedBuffer(0, 0x1000), d = fuzz::guardedBuffer(1, 0x2000);
              copy(fuzz::reset(), d, b - 1, 2);
          } },
        { "a write inside a heap block", false, [] {
              const uint32_t s = fuzz::guardedBuffer(0, 64);
              PPCContext& ctx = fuzz::reset();
              copy(ctx, heapBlock(ctx, 64), s, 64);
          } },
        { "a write one byte past a heap block", true, [] {
              const uint32_t s = fuzz::guardedBuffer(0, 65);
              PPCContext& ctx = fuzz::reset();
              copy(ctx, heapBlock(ctx, 64), s, 65);
          } },
        { "a write to a freed heap block", true, [] {
              const uint32_t s = fuzz::guardedBuffer(0, 8);
              PPCContext& ctx = fuzz::reset();
              const uint32_t h = heapBlock(ctx, 64);
              heapFree(ctx, h);
              copy(ctx, h, s, 8);
          } },
        { "a heap block freed twice is a finding", true, [] {
              PPCContext& ctx = fuzz::reset();
              const uint32_t h = heapBlock(ctx, 64);
              heapFree(ctx, h);
              heapFree(ctx, h);
          } },
        { "the game's new and delete, and its alloc and free, give and take back a block", false, [] {
              const uint32_t s = fuzz::guardedBuffer(0, 224);
              PPCContext& ctx = fuzz::reset();
              ctx.r3.u64 = 224;
              sub_8264E7D8(ctx, mem::base);
              const uint32_t a = ctx.r3.u32;
              ctx.r3.u64 = 20;
              sub_8264E6D8(ctx, mem::base);
              const uint32_t b = ctx.r3.u32;
              if (!a || !b || (a & 15) || (b & 15)) _exit(3); // 16-byte aligned, as the game asks
              copy(ctx, a, s, 224);
              copy(ctx, b, s, 20);
              ctx.r3.u64 = a;
              sub_8264E680(ctx, mem::base);
              ctx.r3.u64 = b;
              sub_8264E730(ctx, mem::base);
          } },
        { "a write past a heap block into its alignment's few bytes is found when it is freed", true, [] {
              const uint32_t s = fuzz::guardedBuffer(0, 21);
              PPCContext& ctx = fuzz::reset();
              ctx.r3.u64 = 20;
              sub_8264E6D8(ctx, mem::base);
              const uint32_t b = ctx.r3.u32;
              copy(ctx, b, s, 21); // one byte past: inside the 16-byte rounding, before the guard page
              ctx.r3.u64 = b;
              sub_8264E730(ctx, mem::base);
          } },
        { "... and at the next reset when it is never freed", true, [] {
              const uint32_t s = fuzz::guardedBuffer(0, 21);
              PPCContext& ctx = fuzz::reset();
              ctx.r3.u64 = 20;
              sub_8264E6D8(ctx, mem::base);
              copy(ctx, ctx.r3.u32, s, 21);
              fuzz::reset();
          } },
        { "a packed stream unpacks to what was packed", false, [] {
              std::vector<uint8_t> out;
              if (!unpack(kPacked, sizeof kPacked, out) || out != std::vector<uint8_t>(300, 'B'))
                  _exit(3);
          } },
        { "the same input twice gives the same output (the reset holds)", false, [] {
              std::vector<uint8_t> a, b;
              const uint8_t junk[] = { 0x78, 0x9C, 0xFF, 0xFF, 0x00 };
              unpack(junk, sizeof junk, a); // a run that fails part way, to leave a mess
              unpack(kPacked, sizeof kPacked, a);
              unpack(kPacked, sizeof kPacked, b);
              if (a != b || a.size() != 300) _exit(3);
          } },
        { "input the game won't take comes back as its stop, not a fault", false, [] {
              std::vector<uint8_t> out;
              const uint8_t junk[] = { 'h', 'e', 'l', 'l', 'o' };
              if (unpack(junk, sizeof junk, out)) _exit(3);
          } },
    };
    for (const Case& c : cases)
        check(c);
    std::printf("%zu checks, %d failures\n", cases.size(), failures);
    return failures ? 1 : 0;
}
