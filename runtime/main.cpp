// Backbreaker runtime: loads the decrypted image into guest memory and runs the entry point.
#include <ppc_config.h>
#include <ppc_context.h>

#include "kernel/kernel.h"
#include "online/capture.h"
#include "online/crash_note.h"
#include "online/peer_guards.h"
#include "online/game_tag.h"
#include "online/online.h"
#include "online/playback.h"
#include "online/record.h"
#include "kernel/objects.h"
#include "gpu/gpu.h"
#include "apu/apu.h"
#include "gpu/capture.h"
#include "debug/sampler.h"
#include "debug/thread_times.h"
#include "gpu/renderer.h"
#include "video/vk_context.h"
#include "hid/hid.h"
#include "video/presenter.h"
#include "video/overlay.h"
#include "build_id.h"
#include "log.h"
#include "memory.h"
#include "frame_rate.h"
#include "scene_size.h"
#include "intro_movies.h"
#include "log_file.h"
#include "paths.h"
#include "run_info.h"
#include "sandbox.h"
#include "settings.h"
#include "timing_reports.h"
#include "ppc_hooks.h"
#include "function_table.h"

#include <algorithm>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fstream>
#include <pthread.h>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <timeapi.h>
#else
#include <execinfo.h>
#include <ucontext.h>
#include <unistd.h>
#endif

PPC_EXTERN_FUNC(_xstart);

namespace
{
    // Every way the process ends prints this, so a run's last lines say what it was doing and
    // whether the Vulkan validation layer had anything to complain about. Last, the console gets
    // what the log file's copies haven't sent it yet (log_file.h), since _exit follows.
    void printExitSummary()
    {
        online::goodbye(); // first: the other player's game hears of it while this one still prints
        online::record::stop();
        kernel::printSummary();
        apu::printAudioSummary();
        vkctx::logValidationSummary();
        log_file::drain();
    }

    // A crash in a match with another player leaves a note for the next start, which asks the
    // player whether to report it (online/crash_note.h): what it was, where in the game, and the
    // build. First thing in a crash handler, so the note is there even if the rest goes wrong.
    // `fault`: the address a fault was at, or 0.
    void noteOnlineCrash(const char* what, uintptr_t fault)
    {
        char where[32] = "", lr[32] = " (not on a game thread)";
        if (fault && mem::isGuest((void*)fault)) std::snprintf(where, sizeof where, " at guest %08X", uint32_t(fault - (uintptr_t)mem::base));
        else if (fault) std::snprintf(where, sizeof where, " at a host address");
        if (kernel::Thread* th = kernel::currentThreadObject(); th && th->ctx) std::snprintf(lr, sizeof lr, " (lr %08X)", uint32_t(th->ctx->lr));
        char text[160];
        std::snprintf(text, sizeof text, "%s%s%s, build %s", what, where, lr, build_id::revision());
        if (online::crash_note::write(text))
            std::fprintf(stderr, "[online] the game crashed in a match with another player: the next start asks whether to report it\n");
    }

    // The crash report's guest part: the crashing guest thread's registers, scopes and trace
    void printGuestCrashState()
    {
        kernel::GuestThread* gt = kernel::currentThread();
        if (kernel::Thread* th = kernel::currentThreadObject(); th && th->ctx)
        {
            PPCContext& c = *th->ctx;
            std::fprintf(stderr, "---- guest registers, thread %u ----\n", gt ? gt->id : 0);
            PPCRegister* r[] = { &c.r0,  &c.r2,  &c.r3,  &c.r4,  &c.r5,  &c.r6,  &c.r7,  &c.r8,  &c.r9,  &c.r10,
                                 &c.r11, &c.r12, &c.r14, &c.r15, &c.r16, &c.r17, &c.r18, &c.r19, &c.r20, &c.r21,
                                 &c.r22, &c.r23, &c.r24, &c.r25, &c.r26, &c.r27, &c.r28, &c.r29, &c.r30, &c.r31 };
            static const int num[] = { 0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 18, 19, 20, 21,
                                       22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };
            for (int i = 0; i < 30; i++)
                std::fprintf(stderr, "  r%-2d %08X%s", num[i], r[i]->u32, i % 5 == 4 ? "\n" : "");
            std::fprintf(stderr, "  r1  %08X  r13 %08X  lr  %08X\n", c.r1.u32, c.r13.u32, uint32_t(c.lr));
        }
        kernel::printScopes(gt);
        if (gt) kernel::printTrace(gt->id, 24);
        kernel::printTrace(0, 12);
    }

    // --timeout, kill and Ctrl+C all end a run with this report, then the process
    void endRun(const char* banner, int code)
    {
        // Before the threads' lines, which take a while: Steam closes a game with SIGINT and kills
        // it soon after, and the Deck's goodbye never went out (the service waited out 20 s)
        online::goodbye();
        std::fprintf(stderr, "\n==== %s ====\n", banner);
        for (kernel::GuestThread* t : kernel::allThreads())
        {
            std::fprintf(stderr, "\n#### thread %u\n", t->id);
            kernel::printScopes(t);
            kernel::printTrace(t->id, 4);
        }
        printExitSummary();
        std::fflush(nullptr);
        _exit(code);
    }

#ifdef _WIN32
    // Windows (#174). First in line for every exception: a write to a page the renderer watches
    // (mem::watch) is not a crash. ExceptionInformation: [0] 1 for a write, [1] the address.
    LONG CALLBACK watchFaults(EXCEPTION_POINTERS* e)
    {
        const EXCEPTION_RECORD* r = e->ExceptionRecord;
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 && r->ExceptionInformation[0] == 1 &&
            mem::watch::onFault((const void*)r->ExceptionInformation[1]))
            return EXCEPTION_CONTINUE_EXECUTION;
        // What the other player sent stopped the game's online update in a match: the update ends
        // there, and the match with it, not the game (online/peer_guards.h). The thread goes on
        // at land(), below the fault's stack.
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 &&
            online::peer_guard::takeFault(r->ExceptionInformation[1], r->ExceptionInformation[0] == 1))
        {
            CONTEXT* c = e->ContextRecord;
            c->Rsp = ((c->Rsp - 512) & ~DWORD64(15)) - 8; // as at a function's entry
            c->Rip = (DWORD64)&online::peer_guard::land;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // An exception nothing handled: the same report as the Linux signal handler. Host frames are
    // offsets into the program (no symbol names here: llvm-symbolizer or the map file reads them).
    LONG WINAPI crashFilter(EXCEPTION_POINTERS* e)
    {
        static std::atomic<bool> crashing{false};
        if (crashing.exchange(true))
            for (;;) Sleep(INFINITE);
        const EXCEPTION_RECORD* r = e->ExceptionRecord;
        {
            char what[32];
            std::snprintf(what, sizeof what, "exception %08lX", r->ExceptionCode);
            noteOnlineCrash(what, r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 ? r->ExceptionInformation[1] : 0);
        }
        std::fprintf(stderr, "\n==== exception 0x%08lX ====\n", r->ExceptionCode);
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
        {
            const uintptr_t fault = r->ExceptionInformation[1];
            const char* kind = r->ExceptionInformation[0] == 1 ? "write" : r->ExceptionInformation[0] == 8 ? "execute" : "read";
            if (mem::isGuest((void*)fault))
                std::fprintf(stderr, "fault address (%s): guest %08X\n", kind, uint32_t(fault - (uintptr_t)mem::base));
            else
                std::fprintf(stderr, "fault address (%s): host %p\n", kind, (void*)fault);
        }
        const uintptr_t exe = (uintptr_t)GetModuleHandleW(nullptr);
        std::fprintf(stderr, "host rip: %p (backbreaker.exe+0x%llx)\n", (void*)e->ContextRecord->Rip,
                     (unsigned long long)(e->ContextRecord->Rip - exe));
        void* frames[48];
        const USHORT n = CaptureStackBackTrace(0, 48, frames, nullptr);
        std::fprintf(stderr, "---- host backtrace ----\n");
        for (USHORT i = 0; i < n; i++)
            std::fprintf(stderr, "  %p (backbreaker.exe+0x%llx)\n", frames[i], (unsigned long long)((uintptr_t)frames[i] - exe));
        printGuestCrashState();
        printExitSummary();
        _exit(3);
    }

    BOOL WINAPI consoleCtrl(DWORD type)
    {
        if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT)
            endRun(type == CTRL_C_EVENT ? "Ctrl+C received" : type == CTRL_BREAK_EVENT ? "Ctrl+Break received" : "console closed", 130);
        return FALSE;
    }

    void blockEndSignals() {}

    void installHandlers()
    {
        AddVectoredExceptionHandler(1, watchFaults);
        SetUnhandledExceptionFilter(crashFilter);
        SetConsoleCtrlHandler(consoleCtrl, TRUE);
    }

    void startEndSignalWatcher() {}

    void startTimeout(int seconds)
    {
        std::thread([seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            endRun("timeout reached", 124);
        }).detach();
    }
#else
    void crashHandler(int sig, siginfo_t* si, void* uctx)
    {
        // A write to a page the renderer watches for texture changes (mem::watch): not a crash.
        // Timed with BB_PERF (#146): a fault costs the faulting thread a syscall and a page fault.
        if (sig == SIGSEGV)
        {
            const uint64_t t0 = debug::threadtimes::enabled() ? debug::threadtimes::nowNs() : 0;
            if (mem::watch::onFault(si->si_addr))
            {
                if (t0) debug::threadtimes::addFault(debug::threadtimes::nowNs() - t0);
                return;
            }
            // What the other player sent stopped the game's online update in a match: the update
            // ends there, and the match with it, not the game (online/peer_guards.h). The thread
            // goes on at land(), below the fault's stack, once this handler returns.
            auto* uc = (ucontext_t*)uctx;
            if (si->si_code > 0 &&
                online::peer_guard::takeFault((uintptr_t)si->si_addr, (uc->uc_mcontext.gregs[REG_ERR] & 2) != 0))
            {
                greg_t& rsp = uc->uc_mcontext.gregs[REG_RSP];
                rsp = ((rsp - 512) & ~greg_t(15)) - 8; // as at a function's entry
                uc->uc_mcontext.gregs[REG_RIP] = (greg_t)&online::peer_guard::land;
                return;
            }
        }
        // Only the first crashing thread reports; others wait to be torn down with the process.
        static std::atomic<bool> crashing{false};
        if (crashing.exchange(true))
            for (;;) pause();
        auto* uc = (ucontext_t*)uctx;
        uintptr_t fault = (uintptr_t)si->si_addr;
        noteOnlineCrash(sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" : sig == SIGFPE ? "SIGFPE"
                        : sig == SIGTRAP ? "SIGTRAP" : "SIGABRT",
                        (sig == SIGSEGV || sig == SIGBUS) && si->si_code > 0 ? fault : 0); // > 0: a fault, not kill(1)
        uintptr_t rip = uc->uc_mcontext.gregs[REG_RIP];
        std::fprintf(stderr, "\n==== %s ====\n", strsignal(sig));
        if (mem::isGuest((void*)fault))
            std::fprintf(stderr, "fault address: guest %08X\n", uint32_t(fault - (uintptr_t)mem::base));
        else
            std::fprintf(stderr, "fault address: host %p\n", (void*)fault);
        std::fprintf(stderr, "host rip: %p\n", (void*)rip);

        void* frames[48];
        int n = backtrace(frames, 48);
        std::fprintf(stderr, "---- host backtrace (sub_XXXXXXXX = guest function) ----\n");
        backtrace_symbols_fd(frames, n, STDERR_FILENO);

        printGuestCrashState();
        printExitSummary();
        _exit(128 + sig);
    }

    // SIGALRM (--timeout), SIGTERM and SIGINT (kill, Ctrl+C) all end a run with the same report.
    // They're blocked in every thread and taken by one watcher thread with sigwait, so the report
    // runs as ordinary code, not in a signal handler on whatever thread the signal landed on.
    // Threads inherit the mask, so main() blocks them before it starts any thread.
    sigset_t endSignals()
    {
        sigset_t set;
        sigemptyset(&set);
        for (int sig : { SIGALRM, SIGTERM, SIGINT })
            sigaddset(&set, sig);
        return set;
    }

    void blockEndSignals()
    {
        sigset_t set = endSignals();
        pthread_sigmask(SIG_BLOCK, &set, nullptr);
    }

    void endSignalWatcher()
    {
        sigset_t set = endSignals();
        int sig = 0;
        while (sigwait(&set, &sig) != 0) {}
        // A second kill or Ctrl+C while the report prints ends the process at once: this thread
        // is then the only one that takes the signal, with the default action.
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);

        endRun(sig == SIGALRM ? "timeout reached" : sig == SIGTERM ? "SIGTERM received" : "SIGINT received",
               sig == SIGALRM ? 124 : 128 + sig);
    }

    void installHandlers()
    {
        static std::vector<uint8_t> altStack(1 << 16);
        stack_t ss{};
        ss.ss_sp = altStack.data();
        ss.ss_size = altStack.size();
        sigaltstack(&ss, nullptr);

        struct sigaction sa{};
        sa.sa_sigaction = crashHandler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT })
            sigaction(sig, &sa, nullptr);
    }

    // Started once the game has its sandbox (sandbox.h): a thread that exists before it would be
    // outside its file rules on kernels that can't add running threads. Until then a Ctrl+C or a
    // kill waits, blocked, and is taken when the watcher starts.
    void startEndSignalWatcher() { std::thread(endSignalWatcher).detach(); }

    void startTimeout(int seconds) { alarm(unsigned(seconds)); }
#endif

    // Whether a folder holds any file at all, however deep
    bool hasFiles(const std::string& folder)
    {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(folder, std::filesystem::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
            if (!it->is_directory(ec)) return true;
        return false;
    }

    void loadImage(const std::string& path)
    {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f)
            fatal("cannot open %s", path.c_str());
        size_t size = f.tellg();
        if (size != PPC_IMAGE_SIZE)
            fatal("%s is 0x%zX bytes, expected 0x%llX (decrypted default.pe)", path.c_str(), size, PPC_IMAGE_SIZE);
        f.seekg(0);
        f.read((char*)mem::host(PPC_IMAGE_BASE), size);
        info("loaded %s at %08llX (0x%zX bytes)", path.c_str(), PPC_IMAGE_BASE, size);
    }

    // An indirect call (bctr/bctrl jump through ctr) that can't be made: says where it was going
    // and who made it, and ends the game
    [[noreturn]] void reportBadIndirectCall(const PPCContext& ctx, uint32_t target, const char* why)
    {
        char what[64];
        std::snprintf(what, sizeof what, "indirect call to guest %08X", target);
        noteOnlineCrash(what, 0);
        std::fprintf(stderr, "\n==== indirect call to guest %08X: %s (caller lr %08X) ====\n", target, why, uint32_t(ctx.lr));
        kernel::GuestThread* gt = kernel::currentThread();
        kernel::printScopes(gt);
        if (gt) kernel::printTrace(gt->id, 16);
        printExitSummary();
        _exit(3);
    }

    // Every slot without a recompiled function points here, so a call into the middle of a function
    // or into data inside the code section is reported instead of jumping to a null host address.
    PPC_FUNC(missingFunction)
    {
        reportBadIndirectCall(ctx, ctx.ctr.u32, "no recompiled function there");
    }

    // Calls fn for each item of a comma-separated option value ("300,1200,2400")
    template <typename F> void forEachItem(const std::string& list, F fn)
    {
        for (size_t p = 0; p < list.size();)
        {
            size_t q = std::min(list.find(',', p), list.size());
            if (q > p) fn(list.substr(p, q - p));
            p = q + 1;
        }
    }

    // Seconds for --screenshot-at / --capture-at; false (and a warning) if the item isn't a number
    bool parseSeconds(const std::string& item, const char* option, double& seconds)
    {
        char* end = nullptr;
        seconds = std::strtod(item.c_str(), &end);
        if (end != item.c_str() && *end == 0 && seconds >= 0) return true;
        warn("%s: \"%s\" is not a number of seconds - ignored", option, item.c_str());
        return false;
    }

    // The table indirect calls go through (function_table.h): filled, checked to be where no guest
    // address reaches, and made read-only before any guest code runs (#111)
    void buildFunctionTable()
    {
        const size_t n = function_table::build(PPCFuncMappings, missingFunction);
        if (mem::isGuest(function_table::begin()) || mem::isGuest((const uint8_t*)function_table::end() - 1))
            fatal("the indirect call table is inside the guest's address space");
        if (!function_table::protect())
            fatal("could not make the indirect call table read-only");
        info("indirect call table: %zu functions, outside guest memory and read-only", n);
    }
}

// Where PPC_CALL_INDIRECT_CHECKED (ppc_hooks.h) sends a target that fails its check: the table has
// no slot for it, so nothing is looked up (#210)
void GuestBadIndirectCall(PPCContext& ctx, uint8_t*, uint32_t target)
{
    reportBadIndirectCall(ctx, target, (target & 3) ? "not an instruction's address" : "outside the game's code");
}

namespace
{
    PPCContext g_mainCtx{};
    kernel::GuestThread* g_mainThread = nullptr;

    // Runs the game's entry point on the calling host thread. Never returns.
    void runGuestMain()
    {
        // Per-thread state: alternate signal stack (Linux), current guest thread, FPU mode
#ifndef _WIN32
        static thread_local std::vector<uint8_t> altStack(1 << 16);
        stack_t ss{};
        ss.ss_sp = altStack.data();
        ss.ss_size = altStack.size();
        sigaltstack(&ss, nullptr);
#endif
        kernel::setCurrentThread(g_mainThread);
        kernel::adoptCurrentThread(g_mainThread, &g_mainCtx);
        g_mainCtx.fpscr.loadFromHost();

        info("calling entry point _xstart");
        _xstart(g_mainCtx, mem::base);
        info("_xstart returned (r3=%08X)", g_mainCtx.r3.u32);
        printExitSummary();
        _exit(0);
    }

    void* guestThreadEntry(void*)
    {
        runGuestMain();
        return nullptr;
    }
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    _set_fmode(_O_BINARY); // every file the CRT opens is binary, as on Linux (runtime/platform.h)
    // Sleeps and timed waits last whole timer ticks on Windows, 15.6 ms unless a process asks for
    // finer ones (#174): the guest's Sleep(1), the 1 ms time stamp bundle, the command processor's
    // short polls for the GPU. 1 ms, for as long as the game runs (Windows ends it with the process).
    timeBeginPeriod(1);
#endif
    blockEndSignals(); // first: every thread started from here on inherits the mask
    std::string image; // the positional argument; default <data>/extracted/default.pe (tu2/default.pe for the update) once paths are known
    paths::Options pathOptions; // --data-dir, --user-dir (#134)
    bool dumpShaders = false;
    int timeout = 0;
    bool headless = false, fullscreen = false, mute = false, audio = false, listAchievements = false;
    int scaleArg = -1; // --resolution-scale; without it, windowed runs use game/settings.ini's (#115)
    int fpsArg = -1;   // --fps, the same way (#89)
    int anisoArg = -1; // --anisotropy, the same way
    int native720pArg = -1; // --native-720p 0|1, the same way
    int skipIntroArg = -1;  // --skip-intro 0|1, the same way
    int showFpsArg = -1;    // --show-fps 0|1, the same way (#146)
    int showAchievementsArg = -1; // --show-achievements 0|1, the same way (#178)
    int timingArg = -1;     // --timing-reports 0|1, the same way (#185)
    settings::MemoryExport exportArg = settings::MemoryExport::Auto; // --memory-export auto|import|staging (#185)
    bool haveExportArg = false;
    std::string overlayPreview;
    bool overlayPreviewDetail = false, overlayPreviewKeyboard = false, overlayPreviewFriendCode = false;
    std::string audioDump;
    std::string fuzzCapture; // --fuzz-capture's FILE[@SECONDS]
    std::string onlineServer, onlineName, onlineJoin, onlineKey; // --online, --online-name, --online-join, --online-key (roadmap phase 12)
    bool onlineRecord = false; // --online-record
    bool sandboxOff = false, sandboxCheck = false; // --no-sandbox, --sandbox-check (#213)
    int sandboxAbi = 0;                            // --sandbox-abi N (#213, tests)
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        if (a == "--version")
        {
            // On stdout, unlike the log: it is the answer to a question, not a run's output, and
            // this is what a bug report should quote. It exits before any game file is touched.
            std::printf("backbreaker %s\n", build_id::line());
            return 0;
        }
        else if (a == "--timeout" && i + 1 < argc)
            timeout = std::atoi(argv[++i]);
        else if (a == "--data-dir" && i + 1 < argc)
            pathOptions.dataDir = argv[++i]; // the game's files (disc/, extracted/); player files go to the per-user folders
        else if (a == "--user-dir" && i + 1 < argc)
            pathOptions.userDir = argv[++i]; // all of the player's files (settings, saves, screenshots, ...) in one directory
        else if (a == "--online" && i + 1 < argc)
            onlineServer = argv[++i]; // the session service, host or host:port: turns online play on
        else if (a == "--online-name" && i + 1 < argc)
            onlineName = argv[++i]; // the name other players see
        else if (a == "--online-key" && i + 1 < argc)
            onlineKey = argv[++i]; // the session service's public key, as it prints it
        else if (a == "--online-join" && i + 1 < argc)
            onlineJoin = argv[++i]; // a friend code: join that session once the game is up
        else if (a == "--online-catch-up" && i + 1 < argc && (std::string(argv[i + 1]) == "0" || std::string(argv[i + 1]) == "1"))
            online::playback::setCatchUp(argv[++i][0] == '1'); // 0: the joining game keeps the game's own rule (#223)
        else if (a == "--online-record")
            onlineRecord = true; // the match datagrams this game receives, to a file in the logs folder (#214)
        else if (a == "--no-sandbox")
            sandboxOff = true; // online play without its sandbox, to find out whether the sandbox is what breaks something (#213)
        else if (a == "--sandbox-check")
            sandboxCheck = true; // once it is in place, try what a hijacked game would and log what stopped each (#213)
        else if (a == "--sandbox-abi" && i + 1 < argc)
            sandboxAbi = std::atoi(argv[++i]); // use no newer Landlock than this: an older kernel's sandbox, for tests (#213)
        else if (a == "--fuzz-capture" && i + 1 < argc)
        {
            fuzzCapture = argv[++i];
            online::capture::arm(fuzzCapture); // FILE[@SECONDS]: a copy of the game in a session, for tests/fuzz (#214)
        }
        else if (a == "--game-log")
            kernel::setGameLog(true); // the game's own debug text, in the log
        else if (a == "--fixed-seed")
            kernel::setFixedSeed(true); // the same random numbers in every test run (issue #71)
        else if (a == "--headless")
            headless = true;
        else if (a == "--mute")
            mute = true; // no audio device; the game's audio still runs (and --audio-dump still works)
        else if (a == "--audio")
            audio = true; // play audio in a headless run too
        else if (a == "--audio-dump" && i + 1 < argc)
            audioDump = argv[++i]; // the stereo output as a 32-bit float WAV
        else if ((a == "--overlay-preview" || a == "--overlay-preview-detail" || a == "--overlay-preview-keyboard" ||
                  a == "--overlay-preview-friend-code") && i + 1 < argc)
        {
            overlayPreview = argv[++i]; // file.png or file.png@WxH: draw the achievements overlay into a PNG, then exit
            overlayPreviewDetail = a == "--overlay-preview-detail";     // with one achievement open in full
            overlayPreviewKeyboard = a == "--overlay-preview-keyboard"; // the text-entry panel instead
            overlayPreviewFriendCode = a == "--overlay-preview-friend-code"; // the friend code's notice and its entry panel
        }
        else if (a == "--keyboard-text" && i + 1 < argc)
            kernel::setTextEntryAnswer(argv[++i]); // what the game's on-screen keyboard answers, without showing it
        else if (a == "--achievements")
            listAchievements = true; // print the list with what is unlocked, then exit
        else if (a == "--fullscreen")
            fullscreen = true; // windowed runs only; see game/settings.ini (issue #9)
        else if (a == "--sample-threads" && i + 1 < argc)
            debug::scheduleThreadSampling(std::atof(argv[++i])); // hang diagnosis: see docs/runtime.md
        else if (a == "--no-render")
            gpu::render::disable();
        else if (a == "--resolution-scale" && i + 1 < argc)
            scaleArg = std::atoi(argv[++i]);
        else if (a == "--console-frame-clamp")
            frame_rate::consoleFrameClamp(); // a slow frame counts as 1/30 s, as on the console: slow motion below 30 fps
        else if (a == "--fps" && i + 1 < argc)
        {
            fpsArg = std::atoi(argv[++i]);
            if (fpsArg != 30 && fpsArg != 60)
            {
                std::fprintf(stderr, "--fps %s: 30 or 60\n", argv[i]);
                return 2;
            }
        }
        else if (a == "--skip-intro" && i + 1 < argc)
        {
            skipIntroArg = std::atoi(argv[++i]);
            if (skipIntroArg != 0 && skipIntroArg != 1)
            {
                std::fprintf(stderr, "--skip-intro %s: 0 or 1\n", argv[i]);
                return 2;
            }
        }
        else if (a == "--show-achievements" && i + 1 < argc)
        {
            showAchievementsArg = std::atoi(argv[++i]);
            if (showAchievementsArg != 0 && showAchievementsArg != 1)
            {
                std::fprintf(stderr, "--show-achievements %s: 0 or 1\n", argv[i]);
                return 2;
            }
        }
        else if (a == "--show-fps" && i + 1 < argc)
        {
            showFpsArg = std::atoi(argv[++i]);
            if (showFpsArg != 0 && showFpsArg != 1)
            {
                std::fprintf(stderr, "--show-fps %s: 0 or 1\n", argv[i]);
                return 2;
            }
        }
        else if (a == "--memory-export" && i + 1 < argc)
        {
            if (!settings::parse(argv[++i], exportArg))
            {
                std::fprintf(stderr, "--memory-export %s: auto, import or staging\n", argv[i]);
                return 2;
            }
            haveExportArg = true;
        }
        else if (a == "--timing-reports" && i + 1 < argc)
        {
            timingArg = std::atoi(argv[++i]);
            if (timingArg != 0 && timingArg != 1)
            {
                std::fprintf(stderr, "--timing-reports %s: 0 or 1\n", argv[i]);
                return 2;
            }
        }
        else if (a == "--native-720p" && i + 1 < argc)
        {
            native720pArg = std::atoi(argv[++i]);
            if (native720pArg != 0 && native720pArg != 1)
            {
                std::fprintf(stderr, "--native-720p %s: 0 or 1\n", argv[i]);
                return 2;
            }
        }
        else if (a == "--anisotropy" && i + 1 < argc)
            anisoArg = std::atoi(argv[++i]);
        else if (a == "--no-shader-cache")
            gpu::render::setShaderCache(false);
        else if (a == "--screenshot" && i + 1 < argc)
            // frame numbers, comma-separated: --screenshot 600,1200 -> screenshots/frame_600.png, ...
            forEachItem(argv[++i], [](const std::string& n) { gpu::render::requestScreenshot(std::strtoull(n.c_str(), nullptr, 10)); });
        else if (a == "--screenshot-at" && i + 1 < argc)
            // seconds since launch (the --press clock): --screenshot-at 200,230 -> screenshots/t_200.png, ...
            forEachItem(argv[++i], [](const std::string& s) {
                double t;
                if (parseSeconds(s, "--screenshot-at", t)) gpu::render::requestScreenshotAt(t, s);
            });
        else if (a == "--dump-shaders")
            dumpShaders = true; // into <captures>/shaders, once paths are known
        else if (a == "--press" && i + 1 < argc)
        {
            if (!hid::setScript(argv[++i]))
                return 2;
            hid::setVirtualPad(true); // user 0 stays connected for the scripted presses
        }
        else if (a == "--capture-frame" && i + 1 < argc)
            // one frame number or a comma-separated list: --capture-frame 300,1500,3000
            forEachItem(argv[++i], [](const std::string& n) { gpu::capture::request(std::strtoull(n.c_str(), nullptr, 10)); });
        else if (a == "--capture-at" && i + 1 < argc)
            // seconds since launch, like --screenshot-at; still lands in captures/frame_N/
            forEachItem(argv[++i], [](const std::string& s) {
                double t;
                if (parseSeconds(s, "--capture-at", t)) gpu::capture::requestAt(t);
            });
        else
            image = a;
    }

    installHandlers();
    paths::init(pathOptions);
    // The installed layout keeps a log file (#146): started before the first line, so it has them all
    const std::string logFile = paths::logs().empty() ? std::string() : log_file::start(paths::logs());
    info("built from %s", build_id::line()); // first line of every log says what made it (#75)
    // The same, the CPU, the graphics card and the settings come again on one line every few
    // minutes (run_info.h): a player's report has only the end of a long log (#185)
#ifdef _WIN32
    const char* system = ", Windows";
#else
    const char* system = ", Linux";
#endif
    run_info::setBuild(std::string(build_id::line()) + BB_EXE(", disc version", ", Title Update 2") + system);
    info("[cpu] %s", run_info::cpu().c_str());
    paths::printLayout();
    if (!logFile.empty())
        info("[log] this run's log: %s (the two runs before it: backbreaker.1.log, backbreaker.2.log)", logFile.c_str());
    if (image.empty())
        image = paths::data() + BB_EXE("/extracted/default.pe", "/extracted/tu2/default.pe");
    const std::string xex = paths::data() + BB_EXE("/extracted/default.xex", "/extracted/tu2/default.xex");
    if (dumpShaders)
        gpu::capture::dumpAllShaders(paths::captures() + "/shaders");

    // Render scale of the 3D scenes and the frame rate. A flag wins for this run and leaves the file
    // alone. Headless runs (test routes, scripted screenshots) don't read the file, so what they
    // produce doesn't depend on the player's settings: scale 1 and the console's 30 fps.
    const settings::Settings file = headless ? settings::Settings{} : settings::load(paths::settingsFile());
    const char* settingsName = paths::settingsFile().c_str();
    uint32_t scale = scaleArg >= 0 ? uint32_t(std::clamp(scaleArg, 1, 4))
                   : headless      ? 1u
                                   : file.resolutionScale;
    gpu::render::setResolutionScale(scale);
    if (scale != 1)
        info("[gpu] resolution scale %u (%s)", scale, scaleArg >= 0 ? "--resolution-scale" : settingsName);
    const uint32_t fps = fpsArg >= 0 ? uint32_t(fpsArg) : headless ? 30u : file.fps;
    frame_rate::set(fps);
    info("%u fps (%s)", fps, fpsArg >= 0 ? "--fps" : headless ? "headless" : settingsName);
    const uint32_t aniso = anisoArg >= 0 ? uint32_t(std::clamp(anisoArg, 1, 16)) : headless ? 1u : file.anisotropy;
    gpu::render::setAnisotropy(aniso);
    if (aniso > 1)
        info("[gpu] anisotropic filtering %ux (%s)", aniso, anisoArg >= 0 ? "--anisotropy" : settingsName);
    const bool native720p = native720pArg >= 0 ? native720pArg == 1 : !headless && file.native720p;
    scene_size::setNative720p(native720p);
    const bool skipIntro = skipIntroArg >= 0 ? skipIntroArg == 1 : headless || file.skipIntro;
    intro_movies::setSkip(skipIntro);
    info("[movie] boot logos %s (%s)", skipIntro ? "skipped" : "shown",
         skipIntroArg >= 0 ? "--skip-intro" : headless ? "headless" : settingsName);
    info("[gpu] matches render at %s (%s)", native720p ? "1280x720" : "the game's 1152x640, stretched to 1280x720",
         native720pArg >= 0 ? "--native-720p" : headless ? "headless" : settingsName);
    // Which way memory export's writes reach guest memory (#185). Headless runs don't read the file.
    const settings::MemoryExport memoryExport = haveExportArg ? exportArg : file.memoryExport;
    const std::string exportSource = std::string("memory_export=") + settings::name(memoryExport) +
                                     (haveExportArg ? " from --memory-export" : std::string(" in ") + settingsName);
    gpu::render::setMemoryExportStaging(memoryExport == settings::MemoryExport::Staging, exportSource);
    gpu::render::setMemoryExportDirect(memoryExport != settings::MemoryExport::Auto);
    if (memoryExport != settings::MemoryExport::Auto)
        info("[gpu] %s", exportSource.c_str());
    run_info::setSettings("resolution scale " + std::to_string(scale) + ", " + std::to_string(fps) + " fps, anisotropic filtering " +
                          std::to_string(aniso) + "x, matches at " + (native720p ? "1280x720" : "1152x640") +
                          (memoryExport != settings::MemoryExport::Auto ? std::string(", memory export ") + settings::name(memoryExport) : std::string()) +
                          (headless ? ", headless" : ""));
    // The game's own frame rate and speed on screen (#146); a window's overlay, so never headless
    const bool showFps = !headless && (showFpsArg >= 0 ? showFpsArg == 1 : file.showFps);
    overlay::setShowFps(showFps);
    if (showFps)
        info("[overlay] fps readout on (%s)", showFpsArg >= 0 ? "--show-fps" : settingsName);
    // The game's own achievements list and pop-up (#101): off unless the player turns them on, since
    // RecompLauncher shows them for those who start the game from it (#178)
    const bool showAchievements = !headless && (showAchievementsArg >= 0 ? showAchievementsArg == 1 : file.showAchievements);
    overlay::setShowAchievements(showAchievements);
    if (!headless)
        info("[overlay] the game's own achievements list and pop-up are %s (%s)", showAchievements ? "on" : "off: show_achievements=1 turns them on",
             showAchievementsArg >= 0 ? "--show-achievements" : settingsName);
    // The timing reports (timing_reports.h), before any thread that writes them starts. Headless runs
    // don't read the file: the flag or the variables turn them on there.
    if (timingArg >= 0 ? timingArg == 1 : file.timingReports)
    {
        timing_reports::turnOn();
        info("[perf] timing reports on (%s): the [perf] lines and [hitch] reports, as BB_PERF=1 BB_CP_TIME=1 BB_GPU_TIME=1",
             timingArg >= 0 ? "--timing-reports" : settingsName);
    }
    mem::init();
    loadImage(image);
    buildFunctionTable();
    kernel::loadXexHeader(xex);
    kernel::patchImports();
    // update:\ is where the console mounts an installed title update: its patched executable looks
    // for the update's own archive there (UPDATE:PatchPackedOutputX360, registered after the disc's)
    kernel::initFileSystem(paths::data() + "/disc", paths::user() + "/cache", paths::user() + "/saves",
                           BB_EXE(std::string(), paths::data() + "/extracted/tu2"));
    if (std::filesystem::is_directory(paths::mods()))
        kernel::setDiscOverlay(paths::mods());
    kernel::initAchievements(paths::user() + "/achievements");
    if (listAchievements)
    {
        kernel::printAchievements();
        return 0;
    }
    if (!overlayPreview.empty())
    {
        uint32_t w = 1920, h = 1080;
        if (size_t at = overlayPreview.rfind('@'); at != std::string::npos)
        {
            std::sscanf(overlayPreview.c_str() + at + 1, "%ux%u", &w, &h);
            overlayPreview.resize(at);
        }
        return overlay::writePreview(overlayPreview.c_str(), w, h, overlayPreviewDetail, overlayPreviewKeyboard, overlayPreviewFriendCode) ? 0 : 1;
    }
    kernel::reportAchievementsToLauncher(); // RecompLauncher, if it started the game (#178)

    // Online play (roadmap phase 12): off unless a session service is named, by --online for this
    // run or by online=1 in the settings, with online_server or else the project's service
    // (settings::kProjectServer). Connected before the game starts, so its first questions about
    // the profile and the link get the answer that holds.
    if (!online::built() && (!onlineServer.empty() || !onlineJoin.empty() || file.online))
    {
        warn("[online] this build has no online play: it was configured with -DBB_ONLINE=OFF (%s asks for it)",
             !onlineServer.empty() || !onlineJoin.empty() ? "a flag" : settingsName);
        onlineServer.clear();
    }
    else if (onlineServer.empty() && file.online)
    {
        onlineServer = file.onlineServer.empty() ? settings::kProjectServer : file.onlineServer;
        const std::string which = file.onlineServer.empty() ? "the project's session service, " + onlineServer : "online_server=" + onlineServer;
        info("[online] online play is on (online=1 in %s): %s", settingsName, which.c_str());
    }
    if (onlineName.empty())
        onlineName = file.onlineName;
    if (onlineKey.empty())
        onlineKey = file.onlineServerKey;
    // The project's key goes with its name only: another server without a key gets none
    if (onlineKey.empty() && settings::isProjectServer(onlineServer))
        onlineKey = settings::kProjectServerKey;

    // The sandbox (#213, sandbox.h): every start, once, at the online socket's opening when online
    // play starts, otherwise just after the online block. socket: online play's, or -1
    bool sandboxDone = false;
    auto lockSandbox = [&](int64_t socket) {
        if (sandboxDone) return;
        sandboxDone = true;
        if (sandboxOff)
        {
            warn("[sandbox] off (--no-sandbox): if the game were taken over, it could do what you can");
            return;
        }
        sandbox::Plan plan;
        plan.read.push_back(paths::data());
        std::error_code ec;
        if (const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec); !ec) plan.read.push_back(exe.parent_path().string());
        if (const char* appDir = std::getenv("APPDIR"); appDir && *appDir) plan.read.push_back(appDir);
        // The player's folder is read only as a whole and written only where the game writes: it
        // holds the installed program (install/), and a file in mods/ replaces the disc's at every later start
        plan.read.push_back(paths::user());
        for (const char* sub : { "/saves", "/cache", "/logs", "/achievements" }) plan.write.push_back(paths::user() + sub);
        plan.write.push_back(paths::screenshots());
        plan.write.push_back(paths::captures());
        const std::filesystem::path settingsFile(paths::settingsFile());
        if (std::filesystem::equivalent(settingsFile.parent_path(), paths::user(), ec))
            plan.writeFiles.push_back(settingsFile.string()); // Windows, --user-dir: written in place
        else
            plan.write.push_back(settingsFile.parent_path().string()); // ~/.config/backbreaker-recomp
        plan.write.push_back(gpu::render::shaderCacheFolder());
        if (!audioDump.empty() && std::ofstream(audioDump, std::ios::app)) // made now, so the file alone can be allowed
            plan.writeFiles.push_back(audioDump);
        if (!fuzzCapture.empty()) plan.outputs.push_back(fuzzCapture.substr(0, fuzzCapture.rfind('@')));
        if (const char* s = std::getenv("RL_SESSION"); s && *s) plan.launcherSocket = s;
        plan.onlineSocket = socket;
        plan.mods = paths::mods();
        plan.abiLimit = sandboxAbi;
        plan.check = sandboxCheck;
        sandbox::lockDown(plan);
    };
    if (!onlineServer.empty())
    {
        online::crash_note::init(paths::user() + "/logs"); // before the sandbox: it may make the folder
        if (!BB_EXE(false, true))
            warn("[online] online play is for the game with Title Update 2 (docs/title-update.md); this is the disc's version: staying offline");
        else if (!mem::guardedAfter())
            warn("[online] no online play: the address space after the game's memory could not be kept inaccessible on this system (see the [mem] line above)");
        else if (hasFiles(paths::mods()))
            // A mod can replace plays, playbooks and other files a match is played from: the two
            // sides would not have the same play behind a number (docs/multiplayer.md)
            warn("[online] no online play with mods: %s holds files. Move them away to play online", paths::mods().c_str());
        else if (std::array<uint8_t, 16> game{};
                 !online::gameTag(game.data(), image, { paths::data() + "/extracted/tu2/PatchPackedOutputX360.pkh",
                                                        paths::data() + "/extracted/tu2/PatchPackedOutputX360.pkd" }))
            warn("[online] no online play: the game's executable or the update's archive (%s/extracted/tu2/PatchPackedOutputX360.pkh, .pkd) "
                 "could not be read to say which game this is", paths::data().c_str());
        else if (online::start({ onlineServer, onlineName, paths::user() + "/online_identity", onlineKey, game,
                                 [&] { lockSandbox(online::socketHandle()); } })) // once the socket is open, before a packet is read
        {
            online::onConnectionChange(kernel::onlineConnectionChanged);
            kernel::offerCrashReport(); // a note the last run left, if it crashed in a match
            // No name chosen yet: the player is asked for one. Headless runs don't read
            // settings.ini, so a name chosen in one isn't written there either.
            if (headless) kernel::startOnlineName(nullptr);
            else kernel::startOnlineName([](const std::string& name) { return settings::chooseOnlineName(name, paths::settingsFile()); });
            if (onlineRecord || file.onlineRecord)
                online::record::start(paths::logs(), game.data());
            if (const size_t at = onlineJoin.find('@'); at != std::string::npos)
            {
                // CODE@SECONDS: as a player does who types the code with the game already running
                const double after = std::atof(onlineJoin.c_str() + at + 1);
                std::thread([code = onlineJoin.substr(0, at), after] {
                    std::this_thread::sleep_for(std::chrono::duration<double>(after));
                    if (code == "ask") kernel::askFriendCode(); // the overlay's panel, as F2 opens it (windowed runs)
                    else kernel::joinByCode(code);
                }).detach();
            }
            else if (!onlineJoin.empty())
                kernel::joinByCode(onlineJoin);
        }
    }

    lockSandbox(-1); // offline, or online play didn't start: the sandbox all the same
    // The runtime's own threads, after the sandbox (startEndSignalWatcher)
    startEndSignalWatcher();
    kernel::startTimeStampThread(); // keeps KeTimeStampBundle current while the game runs
    g_mainThread = kernel::createGuestThread(g_mainCtx, 0x100000);
    gpu::init();
    apu::initXma();
    apu::configureAudio((!headless || audio) && !mute, audioDump); // headless runs are silent unless --audio
    apu::initAudio();

    if (timeout > 0)
        startTimeout(timeout);

    kernel::setTextEntryInteractive(!headless); // the on-screen keyboard is the window's overlay
    if (headless)
    {
        hid::setVirtualPad(true); // keep user 0 connected for headless test runs
        hid::startInputThread();  // real controllers still work, polled on their own thread
        sandbox::windowUp();      // no window to wait for (sandbox.h, step 2)
        runGuestMain(); // no window: the game runs on the process main thread, as before
    }

    vkctx::expectWindow(); // the renderer waits for the window's Vulkan device

    // Windowed: the game runs on its own host thread (large stack: recompiled code recurses on
    // the host stack) and the process main thread drives the window, as SDL expects.
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16 << 20);
    pthread_t guest;
    if (int err = pthread_create(&guest, &attr, guestThreadEntry, nullptr))
        fatal("could not start the guest main thread: %s", strerror(err));
    pthread_attr_destroy(&attr);

    video::run(fullscreen);
    info("window closed - exiting");
    printExitSummary();
    _exit(0);
}
