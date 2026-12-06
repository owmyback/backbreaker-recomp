// Tests that host code never follows a guest buffer out of guest memory (#113): the helpers in
// runtime/memory.h (span, physicalSpan, copyIn, copyOut, fill, cstring) and the imports that take a
// pointer and a length from the game, in runtime/kernel/strings.cpp, files.cpp and xam_content.cpp.
// A buffer that begins in the null guard or ends past the 4 GB window has to fail cleanly: an
// error status, nothing read and nothing written. The page after the window is the guard of #212,
// so anything that ran past the end here would crash the test.
//
// Links the real imports on the real memory layout, with stand-ins for the few things around them.
// No game files:
//
//   X=third_party/XenonRecomp
//   clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -pthread -I runtime/sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde \
//       tests/guest_buffer_test.cpp runtime/kernel/objects.cpp runtime/kernel/files.cpp runtime/kernel/pack_overlay.cpp \
//       runtime/kernel/xam_content.cpp runtime/kernel/strings.cpp runtime/memory.cpp -o build/guest_buffer_test && build/guest_buffer_test

#include "kernel/kernel.h"
#include "kernel/objects.h"
#include "kernel/import_support.h"
#include "debug/thread_times.h"
#include "recomp_achievements.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

// ---- What the linked files need from the rest of the runtime ----
void TraceImport(const char*, PPCContext&) {}
thread_local int g_importDepth = 0; // GUEST_IMPORT counts the imports a thread is in (kernel/trace.cpp)
namespace kernel
{
    uint64_t systemTime() { return 0; }
    uint32_t completeOverlapped(uint32_t, uint32_t result, uint32_t) { return result; }
}
namespace debug::threadtimes
{
    Timer::Timer(Bucket, uint32_t) {}
    Timer::~Timer() {}
}
namespace recomp_achievements { void saveLoaded() {} }

PPC_FUNC(__imp__NtCreateFile);
PPC_FUNC(__imp__NtReadFile);
PPC_FUNC(__imp__NtReadFileScatter);
PPC_FUNC(__imp__NtWriteFile);
PPC_FUNC(__imp__NtQueryDirectoryFile);
PPC_FUNC(__imp__sprintf);
PPC_FUNC(__imp___vsnprintf);
PPC_FUNC(__imp__RtlInitAnsiString);
PPC_FUNC(__imp__RtlMultiByteToUnicodeN);
PPC_FUNC(__imp__RtlUnicodeToMultiByteN);
PPC_FUNC(__imp__XamContentCreateEx);
PPC_FUNC(__imp__XamContentSetThumbnail);
PPC_FUNC(__imp__XamContentGetDeviceData);

static int failures = 0, checks = 0;
static void ok(bool good, const std::string& what)
{
    checks++;
    if (!good) failures++, std::printf("FAIL %s\n", what.c_str());
}

constexpr uint32_t kSuccess = 0, kAccessViolation = 0xC0000005, kPathNotFound = 0xC000003A;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kTop = 0xFFFFF000; // the window's last page: ordinary memory, with the guard after it

static PPCContext ctx{};
static uint32_t g_scratch = 0;

static uint32_t callArgs(PPCFunc* f, std::initializer_list<uint32_t> args)
{
    PPCRegister* reg[] = { &ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
    for (PPCRegister* r : reg) r->u64 = 0;
    size_t i = 0;
    for (uint32_t a : args) reg[i++]->u64 = a;
    ctx.lr = 0;
    f(ctx, mem::base);
    return ctx.r3.u32;
}
static uint32_t guestText(const std::string& s)
{
    const uint32_t p = mem::kernelAlloc(s.size() + 1);
    std::memcpy(mem::host(p), s.c_str(), s.size() + 1);
    return p;
}
// ANSI_STRING { u16 Length; u16 MaximumLength; u32 Buffer } with these fields, in guest memory
static uint32_t ansi(uint16_t length, uint32_t buffer)
{
    const uint32_t str = mem::kernelAlloc(8);
    mem::write16(str, length);
    mem::write16(str + 2, length);
    mem::write32(str + 4, buffer);
    return str;
}
static uint32_t attributes(uint32_t ansiString)
{
    const uint32_t attr = mem::kernelAlloc(12);
    mem::write32(attr, 0);
    mem::write32(attr + 4, ansiString);
    mem::write32(attr + 8, 0);
    return attr;
}
static uint32_t open(uint32_t attr, bool write, uint32_t& handle)
{
    mem::write32(g_scratch, 0);
    const uint32_t status = callArgs(__imp__NtCreateFile, { g_scratch, write ? 0xC0000000u : 0x80000000u, attr, g_scratch + 0x10, 0, 0, 1, write ? 3u : 1u });
    handle = status == kSuccess ? mem::read32(g_scratch) : 0;
    return status;
}
static uint32_t openPath(const std::string& path, bool write, uint32_t& handle)
{
    return open(attributes(ansi(uint16_t(path.size()), guestText(path))), write, handle);
}
static uint32_t readFile(uint32_t handle, uint32_t buf, uint32_t len)
{
    mem::write64(g_scratch + 0x20, 0);
    mem::write32(g_scratch + 0x14, 0xDEAD);
    return callArgs(__imp__NtReadFile, { handle, 0, 0, 0, g_scratch + 0x10, buf, len, g_scratch + 0x20 });
}
static uint32_t writeFile(uint32_t handle, uint32_t buf, uint32_t len)
{
    mem::write64(g_scratch + 0x20, 0);
    return callArgs(__imp__NtWriteFile, { handle, 0, 0, 0, g_scratch + 0x10, buf, len, g_scratch + 0x20 });
}
static std::string hostText(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static bool allAre(uint32_t guest, uint32_t len, uint8_t value)
{
    for (uint32_t i = 0; i < len; i++)
        if (mem::read8(guest + i) != value) return false;
    return true;
}

int main()
{
    mem::init();
    ok(mem::guardedAfter(), "the guard after the window is there: an overrun in this test would crash it");
    g_scratch = mem::kernelAlloc(0x40);
    ctx.r1.u64 = mem::kernelAlloc(0x200);
    uint8_t* const base = mem::base;

    // ---- The helpers ----
    ok(mem::span(0x10000, 1) == base + 0x10000 && mem::span(0x40000000, 0x1000) == base + 0x40000000, "a buffer inside the window is a span");
    ok(mem::span(0xFFFFFFFF, 1) == base + 0xFFFFFFFFu && mem::span(kTop, 0x1000) == base + kTop, "one that ends exactly at the window's end is too");
    ok(mem::span(0x10000, 0xFFFF0000) == base + 0x10000, "and the largest one there is");
    ok(!mem::span(0xFFFFFFFF, 2) && !mem::span(kTop, 0x1001) && !mem::span(kTop, 0x2000) && !mem::span(0x80000000, 0x80000001), "one that ends past the window is not");
    ok(!mem::span(0xFFFFFF00, 0xFFFFFFFF) && !mem::span(0x10000, 0xFFFFFFFFFFFFull), "whatever the length, 64 bits of it");
    ok(!mem::span(0, 1) && !mem::span(0xFFFF, 1) && !mem::span(0x8000, 0x10000), "one that begins in the null guard is not");
    ok(mem::span(0, 0) && mem::span(0xFFFFFFFF, 0), "a length of 0 is always fine");

    ok(mem::physicalSpan(0, 1) == mem::physical(0) && mem::physicalSpan(0x1FFFFFFF, 1) == mem::physical(0x1FFFFFFF) &&
       mem::physicalSpan(0, mem::kPhysicalSize) == mem::physical(0), "physical memory is a span of itself");
    ok(!mem::physicalSpan(0x1FFFFFFF, 2) && !mem::physicalSpan(0x20000000, 1) && !mem::physicalSpan(0, mem::kPhysicalSize + 1) &&
       !mem::physicalSpan(0x10000000, 0xFFFFFFFFFFFFull), "and nothing past its 512 MB is");

    {
        const char text[] = "0123456789abcdef";
        ok(mem::copyIn(kTop + 0xFF0, text, 16) && std::memcmp(base + kTop + 0xFF0, text, 16) == 0, "copyIn writes the window's last 16 bytes");
        mem::fill(kTop + 0xFF0, 0x55, 16);
        ok(!mem::copyIn(kTop + 0xFF1, text, 16) && allAre(kTop + 0xFF0, 16, 0x55), "copyIn of 16 bytes one further writes nothing");
        char out[16];
        std::memset(out, 0x77, sizeof out);
        ok(!mem::copyOut(out, kTop + 0xFF1, 16) && out[0] == 0x77 && out[15] == 0x77, "copyOut past the window reads nothing");
        ok(mem::copyOut(out, kTop + 0xFF0, 16) && out[0] == 0x55, "copyOut of the last 16 bytes reads them");
        ok(!mem::fill(kTop + 0xFF0, 0, 17) && allAre(kTop + 0xFF0, 16, 0x55), "fill past the window fills nothing");
        ok(!mem::copyIn(0x100, text, 16) && !mem::fill(0, 0, 4), "nothing is written into the null guard");
    }

    // cstring: up to the zero, the cap or the window's end, whichever comes first
    {
        const uint32_t p = guestText("hello");
        ok(mem::cstring(p) == "hello" && mem::cstring(p, 3) == "hel" && mem::cstring(0).empty() && mem::cstring(0x20).empty(), "cstring reads a text, to its cap, and nothing from the null guard");
        mem::fill(kTop + 0xFF0, 'z', 16); // text that runs to the very end of the window, with no zero
        ok(mem::cstring(kTop + 0xFF0) == std::string(16, 'z'), "a text with no zero before the window's end stops at the end");
        ok(mem::cstring(0xFFFFFFFF) == "z", "down to its last byte");
    }

    // ---- printf and string imports ----
    {
        const uint32_t fmt = guestText("%s=%d"), arg = guestText("value"), dst = mem::kernelAlloc(0x100);
        ok(callArgs(__imp__sprintf, { dst, fmt, arg, 42 }) == 8 && mem::cstring(dst) == "value=42", "sprintf formats into a buffer");
        mem::fill(kTop + 0xFF0, 0x55, 16);
        ok(callArgs(__imp__sprintf, { kTop + 0xFF8, fmt, arg, 42 }) == 0xFFFFFFFF && allAre(kTop + 0xFF0, 16, 0x55), "sprintf of 9 bytes into the window's last 8 fails and writes nothing");
        ok(callArgs(__imp__sprintf, { kTop + 0xFF7, fmt, arg, 42 }) == 8 && mem::cstring(kTop + 0xFF7) == "value=42", "and into its last 9 works");
        ok(callArgs(__imp__sprintf, { 0x100, fmt, arg, 42 }) == 0xFFFFFFFF, "sprintf into the null guard fails");

        // A format that runs to the window's end without a zero is read to the end and no further
        mem::fill(kTop + 0xFF0, 'A', 16);
        ok(callArgs(__imp__sprintf, { dst, kTop + 0xFF0 }) == 16 && mem::cstring(dst) == std::string(16, 'A'), "a format with no zero before the window's end is read to the end");
        // ... and so is a %s argument
        const uint32_t fmtS = guestText("[%s]");
        ok(callArgs(__imp__sprintf, { dst, fmtS, kTop + 0xFF0 }) == 18 && mem::cstring(dst) == "[" + std::string(16, 'A') + "]", "and so is a %s argument");

        // _vsnprintf(buffer, count, format, va_list): the count is the guest's word for the buffer
        const uint32_t list = mem::kernelAlloc(16);
        mem::write64(list, arg);
        mem::write64(list + 8, 42);
        ok(callArgs(__imp___vsnprintf, { dst, 0x100, fmt, list }) == 8 && mem::cstring(dst) == "value=42", "_vsnprintf formats into a buffer");
        mem::fill(kTop + 0xFF0, 0x55, 16);
        ok(callArgs(__imp___vsnprintf, { kTop + 0xFF8, 0x100, fmt, list }) == 0xFFFFFFFF && allAre(kTop + 0xFF0, 16, 0x55), "_vsnprintf that would pass the window's end fails and writes nothing");
        ok(callArgs(__imp___vsnprintf, { kTop + 0xFF8, 8, fmt, list }) == 0xFFFFFFFF && mem::cstring(kTop + 0xFF8) == "value=4", "cut to a count that fits, it writes what fits (and reports the cut)");

        // RtlInitAnsiString measures a text: to its zero or the window's end
        const uint32_t str = mem::kernelAlloc(8);
        callArgs(__imp__RtlInitAnsiString, { str, arg });
        ok(mem::read16(str) == 5 && mem::read32(str + 4) == arg, "RtlInitAnsiString measures a text");
        mem::fill(kTop + 0xFF0, 'B', 16);
        callArgs(__imp__RtlInitAnsiString, { str, kTop + 0xFF0 });
        ok(mem::read16(str) == 16, "and stops at the window's end when there is no zero");

        // The conversions index byte by byte: an index past the window's end wraps inside guest
        // memory (the null guard would stop it there), it does not walk on into host memory
        const uint32_t wide = mem::kernelAlloc(0x40);
        ok(callArgs(__imp__RtlMultiByteToUnicodeN, { wide, 8, g_scratch, arg, 4 }) == kSuccess && mem::read16(wide) == 'v' && mem::read16(wide + 6) == 'u' && mem::read32(g_scratch) == 8,
           "RtlMultiByteToUnicodeN converts");
        ok(callArgs(__imp__RtlUnicodeToMultiByteN, { dst, 4, g_scratch, wide, 8 }) == kSuccess && mem::read8(dst) == 'v' && mem::read8(dst + 3) == 'u', "RtlUnicodeToMultiByteN converts");
        mem::fill(kTop + 0xFF0, 0x55, 16);
        ok(callArgs(__imp__RtlUnicodeToMultiByteN, { kTop + 0xFFC, 4, g_scratch, wide, 8 }) == kSuccess && mem::read8(0xFFFFFFFF) == 'u', "into the window's last 4 bytes as well");
    }

    // ---- File imports ----
    const fs::path root = fs::temp_directory_path() / ("guest_buffer_test_" + std::to_string(getpid()));
    fs::create_directories(root / "disc" / "dir");
    std::ofstream(root / "disc" / "data.bin") << std::string(0x3000, 'D');
    std::ofstream(root / "disc" / "dir" / "entry.txt") << "x";
    kernel::initFileSystem((root / "disc").string(), (root / "cache").string(), (root / "saves").string(), "");

    uint32_t h = 0;
    ok(openPath("game:\\data.bin", false, h) == kSuccess, "the test file opens");
    {
        const uint32_t buf = mem::kernelAlloc(0x100);
        ok(readFile(h, buf, 0x10) == kSuccess && allAre(buf, 0x10, 'D'), "NtReadFile reads into a buffer");
        // The issue's example: a buffer at 0xFFFFF000 and a length of 0x2000
        mem::fill(kTop, 0x55, 0x1000);
        ok(readFile(h, kTop, 0x2000) == kAccessViolation && mem::read32(g_scratch + 0x10) == kAccessViolation && allAre(kTop, 0x1000, 0x55),
           "NtReadFile of 0x2000 bytes into 0xFFFFF000 is an access violation and reads nothing");
        ok(readFile(h, kTop, 0x1000) == kSuccess && allAre(kTop, 0x1000, 'D'), "of 0x1000 bytes it reads the window's last page");
        ok(readFile(h, 0xFFFFFFFF, 2) == kAccessViolation && readFile(h, 0x80000000, 0x80000001) == kAccessViolation, "one byte too many, or 2 GB too many, is refused the same way");
        ok(readFile(h, 0x100, 0x10) == kAccessViolation, "and so is a buffer in the null guard");
        ok(readFile(h, buf, 0x10) == kSuccess && allAre(buf, 0x10, 'D'), "the file still reads afterwards");
        // mem::readFile by itself refuses too, for whoever calls it without checking
        errno = 0;
        ok(mem::readFile(-1, kTop, 0x2000, 0) == -1 && errno == EFAULT, "mem::readFile refuses a buffer past the window before it touches the file");

        // Scatter read: one page per segment, each its own address
        const uint32_t segs = mem::kernelAlloc(16);
        mem::write64(segs, 0xFFFFF800); // half a page before the window's end
        mem::write64(segs + 8, buf);
        mem::fill(kTop, 0x55, 0x1000);
        mem::write64(g_scratch + 0x20, 0);
        callArgs(__imp__NtReadFileScatter, { h, 0, 0, 0, g_scratch + 0x10, segs, 0x1000, g_scratch + 0x20 });
        ok(allAre(kTop, 0x1000, 0x55), "NtReadFileScatter with a page that passes the window's end reads nothing into it");
    }
    {
        uint32_t w = 0;
        ok(openPath("cache:\\out.bin", true, w) == kSuccess, "a file in the cache opens for writing");
        mem::fill(kTop, 'W', 0x1000);
        ok(writeFile(w, kTop, 0x2000) == kAccessViolation && hostText(root / "cache" / "out.bin").empty(), "NtWriteFile of 0x2000 bytes from 0xFFFFF000 is an access violation and writes nothing");
        ok(writeFile(w, kTop + 0xFF0, 0x10) == kSuccess && hostText(root / "cache" / "out.bin") == std::string(16, 'W'), "of the window's last 16 bytes it writes them");
    }
    {
        // A path whose text is said to be longer than the memory left: refused, not read
        mem::fill(kTop + 0xFF0, 'p', 16);
        uint32_t x = 0;
        ok(open(attributes(ansi(17, kTop + 0xFF0)), false, x) == kPathNotFound, "a path string that ends past the window opens nothing");
        ok(open(attributes(ansi(0xFFFF, 0xFFFFFF00)), false, x) == kPathNotFound, "nor one of 64 KB that begins 256 bytes before the end");
        ok(open(attributes(ansi(8, 0x100)), false, x) == kPathNotFound, "nor one in the null guard");

        // A directory entry is written with its name: both have to fit in guest memory
        uint32_t d = 0;
        ok(openPath("game:\\dir", false, d) == kSuccess, "a folder opens");
        mem::fill(kTop, 0x55, 0x1000);
        const uint32_t entryAt = 0xFFFFFFFF - 0x40 - 8 + 1; // header and 8 of the name's 9 bytes fit
        ok(callArgs(__imp__NtQueryDirectoryFile, { d, 0, 0, 0, g_scratch + 0x10, entryAt, 0x100, 0 }) == kAccessViolation,
           "NtQueryDirectoryFile whose entry's name would pass the window's end is an access violation");
    }

    // ---- Saved content ----
    {
        const uint32_t rootName = guestText("save");
        // XCONTENT_DATA is 0x134 bytes: one that begins 0x100 bytes before the window's end is not one
        mem::fill(kTop, 0, 0x1000);
        mem::write32(0xFFFFFF00, 1);
        mem::write32(0xFFFFFF04, 1);
        ok(callArgs(__imp__XamContentCreateEx, { 0, rootName, 0xFFFFFF00, 2, 0, 0, 0, 0 }) == kErrorInvalidParameter, "content data that ends past the window is refused");
        ok(!fs::exists(root / "saves" / "00000001"), "and nothing is created for it");

        const uint32_t data = mem::kernelAlloc(0x134);
        mem::write32(data, 1);
        mem::write32(data + 4, 1);
        std::memcpy(mem::host(data + 0x108), "pkg", 3);
        ok(callArgs(__imp__XamContentCreateEx, { 0, rootName, data, 2, 0, 0, 0, 0 }) == 0 && fs::is_directory(root / "saves" / "00000001" / "pkg"), "a package is created");
        mem::fill(kTop, 'P', 0x1000);
        callArgs(__imp__XamContentSetThumbnail, { 0, data, kTop, 0x2000, 0 });
        ok(!fs::exists(root / "saves" / "00000001" / "pkg.png"), "a thumbnail whose bytes would pass the window's end is not written");
        callArgs(__imp__XamContentSetThumbnail, { 0, data, kTop + 0xFF0, 0x10, 0 });
        ok(hostText(root / "saves" / "00000001" / "pkg.png") == std::string(16, 'P'), "one that fits is");

        mem::fill(kTop, 0x55, 0x1000);
        ok(callArgs(__imp__XamContentGetDeviceData, { 1, 0xFFFFFFC0 }) == kErrorInvalidParameter && allAre(kTop, 0x1000, 0x55), "device data for a structure that passes the window's end writes nothing");
        ok(callArgs(__imp__XamContentGetDeviceData, { 1, 0xFFFFFFB0 }) == 0 && mem::read32(0xFFFFFFB0) == 1, "for one that just fits it is filled in");
    }

    std::error_code ec;
    fs::remove_all(root, ec);
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
