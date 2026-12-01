// Tests the guard after the guest's window (runtime/memory.cpp, #212): mem::init reserves 4 GB of
// inaccessible address space straight after the 4 GB window, so host code that runs past the
// window's end - base + a 32-bit address + a 32-bit length - faults there or gets EFAULT from the
// system call, and never reaches whatever the host would have mapped next. Maps guest memory
// exactly as the runtime does. Each access that must fault is made in a child process. No game files.
//
//   clang++ -std=c++20 -O2 -Wall -Wextra -pthread -I runtime tests/guest_window_guard_test.cpp runtime/memory.cpp -o build/guest_window_guard_test

#include "memory.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0, checks = 0;
static void ok(bool good, const std::string& what)
{
    checks++;
    if (!good) failures++, std::printf("FAIL %s\n", what.c_str());
}

// Runs `f` in a child process: the signal that ended it as a negative number, or its exit code
template <typename F> static int childOf(F f)
{
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0)
    {
        std::fclose(stderr); // the runtime's own lines are not the test's result
        _exit(f());
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
}

// The line of /proc/self/maps that holds `addr`: its start, end and permissions
static bool mapping(const uint8_t* addr, uint64_t& start, uint64_t& end, std::string& perms)
{
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return false;
    char line[512], p[8];
    bool found = false;
    while (!found && std::fgets(line, sizeof line, f))
    {
        unsigned long long s, e;
        if (std::sscanf(line, "%llx-%llx %7s", &s, &e, p) == 3 && uint64_t(addr) >= s && uint64_t(addr) < e)
            start = s, end = e, perms = p, found = true;
    }
    std::fclose(f);
    return found;
}

static uint64_t addressSpaceInUse()
{
    unsigned long long pages = 0;
    FILE* f = std::fopen("/proc/self/statm", "r");
    if (f) { if (std::fscanf(f, "%llu", &pages) != 1) pages = 0; std::fclose(f); }
    return uint64_t(pages) * uint64_t(sysconf(_SC_PAGESIZE));
}

int main()
{
    const uint64_t kWindow = 0x100000000ull;
    mem::init();
    uint8_t* const base = mem::base;
    uint8_t* const end = base + kWindow;
    ok(mem::guardedAfter(), "init reserved the guard");

    // The guard is one inaccessible mapping from the window's end for kGuardAfter: nothing else is
    // in it, and nothing else can be put there
    {
        uint64_t s = 0, e = 0;
        std::string perms;
        ok(mapping(end, s, e, perms), "the address after the window is mapped (reserved)");
        ok(s <= uint64_t(end) && e >= uint64_t(end) + mem::kGuardAfter, "one mapping covers the 4 GB after the window");
        ok(perms == "---p", "it has no access rights (" + perms + ")");
        ok(mapping(end - 1, s, e, perms) && perms == "rw-p" && e == uint64_t(end), "the window's last page is readable and writable and ends the window");
    }

    // The window itself works to its last byte
    ok(childOf([&] { mem::write8(0xFFFFFFFF, 0x5A); return mem::read8(0xFFFFFFFF) == 0x5A ? 0 : 1; }) == 0, "the last guest byte can be written and read");
    ok(childOf([&] { mem::write32(0xFFFFFFFC, 0x12345678); return mem::read32(0xFFFFFFFC) == 0x12345678 ? 0 : 1; }) == 0, "the last guest word can be written and read");

    // Past the end: a fault, at the first byte and anywhere in the guard
    for (uint64_t off : { uint64_t(0), uint64_t(1), uint64_t(0x1000), uint64_t(0x100000), uint64_t(0x80000000), mem::kGuardAfter - 0x1000, mem::kGuardAfter - 1 })
    {
        char at[40];
        std::snprintf(at, sizeof at, "window end + 0x%llX", (unsigned long long)off);
        ok(childOf([&] { volatile uint8_t v = *(volatile uint8_t*)(end + off); (void)v; return 0; }) == -SIGSEGV, std::string("a read faults at ") + at);
        ok(childOf([&] { *(volatile uint8_t*)(end + off) = 1; return 0; }) == -SIGSEGV, std::string("a write faults at ") + at);
    }

    // What the guard is for. A 4- or 8-byte access that starts in the window's last bytes:
    ok(childOf([&] { mem::write32(0xFFFFFFFE, 1); return 0; }) == -SIGSEGV, "a 4-byte store at 0xFFFFFFFE faults");
    ok(childOf([&] { volatile uint64_t v = mem::read64(0xFFFFFFF9); (void)v; return 0; }) == -SIGSEGV, "an 8-byte load at 0xFFFFFFF9 faults");

    // An import copying a guest length to a guest address near the top: the part inside the window
    // is written, and the copy stops with a fault at the window's end
    ok(childOf([&] {
        static uint8_t src[0x2000];
        std::memset(src, 0xAB, sizeof src);
        volatile size_t n = sizeof src;
        std::memcpy(mem::host(0xFFFFF000), src, n);
        return 0;
    }) == -SIGSEGV, "a copy of 0x2000 bytes to 0xFFFFF000 faults");
    ok(childOf([&] {
        volatile uint32_t guest = 0xFFFFFF00, len = 0xFFFFFFFF; // the largest length a guest can give
        std::memset(mem::host(guest), 0, len);
        return 0;
    }) == -SIGSEGV, "a clear of 0xFFFFFFFF bytes from 0xFFFFFF00 faults");

    // NtReadFile with a buffer at 0xFFFFF000 and a length of 0x2000 (mem::readFile). Since #113
    // readFile refuses a buffer that ends past the window before it touches the file, on both of its
    // paths: straight into guest memory, and through a host buffer when pages are under the write
    // watch. Before, the first came back short or with EFAULT because of the guard, and the second
    // faulted in its copy like the copy above; a short read stays accepted here for that reason.
    {
        char path[] = "/tmp/guest_window_guard_test_XXXXXX";
        const int fd = mkstemp(path);
        static uint8_t data[0x2000];
        std::memset(data, 0xCD, sizeof data);
        ok(fd >= 0 && write(fd, data, sizeof data) == (ssize_t)sizeof data, "the test file is written");
        const int r = childOf([&] {
            errno = 0;
            const long n = mem::readFile(fd, 0xFFFFF000, 0x2000, 0);
            if (n == 0x2000) return 3;                                   // went past the window
            if (n < 0) return errno == EFAULT ? 1 : 4;                   // failed cleanly
            return n == 0x1000 && mem::read8(0xFFFFFFFF) == 0xCD ? 2 : 5; // short: only the part inside
        });
        ok(r == 1 || r == 2, "a file read of 0x2000 bytes into 0xFFFFF000 is short or fails with EFAULT (" + std::to_string(r) + ")");
        const int buffered = childOf([&] {
            mem::watch::protect(0x100000, 0x101000); // any watched page puts reads above 0xA0000000 on the buffered path
            errno = 0;
            const long n = mem::readFile(fd, 0xFFFFF000, 0x2000, 0);
            return n < 0 && errno == EFAULT && mem::read8(0xFFFFF000) == 0 ? 1 : 3; // refused, nothing written
        });
        ok(buffered == 1, "the same read through the host buffer is refused with EFAULT and writes nothing (" + std::to_string(buffered) + ")");
        close(fd);
        unlink(path);
    }

    // Where the address space is limited so that 8 GB can't be reserved but 4 GB can, init goes on
    // with the window alone and says so
    {
        const int r = childOf([&] {
            rlimit lim{};
            lim.rlim_cur = lim.rlim_max = addressSpaceInUse() + 0x180000000ull; // room for 6 GB more
            if (setrlimit(RLIMIT_AS, &lim) != 0) return 9;
            mem::init();
            if (mem::guardedAfter()) return 1;
            mem::write8(0xFFFFFFFF, 0x77);
            return mem::read8(0xFFFFFFFF) == 0x77 ? 0 : 2;
        });
        ok(r == 0, "without room for the guard, init maps the window alone and reports it (" + std::to_string(r) + ")");
    }

    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
