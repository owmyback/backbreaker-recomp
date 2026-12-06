// Tests that a handle or a guest pointer is only used as the kind of object it names
// (runtime/kernel/objects.h and objects.cpp, #211). The guest chooses the number it passes, so it
// can hand an import any object: a file where an event is expected, an event where a semaphore is.
// Each import must answer with an error status and leave that object as it was.
//
// Links the real handle table, dispatcher objects and their imports, on the real memory layout,
// with stand-ins for the few things around them. No game files:
//
//   X=third_party/XenonRecomp
//   clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -pthread -I runtime/sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde \
//       tests/handle_type_test.cpp runtime/kernel/objects.cpp runtime/kernel/files.cpp runtime/kernel/pack_overlay.cpp runtime/memory.cpp \
//       -o build/handle_type_test && build/handle_type_test

#include "kernel/kernel.h"
#include "kernel/objects.h"
#include "kernel/xam_enum.h"
#include "kernel/import_support.h"
#include "debug/thread_times.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <unistd.h>

// ---- What objects.cpp needs from the rest of the runtime ----
void TraceImport(const char*, PPCContext&) {}
thread_local int g_importDepth = 0; // GUEST_IMPORT counts the imports a thread is in (kernel/trace.cpp)
namespace kernel { uint64_t systemTime() { return 0; } }
namespace debug::threadtimes
{
    Timer::Timer(Bucket, uint32_t) {}
    Timer::~Timer() {}
}

// ---- The imports under test ----
PPC_FUNC(__imp__NtCreateEvent);
PPC_FUNC(__imp__NtSetEvent);
PPC_FUNC(__imp__NtClearEvent);
PPC_FUNC(__imp__NtPulseEvent);
PPC_FUNC(__imp__KeSetEvent);
PPC_FUNC(__imp__KeResetEvent);
PPC_FUNC(__imp__NtCreateSemaphore);
PPC_FUNC(__imp__NtReleaseSemaphore);
PPC_FUNC(__imp__NtCreateTimer);
PPC_FUNC(__imp__NtSetTimerEx);
PPC_FUNC(__imp__NtCancelTimer);
PPC_FUNC(__imp__NtWaitForSingleObjectEx);
PPC_FUNC(__imp__NtCreateFile);
PPC_FUNC(__imp__NtReadFile);

using kernel::Object;

static int failures = 0, checks = 0;
static void ok(bool good, const std::string& what)
{
    checks++;
    if (!good) failures++, std::printf("FAIL %s\n", what.c_str());
}

constexpr uint32_t kSuccess = 0, kTimeout = 0x102, kInvalidHandle = 0xC0000008, kTypeMismatch = 0xC0000024;

// A file and an enumerator as the handle table sees them: the tag, and a body an import that took
// them for an event or a semaphore would read and write
struct FakeFile : Object
{
    uint8_t body[64];
    FakeFile() : Object(Type::File) { std::memset(body, 0xEE, sizeof body); }
    static bool isType(Type t) { return t == Type::File; }
};
struct FakeEnumerator : kernel::XamEnumerator
{
    uint8_t body[64];
    FakeEnumerator() { std::memset(body, 0xEE, sizeof body); }
    uint32_t write(uint32_t, uint32_t, uint32_t& count) override { count = 0; return 18; }
};
static bool untouched(const uint8_t* body)
{
    for (int i = 0; i < 64; i++)
        if (body[i] != 0xEE) return false;
    return true;
}

static PPCContext ctx{};
static uint32_t g_scratch = 0; // guest memory for out-parameters

// Calls an import with up to eight arguments (r3-r10); its r3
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
static uint32_t call(PPCFunc* f, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint32_t d = 0) { return callArgs(f, { a, b, c, d }); }

// OBJECT_ATTRIBUTES for a path, with a root directory handle if given, in guest memory
static uint32_t attributesFor(const char* path, uint32_t root = 0)
{
    const uint32_t len = uint32_t(std::strlen(path));
    const uint32_t text = mem::kernelAlloc(len + 1), str = mem::kernelAlloc(8), attr = mem::kernelAlloc(12);
    std::memcpy(mem::host(text), path, len + 1);
    mem::write16(str, uint16_t(len));
    mem::write16(str + 2, uint16_t(len + 1));
    mem::write32(str + 4, text);
    mem::write32(attr, root);
    mem::write32(attr + 4, str);
    mem::write32(attr + 8, 0);
    return attr;
}
// NtCreateFile for reading an existing file: its status, the handle through `handle`
static uint32_t openForRead(uint32_t attr, uint32_t& handle)
{
    mem::write32(g_scratch, 0);
    const uint32_t status = callArgs(__imp__NtCreateFile, { g_scratch, 0x80000000u, attr, g_scratch + 0x10, 0, 0, 1, 1 /* FILE_OPEN */ });
    handle = mem::read32(g_scratch);
    return status;
}
// NtReadFile of `len` bytes at offset 0 into `buf`, with `event` as its completion event
static uint32_t readFile(uint32_t handle, uint32_t buf, uint32_t len, uint32_t event = 0)
{
    mem::write64(g_scratch + 0x20, 0);
    return callArgs(__imp__NtReadFile, { handle, event, 0, 0, g_scratch + 0x10, buf, len, g_scratch + 0x20 });
}

static uint32_t newEvent(bool manual, bool signaled)
{
    ok(call(__imp__NtCreateEvent, g_scratch, 0, manual ? 0 : 1, signaled) == kSuccess, "NtCreateEvent");
    return mem::read32(g_scratch);
}
static uint32_t newSemaphore(int32_t count, int32_t maximum)
{
    ok(call(__imp__NtCreateSemaphore, g_scratch, 0, uint32_t(count), uint32_t(maximum)) == kSuccess, "NtCreateSemaphore");
    return mem::read32(g_scratch);
}
static uint32_t newTimer()
{
    ok(call(__imp__NtCreateTimer, g_scratch, 0, 0) == kSuccess, "NtCreateTimer");
    return mem::read32(g_scratch);
}

// A wait that doesn't block: a relative timeout of zero
static uint32_t pollHandle(uint32_t handle)
{
    mem::write64(g_scratch + 8, 0);
    return call(__imp__NtWaitForSingleObjectEx, handle, 0, 0, g_scratch + 8);
}

int main()
{
    mem::init();
    g_scratch = mem::kernelAlloc(0x40);

    // ---- objectAs: each kind only as itself ----
    {
        kernel::Event event(true, false);
        kernel::Semaphore semaphore(1, 2);
        kernel::Thread thread;
        FakeFile file;
        FakeEnumerator enumerator;
        Object* all[] = { &event, &semaphore, &thread, &file, &enumerator };
        int asEvent = 0, asSemaphore = 0, asThread = 0, asFile = 0, asEnumerator = 0;
        for (Object* o : all)
        {
            asEvent += kernel::objectAs<kernel::Event>(o) != nullptr;
            asSemaphore += kernel::objectAs<kernel::Semaphore>(o) != nullptr;
            asThread += kernel::objectAs<kernel::Thread>(o) != nullptr;
            asFile += kernel::objectAs<FakeFile>(o) != nullptr;
            asEnumerator += kernel::objectAs<kernel::XamEnumerator>(o) != nullptr;
        }
        ok(asEvent == 1 && asSemaphore == 1 && asThread == 1 && asFile == 1 && asEnumerator == 1, "each object is exactly one kind");
        ok(kernel::objectAs<kernel::Event>(&event) == &event && kernel::objectAs<kernel::Semaphore>(&semaphore) == &semaphore &&
           kernel::objectAs<kernel::Thread>(&thread) == &thread && kernel::objectAs<FakeFile>(&file) == &file &&
           kernel::objectAs<kernel::XamEnumerator>(&enumerator) == &enumerator, "and that kind is its own");
        ok(kernel::objectAs<kernel::Event>(nullptr) == nullptr, "no object is no kind");
        ok(file.type != enumerator.type, "a file and an enumerator have different tags");
    }

    // ---- The objects: an event, a semaphore, a timer, and a file, an enumerator and a thread ----
    const uint32_t hEvent = newEvent(true, false);
    const uint32_t hSemaphore = newSemaphore(1, 5);
    const uint32_t hTimer = newTimer();
    auto* file = new FakeFile;
    auto* enumerator = new FakeEnumerator;
    auto* thread = new kernel::Thread;
    const uint32_t hFile = kernel::registerObject(file);
    const uint32_t hEnumerator = kernel::registerObject(enumerator);
    const uint32_t hThread = kernel::registerObject(thread);
    auto* event = kernel::objectAs<kernel::Event>(kernel::objectFromHandle(hEvent));
    auto* semaphore = kernel::objectAs<kernel::Semaphore>(kernel::objectFromHandle(hSemaphore));
    auto* timer = kernel::objectAs<kernel::Event>(kernel::objectFromHandle(hTimer));
    ok(event && semaphore && timer, "the handles name an event, a semaphore and a timer (which is an event)");
    ok(kernel::objectAs<kernel::Semaphore>(kernel::objectFromHandle(hEvent)) == nullptr, "an event's handle is not a semaphore");

    // Registering a file or an enumerator doesn't read it as an event: its header's signal state
    // stays 0, whatever its body holds
    ok(mem::read32(file->guest + 4) == 0 && mem::read32(enumerator->guest + 4) == 0, "a file's and an enumerator's header get no signal state");

    auto unchanged = [&] {
        return untouched(file->body) && untouched(enumerator->body) && thread->guestThread == nullptr && thread->ctx == nullptr &&
               !thread->exited && thread->exitCode == 0 && thread->suspendCount == 0;
    };
    auto semaphoreIs = [&](int32_t count) { return semaphore->count == count && semaphore->maximum == 5; };

    // ---- Event imports with a handle of another kind ----
    struct { PPCFunc* f; const char* name; } eventImports[] = {
        { __imp__NtSetEvent, "NtSetEvent" }, { __imp__NtClearEvent, "NtClearEvent" }, { __imp__NtPulseEvent, "NtPulseEvent" } };
    struct { uint32_t handle; const char* kind; } notEvents[] = {
        { hSemaphore, "a semaphore" }, { hFile, "a file" }, { hEnumerator, "an enumerator" }, { hThread, "a thread" } };
    for (auto& imp : eventImports)
    {
        for (auto& other : notEvents)
        {
            ok(call(imp.f, other.handle, g_scratch) == kTypeMismatch, std::string(imp.name) + " on " + other.kind + " is a type mismatch");
            ok(unchanged() && semaphoreIs(1), std::string(imp.name) + " on " + other.kind + " leaves the objects as they were");
        }
        ok(call(imp.f, 0xF7FFFFFC, g_scratch) == kInvalidHandle, std::string(imp.name) + " on no handle is an invalid handle");
    }
    // ... and with the right kind, a timer included
    ok(call(__imp__NtSetEvent, hEvent, 0) == kSuccess && event->signaled, "NtSetEvent sets an event");
    ok(mem::read32(event->guest + 4) == 1, "and its header says so");
    ok(call(__imp__NtClearEvent, hEvent) == kSuccess && !event->signaled, "NtClearEvent clears it");
    ok(call(__imp__NtPulseEvent, hEvent) == kSuccess && !event->signaled, "NtPulseEvent leaves it not signaled");
    ok(call(__imp__NtSetEvent, hTimer, 0) == kSuccess && timer->signaled, "NtSetEvent sets a timer, which is an event");
    ok(call(__imp__NtClearEvent, hTimer) == kSuccess && !timer->signaled, "NtClearEvent clears a timer");

    // ---- The semaphore import ----
    struct { uint32_t handle; const char* kind; } notSemaphores[] = {
        { hEvent, "an event" }, { hTimer, "a timer" }, { hFile, "a file" }, { hEnumerator, "an enumerator" }, { hThread, "a thread" } };
    for (auto& other : notSemaphores)
    {
        ok(call(__imp__NtReleaseSemaphore, other.handle, 1, g_scratch) == kTypeMismatch, std::string("NtReleaseSemaphore on ") + other.kind + " is a type mismatch");
        ok(unchanged() && !event->signaled && event->manualReset && !timer->signaled, std::string("NtReleaseSemaphore on ") + other.kind + " leaves the objects as they were");
    }
    ok(call(__imp__NtReleaseSemaphore, 0xF7FFFFFC, 1, 0) == kInvalidHandle, "NtReleaseSemaphore on no handle is an invalid handle");
    ok(call(__imp__NtReleaseSemaphore, hSemaphore, 2, g_scratch) == kSuccess && semaphoreIs(3) && mem::read32(g_scratch) == 1, "NtReleaseSemaphore releases a semaphore");

    // ---- The timer imports ----
    struct { uint32_t handle; const char* kind; } notTimers[] = {
        { hEvent, "an event" }, { hSemaphore, "a semaphore" }, { hFile, "a file" }, { hEnumerator, "an enumerator" }, { hThread, "a thread" } };
    for (auto& other : notTimers)
    {
        ok(call(__imp__NtCancelTimer, other.handle, g_scratch) == kTypeMismatch, std::string("NtCancelTimer on ") + other.kind + " is a type mismatch");
        ok(call(__imp__NtSetTimerEx, other.handle, 0) == kTypeMismatch, std::string("NtSetTimerEx on ") + other.kind + " is a type mismatch");
        ok(unchanged() && semaphoreIs(3) && !event->signaled, std::string("the timer imports on ") + other.kind + " leave the objects as they were");
    }
    ok(call(__imp__NtCancelTimer, hTimer, g_scratch) == kSuccess, "NtCancelTimer takes a timer");

    // ---- Ke* calls take a guest pointer: the object at that address has to be an event ----
    struct { uint32_t guest; const char* kind; } notEventsByPointer[] = {
        { semaphore->guest, "a semaphore" }, { file->guest, "a file" }, { enumerator->guest, "an enumerator" }, { thread->guest, "a thread" } };
    for (auto& other : notEventsByPointer)
    {
        ok(call(__imp__KeSetEvent, other.guest, 0, 0) == 0 && unchanged() && semaphoreIs(3), std::string("KeSetEvent at ") + other.kind + "'s header leaves it as it was");
        ok(call(__imp__KeResetEvent, other.guest) == 0 && unchanged() && semaphoreIs(3), std::string("KeResetEvent at ") + other.kind + "'s header leaves it as it was");
    }
    ok(call(__imp__KeSetEvent, event->guest, 0, 0) == 0 && event->signaled, "KeSetEvent at an event's header sets it");
    ok(call(__imp__KeResetEvent, event->guest) == 1 && !event->signaled, "KeResetEvent resets it and returns the state it had");
    {
        // Headers the game initialized itself, first seen here: an event (type 1) and a semaphore (type 5)
        const uint32_t gEvent = mem::kernelAlloc(0x20), gSemaphore = mem::kernelAlloc(0x20);
        mem::write8(gEvent, 1);
        mem::write8(gSemaphore, 5);
        mem::write32(gSemaphore + 4, 2);
        mem::write32(gSemaphore + 0x10, 4);
        ok(call(__imp__KeSetEvent, gEvent, 0, 0) == 0 && mem::read32(gEvent + 4) == 1, "KeSetEvent sets an event the game initialized");
        ok(call(__imp__KeSetEvent, gSemaphore, 0, 0) == 0 && mem::read32(gSemaphore + 4) == 2, "KeSetEvent at a semaphore the game initialized leaves its count");
        auto* s = kernel::objectAs<kernel::Semaphore>(kernel::objectFromGuest(gSemaphore));
        ok(s && s->count == 2 && s->maximum == 4, "and the semaphore is still a semaphore with its count and maximum");
    }

    // ---- Waits take any kind, as before, and change nothing they shouldn't ----
    ok(pollHandle(hFile) == kSuccess && pollHandle(hEnumerator) == kSuccess && unchanged(), "a wait on a file or an enumerator returns at once and leaves it as it was");
    ok(pollHandle(hEvent) == kTimeout, "a wait on an event that isn't signaled times out");
    ok(pollHandle(hSemaphore) == kSuccess && semaphoreIs(2), "a wait on a semaphore takes one count");
    ok(pollHandle(0xF7FFFFFC) == kInvalidHandle, "a wait on no handle is an invalid handle");

    // ---- A real file from the file system imports ----
    {
        namespace fs = std::filesystem;
        const fs::path root = fs::temp_directory_path() / ("handle_type_test_" + std::to_string(getpid()));
        fs::create_directories(root / "disc");
        const char text[] = "handle type test";
        std::ofstream(root / "disc" / "hello.txt") << text;
        kernel::initFileSystem((root / "disc").string(), (root / "cache").string(), (root / "saves").string(), "");

        uint32_t hReal = 0;
        ok(openForRead(attributesFor("game:\\hello.txt"), hReal) == kSuccess && hReal, "NtCreateFile opens the test file");
        Object* real = kernel::objectFromHandle(hReal);
        ok(real && real->type == Object::Type::File, "its handle names a file");
        ok(kernel::objectAs<kernel::Event>(real) == nullptr && kernel::objectAs<kernel::Semaphore>(real) == nullptr &&
           kernel::objectAs<kernel::XamEnumerator>(real) == nullptr, "which is no event, semaphore or enumerator");

        // The calls that used to write into it
        ok(call(__imp__NtSetEvent, hReal, g_scratch) == kTypeMismatch && call(__imp__NtClearEvent, hReal) == kTypeMismatch &&
           call(__imp__NtPulseEvent, hReal) == kTypeMismatch, "the event imports refuse the file");
        ok(call(__imp__NtReleaseSemaphore, hReal, 1, g_scratch) == kTypeMismatch, "NtReleaseSemaphore refuses the file");
        ok(call(__imp__NtCancelTimer, hReal, g_scratch) == kTypeMismatch, "NtCancelTimer refuses the file");
        ok(call(__imp__KeSetEvent, real->guest, 0, 0) == 0 && call(__imp__KeResetEvent, real->guest) == 0, "KeSetEvent and KeResetEvent at its header do nothing");
        // ... and it still reads: nothing in it was changed
        const uint32_t buf = mem::kernelAlloc(0x40);
        ok(readFile(hReal, buf, sizeof text - 1) == kSuccess && std::memcmp(mem::host(buf), text, sizeof text - 1) == 0, "the file still reads its contents");

        // The file imports with a handle of another kind: no read, nothing written
        struct { uint32_t handle; const char* kind; } notFiles[] = {
            { hEnumerator, "an enumerator" }, { hEvent, "an event" }, { hSemaphore, "a semaphore" }, { hTimer, "a timer" }, { hThread, "a thread" } };
        for (auto& other : notFiles)
        {
            std::memset(mem::host(buf), 0x11, 0x40);
            ok(readFile(other.handle, buf, 0x20) == kInvalidHandle, std::string("NtReadFile on ") + other.kind + " is an invalid handle");
            bool clean = true;
            for (int i = 0; i < 0x40; i++) clean &= mem::read8(buf + i) == 0x11;
            ok(clean && unchanged() && semaphoreIs(2) && !event->signaled, std::string("NtReadFile on ") + other.kind + " reads nothing and leaves the objects as they were");
        }

        // A root directory handle that is not a file is not used as one: the open fails on the bare
        // name (no mount has it) instead of reading a path out of the enumerator
        uint32_t h = 0;
        ok(openForRead(attributesFor("hello.txt", hEnumerator), h) != kSuccess && unchanged(), "an enumerator as the root directory is not taken for a directory");
        ok(openForRead(attributesFor("hello.txt", hEvent), h) != kSuccess && !event->signaled, "nor is an event");

        // The completion event of a read: an event is set, a handle of another kind is left alone
        ok(readFile(hReal, buf, 4, hEvent) == kSuccess && event->signaled, "a read sets its completion event");
        call(__imp__NtClearEvent, hEvent);
        ok(readFile(hReal, buf, 4, hFile) == kSuccess && readFile(hReal, buf, 4, hSemaphore) == kSuccess && unchanged() && semaphoreIs(2),
           "a read given a file or a semaphore as its completion event leaves it as it was");

        std::error_code ec;
        fs::remove_all(root, ec);
    }

    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
