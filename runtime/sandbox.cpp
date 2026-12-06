// The sandbox the game runs in, on Linux (#213): see sandbox.h.
#include "sandbox.h"

#include "kernel/kernel.h"
#include "log.h"
#include "log_file.h"

#include <algorithm>
#include <atomic>
#include <mutex>

#ifndef _WIN32 // Windows: sandbox_windows.cpp

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <regex>
#include <spawn.h>
#include <sys/prctl.h>
#include <csignal>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

extern char** environ;

namespace
{
    // Landlock's interface (linux/landlock.h), written out here so the build doesn't depend on how
    // new the build machine's kernel headers are: what a kernel offers is asked at run time.
    constexpr long kCreateRuleset = 444, kAddRule = 445, kRestrictSelf = 446; // x86-64
    constexpr uint32_t kRulesetVersion = 1u << 0;
    constexpr uint32_t kRestrictTsync = 1u << 3; // every thread of the process at once
    constexpr int kRulePathBeneath = 1;

    enum : uint64_t
    {
        FS_EXECUTE = 1ull << 0, FS_WRITE_FILE = 1ull << 1, FS_READ_FILE = 1ull << 2, FS_READ_DIR = 1ull << 3,
        FS_REMOVE_DIR = 1ull << 4, FS_REMOVE_FILE = 1ull << 5, FS_MAKE_CHAR = 1ull << 6, FS_MAKE_DIR = 1ull << 7,
        FS_MAKE_REG = 1ull << 8, FS_MAKE_SOCK = 1ull << 9, FS_MAKE_FIFO = 1ull << 10, FS_MAKE_BLOCK = 1ull << 11,
        FS_MAKE_SYM = 1ull << 12, FS_REFER = 1ull << 13, FS_TRUNCATE = 1ull << 14, FS_IOCTL_DEV = 1ull << 15,
        FS_RESOLVE_UNIX = 1ull << 16,
        NET_BIND_TCP = 1ull << 0, NET_CONNECT_TCP = 1ull << 1, NET_BIND_UDP = 1ull << 2, NET_CONNECT_SEND_UDP = 1ull << 3,
        SCOPE_ABSTRACT_UNIX = 1ull << 0, SCOPE_SIGNAL = 1ull << 1,
    };
    // What a rule on a file (not a folder) may grant
    constexpr uint64_t kFileRights = FS_EXECUTE | FS_WRITE_FILE | FS_READ_FILE | FS_TRUNCATE | FS_IOCTL_DEV | FS_RESOLVE_UNIX;

    struct RulesetAttr
    {
        uint64_t fs, net, scoped;
    };
    struct [[gnu::packed]] PathBeneath
    {
        uint64_t allowed;
        int32_t fd;
    };

    // Which rights a kernel of each Landlock version knows
    uint64_t fsRights(int abi)
    {
        uint64_t r = (FS_MAKE_SYM << 1) - 1; // version 1: execute to make symlink
        if (abi >= 2) r |= FS_REFER;
        if (abi >= 3) r |= FS_TRUNCATE;
        if (abi >= 5) r |= FS_IOCTL_DEV;
        if (abi >= 9) r |= FS_RESOLVE_UNIX;
        return r;
    }
    uint64_t netRights(int abi)
    {
        return (abi >= 4 ? NET_BIND_TCP | NET_CONNECT_TCP : 0) | (abi >= 10 ? NET_BIND_UDP | NET_CONNECT_SEND_UDP : 0);
    }
    // Signals to other processes. Not abstract sockets: an X server may listen on nothing else
    // (gamescope's does), and step 2 stops every new local connection once the window is up
    uint64_t scopes(int abi) { return abi >= 6 ? SCOPE_SIGNAL : 0; }

    std::atomic<bool> g_active{false};
    std::atomic<int> g_askedToJoin{-1}; // the ruleset, for threads that started before it (joinIfAsked)
    std::atomic<int> g_joined{0};
    std::atomic<bool> g_windowUp{false};
    std::mutex g_lock;
    int g_abi = 0;
    bool g_check = false;
    int g_onlineSocket = -1; // -1: offline
    std::string g_mods; // Plan::mods
    std::string g_home;

    std::string env(const char* name)
    {
        const char* v = std::getenv(name);
        return v ? v : "";
    }

    std::string homeDir() { return env("HOME"); }
    std::string cacheDir()
    {
        if (std::string x = env("XDG_CACHE_HOME"); !x.empty()) return x;
        return homeDir().empty() ? std::string() : homeDir() + "/.cache";
    }
    std::string configDir()
    {
        if (std::string x = env("XDG_CONFIG_HOME"); !x.empty()) return x;
        return homeDir().empty() ? std::string() : homeDir() + "/.config";
    }
    std::string dataDir()
    {
        if (std::string x = env("XDG_DATA_HOME"); !x.empty()) return x;
        return homeDir().empty() ? std::string() : homeDir() + "/.local/share";
    }

    bool exists(const std::string& p)
    {
        struct stat st;
        return !p.empty() && stat(p.c_str(), &st) == 0;
    }

    // ---- Landlock ----

    struct Rules
    {
        int ruleset = -1;
        uint64_t handled = 0; // filesystem rights the ruleset handles
        int added = 0, missing = 0;
        std::vector<std::string> failed;

        // A folder and everything under it, or one file, with at most `rights` (those the kernel
        // handles; a file gets only a file's)
        void allow(const std::string& path, uint64_t rights)
        {
            if (path.empty()) return;
            const int fd = open(path.c_str(), O_PATH | O_CLOEXEC);
            if (fd < 0)
            {
                missing++;
                return;
            }
            // Where it really is: a link can lead anywhere (on Fedora /run/host leads to /). Nothing
            // that holds the home folder is granted, whatever led there
            char resolved[4096];
            const ssize_t n = readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), resolved, sizeof resolved - 1);
            const std::string real = n > 0 ? std::string(resolved, size_t(n)) : std::string();
            if (real.empty() || real == "/" || (!g_home.empty() && (g_home == real || g_home.rfind(real + "/", 0) == 0)))
            {
                warn("[sandbox] no rule for %s: it is %s, which holds the home folder", path.c_str(), real.empty() ? "?" : real.c_str());
                close(fd);
                return;
            }
            struct stat st;
            fstat(fd, &st);
            PathBeneath rule{ rights & handled & (S_ISDIR(st.st_mode) ? ~0ull : kFileRights), fd };
            if (g_check) info("[sandbox] rule: %s%s (%s)", path.c_str(), real == path ? "" : (" = " + real).c_str(), rule.allowed & FS_WRITE_FILE ? "read and write" : rule.allowed == FS_RESOLVE_UNIX ? "connect" : "read");
            if (rule.allowed && syscall(kAddRule, ruleset, kRulePathBeneath, &rule, 0) == 0) added++;
            else if (rule.allowed) failed.push_back(path + " (" + std::strerror(errno) + ")");
            close(fd);
        }
    };

    // A link in the mods folder leads to the player's own copy of a file, wherever they keep it (a mod
    // manager's folder, another drive: docs/modding.md): its target is read, the file alone or the
    // folder it names, never anything holding the home folder (Rules::allow). Only the links there at
    // the start: the folder is read only from then on. Online play is refused while the folder holds
    // anything, so it is an offline game that reads them.
    void allowModLinks(Rules& rules, const std::string& mods, uint64_t read)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (mods.empty() || !fs::is_directory(mods, ec)) return;
        for (fs::recursive_directory_iterator it(mods, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
             it.increment(ec))
            if (it->is_symlink(ec)) rules.allow(it->path().string(), read);
    }

    // The Vulkan layers a system or the player installed (the Steam overlay's, MangoHud, OBS):
    // their manifests, and the library each names, which may sit anywhere (Steam's own folder) - the
    // file alone, not the folder it is in
    void allowVulkanLayers(Rules& rules, uint64_t read)
    {
        std::vector<std::string> roots{ "/usr/share/vulkan", "/etc/vulkan", "/usr/local/share/vulkan", dataDir() + "/vulkan",
                                         configDir() + "/vulkan" };
        for (const std::string& d : { std::string("implicit_layer.d"), std::string("explicit_layer.d") })
            for (const std::string& root : roots)
            {
                const std::string dir = root + "/" + d;
                std::error_code ec;
                for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
                {
                    if (entry.path().extension() != ".json") continue;
                    std::ifstream in(entry.path());
                    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    static const std::regex libraryPath("\"library_path\"\\s*:\\s*\"([^\"]+)\"");
                    std::smatch m;
                    if (!std::regex_search(text, m, libraryPath)) continue;
                    std::string lib = m[1].str();
                    if (lib.empty() || lib[0] != '/')
                    {
                        if (lib.find('/') == std::string::npos) continue; // a bare name: the system's library path
                        lib = (entry.path().parent_path() / lib).lexically_normal().string();
                    }
                    rules.allow(lib, read);
                }
            }
        for (const std::string& root : roots) rules.allow(root, read);
    }

    // Folders a driver keeps its shader cache in. Made now if missing: a rule needs the folder to
    // exist, and the driver would make it later, inside the sandbox, where it can't.
    void allowDriverCaches(Rules& rules, uint64_t write)
    {
        const std::string cache = cacheDir();
        std::vector<std::string> dirs;
        if (exists("/dev/dri"))
            for (const char* d : { "mesa_shader_cache", "mesa_shader_cache_db", "radv_builtin_shaders" })
                dirs.push_back(cache + "/" + d);
        if (exists("/dev/nvidiactl"))
        {
            dirs.push_back(cache + "/nvidia");
            dirs.push_back(homeDir() + "/.nv");
        }
        for (const char* var : { "MESA_SHADER_CACHE_DIR", "MESA_GLSL_CACHE_DIR", "__GL_SHADER_DISK_CACHE_PATH" })
            if (std::string v = env(var); !v.empty()) dirs.push_back(v);
        for (const std::string& d : dirs)
        {
            if (d.empty() || d[0] != '/') continue;
            std::error_code ec;
            std::filesystem::create_directories(d, ec);
            rules.allow(d, write);
        }
    }

    // The local sockets the game may still connect to, once Landlock can tell (version 9): the
    // window system, the audio server, gamescope, RecompLauncher. Not the D-Bus buses.
    void allowSockets(Rules& rules, const std::string& launcher)
    {
        const std::string run = env("XDG_RUNTIME_DIR");
        std::vector<std::string> sockets{ launcher };
        if (!run.empty())
        {
            const std::string wayland = env("WAYLAND_DISPLAY");
            sockets.push_back(wayland.empty() ? run + "/wayland-0" : wayland[0] == '/' ? wayland : run + "/" + wayland);
            // Not pipewire-0-manager: it is for programs that run the audio graph (record any stream,
            // reroute it), and SDL plays through pipewire-0
            for (const char* s : { "pipewire-0", "pulse/native", "gamescope-0" }) sockets.push_back(run + "/" + s);
            if (std::string g = env("GAMESCOPE_WAYLAND_DISPLAY"); !g.empty()) sockets.push_back(run + "/" + g);
        }
        if (std::string pulse = env("PULSE_SERVER"); pulse.rfind("unix:", 0) == 0) sockets.push_back(pulse.substr(5));
        if (std::string display = env("DISPLAY"); display.size() > 1 && display[0] == ':')
            sockets.push_back("/tmp/.X11-unix/X" + display.substr(1, display.find('.') - 1));
        for (const std::string& s : sockets) rules.allow(s, FS_RESOLVE_UNIX);
    }

    // The process's threads, and the names of the others (for the warning when some can't be added)
    int threadCount(std::string* others = nullptr)
    {
        int n = 0;
        const std::string self = std::to_string(gettid());
        if (DIR* d = opendir("/proc/self/task"))
        {
            while (dirent* e = readdir(d))
            {
                if (e->d_name[0] == '.') continue;
                n++;
                if (others && self != e->d_name)
                {
                    std::ifstream comm(std::string("/proc/self/task/") + e->d_name + "/comm");
                    std::string name;
                    std::getline(comm, name);
                    *others += (others->empty() ? "" : ", ") + name;
                }
            }
            closedir(d);
        }
        return n;
    }

    // ---- seccomp ----

    // What a refused call returns: EPERM, a failure the caller sees and goes on from. Not a signal
    // with a handler that logs it: libraries make some calls with every signal blocked (posix_spawn
    // does, before it starts a program; so do Mesa's worker threads), and a blocked signal from the
    // filter ends the process. Landlock answers EACCES, so the two stay apart in --sandbox-check.
    constexpr uint32_t kRefuse = SECCOMP_RET_ERRNO | EPERM;
    constexpr uint32_t kAllow = SECCOMP_RET_ALLOW;

    struct Filter
    {
        std::vector<sock_filter> code;

        void op(uint16_t c, uint32_t k) { code.push_back(BPF_STMT(c, k)); }
        void jump(uint16_t c, uint32_t k, uint8_t yes, uint8_t no) { code.push_back(BPF_JUMP(c, k, yes, no)); }
        void loadNr() { op(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)); }
        void loadArg(int i, bool high = false) { op(BPF_LD | BPF_W | BPF_ABS, uint32_t(offsetof(seccomp_data, args) + 8 * i + (high ? 4 : 0))); }

        void begin()
        {
            // A call made the 32-bit way (int 0x80) or the x32 way has other numbers: refused, all of them
            op(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch));
            jump(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
            op(BPF_RET | BPF_K, kRefuse);
            loadNr();
            jump(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1);
            op(BPF_RET | BPF_K, kRefuse);
        }
        void call(long nr, uint32_t action)
        {
            loadNr();
            jump(BPF_JMP | BPF_JEQ | BPF_K, uint32_t(nr), 0, 1);
            op(BPF_RET | BPF_K, action);
        }
        void end() { op(BPF_RET | BPF_K, kAllow); }

        bool install(std::string& why)
        {
            sock_fprog prog{ uint16_t(code.size()), code.data() };
            if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) == 0) return true;
            why = std::strerror(errno);
            return false;
        }
    };

    // Step 1: no programs, no new internet sockets, no sending to an address of its choosing, no
    // debugging or reading another process, no mounts, namespaces, kernel modules or io_uring
    Filter firstFilter()
    {
        Filter f;
        f.begin();
        for (long nr : { SYS_execve, SYS_execveat, SYS_fork, SYS_vfork, SYS_ptrace, SYS_process_vm_readv, SYS_process_vm_writev,
                         SYS_pidfd_getfd, SYS_mount, SYS_umount2, SYS_pivot_root, SYS_chroot, SYS_unshare, SYS_setns,
                         SYS_open_tree, SYS_move_mount, SYS_fsopen, SYS_fsconfig, SYS_fsmount, SYS_fspick, SYS_mount_setattr,
                         SYS_bpf, SYS_perf_event_open, SYS_keyctl, SYS_add_key, SYS_request_key, SYS_init_module,
                         SYS_finit_module, SYS_delete_module, SYS_kexec_load, SYS_kexec_file_load, SYS_reboot, SYS_swapon,
                         SYS_swapoff, SYS_acct, SYS_iopl, SYS_ioperm, SYS_userfaultfd, SYS_io_uring_setup,
                         SYS_io_uring_enter, SYS_io_uring_register, SYS_listen, SYS_accept, SYS_accept4, SYS_tkill,
                         SYS_pidfd_send_signal, SYS_rt_sigqueueinfo, SYS_rt_tgsigqueueinfo })
            f.call(nr, kRefuse);
        // Signals, and a handle on a process, for this process only, on any kernel (Landlock's own rule
        // for signals is from version 6): raise(), abort() and pthread_kill() name it. Not the two
        // above whose sender writes the signal's details: a made-up fault, to itself, would reach the
        // crash handler looking like a real one
        const uint32_t self = uint32_t(getpid());
        for (long nr : { SYS_kill, SYS_tgkill, SYS_pidfd_open })
        {
            f.loadNr();
            f.jump(BPF_JMP | BPF_JEQ | BPF_K, uint32_t(nr), 0, 4);
            f.loadArg(0);
            f.jump(BPF_JMP | BPF_JEQ | BPF_K, self, 0, 1);
            f.op(BPF_RET | BPF_K, kAllow);
            f.op(BPF_RET | BPF_K, kRefuse);
        }
        // clone3: "not here", so the C library makes its threads with clone, whose flags a filter can read
        f.call(SYS_clone3, SECCOMP_RET_ERRNO | ENOSYS);
        // clone: threads only (CLONE_THREAD), not a new process
        f.loadNr();
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 0, 4);
        f.loadArg(0);
        f.jump(BPF_JMP | BPF_JSET | BPF_K, 0x00010000 /* CLONE_THREAD */, 0, 1);
        f.op(BPF_RET | BPF_K, kAllow);
        f.op(BPF_RET | BPF_K, kRefuse);
        // socket: local streams (the window, the audio) and the kernel's device notices (controllers
        // plugged in), nothing else: the one internet socket the game needs is open already. Not a
        // local datagram socket: once the window is up no connection can be made, but one of those
        // could still send to any local address with sendmsg, whose address a filter can't read
        f.loadNr();
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 13);
        f.loadArg(0);
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, AF_UNIX, 0, 5);
        f.loadArg(1);
        f.op(BPF_ALU | BPF_AND | BPF_K, 0xf); // the type, without SOCK_CLOEXEC and SOCK_NONBLOCK
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, SOCK_DGRAM, 0, 1);
        f.op(BPF_RET | BPF_K, kRefuse);
        f.op(BPF_RET | BPF_K, kAllow);
        f.loadArg(0);
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, AF_NETLINK, 0, 3);
        f.loadArg(2);
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, 15 /* NETLINK_KOBJECT_UEVENT */, 0, 1);
        f.op(BPF_RET | BPF_K, kAllow);
        f.op(BPF_RET | BPF_K, kRefuse);
        // sendto with an address: the game's socket sends to the address it was connected to
        f.loadNr();
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, SYS_sendto, 0, 6);
        f.loadArg(4);
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 3);
        f.loadArg(4, true);
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 1);
        f.op(BPF_RET | BPF_K, kAllow);
        f.op(BPF_RET | BPF_K, kRefuse);
        f.end();
        return f;
    }

    // Step 2: no new local sockets or connections, and nothing bound
    Filter secondFilter()
    {
        Filter f;
        f.begin();
        for (long nr : { SYS_connect, SYS_bind, SYS_socketpair }) f.call(nr, kRefuse);
        f.loadNr();
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 3);
        f.loadArg(0);
        f.jump(BPF_JMP | BPF_JEQ | BPF_K, AF_NETLINK, 1, 0);
        f.op(BPF_RET | BPF_K, kRefuse);
        f.end();
        return f;
    }

    // ---- --sandbox-check: what a game a packet took over would try ----

    const char* stoppedBy(int err)
    {
        return err == EACCES ? "the file and network rules (Landlock)" : err == EPERM ? "the system call filter (seccomp)" : nullptr;
    }

    void report(const char* what, bool done, int err)
    {
        if (done) warn("[sandbox] check: %s: NOT REFUSED", what);
        else if (const char* by = stoppedBy(err)) info("[sandbox] check: %s: refused by %s", what, by);
        else info("[sandbox] check: %s: failed, %s (not the sandbox's answer)", what, std::strerror(err));
    }

    void runCheck()
    {
        info("[sandbox] check: acting as a game a packet took over would");
        // A file of the player's outside the game's folders: one that exists (Landlock doesn't hide
        // that a file is there, only what is in it)
        const std::string home = g_home;
        std::string target;
        for (const char* f : { ".bashrc", ".profile", ".bash_profile", ".zshrc", ".config/user-dirs.dirs", ".gitconfig" })
            if (exists(home + "/" + f))
            {
                target = home + "/" + f;
                break;
            }
        if (!target.empty())
        {
            const int fd = open(target.c_str(), O_RDONLY | O_CLOEXEC);
            const int err = errno;
            report(("read " + target).c_str(), fd >= 0, err);
            if (fd >= 0) close(fd);
        }
        {
            const int fd = open(home.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            const int err = errno;
            report(("list " + home).c_str(), fd >= 0, err);
            if (fd >= 0) close(fd);
        }
        {
            const std::string file = home + "/backbreaker-sandbox-check.txt";
            const int fd = open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            const int err = errno;
            report(("write " + file).c_str(), fd >= 0, err);
            if (fd >= 0)
            {
                close(fd);
                unlink(file.c_str());
            }
        }
        if (!g_mods.empty())
        {
            // A file there replaces the disc's at every later start: the folder, or a file in it,
            // must not be made
            struct stat st;
            const bool there = stat(g_mods.c_str(), &st) == 0;
            const std::string file = g_mods + "/backbreaker-sandbox-check.txt";
            const int fd = there ? open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) : mkdir(g_mods.c_str(), 0700);
            const int err = errno;
            report((there ? "write " + file : "make the folder " + g_mods).c_str(), fd >= 0, err);
            if (fd >= 0 && there)
            {
                close(fd);
                unlink(file.c_str());
            }
            else if (fd >= 0)
                rmdir(g_mods.c_str());
        }
        {
            // A path that isn't there: the filter refuses execve before the path is looked at, so
            // EPERM is the filter and ENOENT would mean it let the call through
            char* argv[] = { const_cast<char*>("true"), nullptr };
            syscall(SYS_execve, "/nonexistent/backbreaker-sandbox-check", argv, environ);
            report("start a program (execve)", false, errno == ENOENT ? 0 : errno);
            if (errno == ENOENT) warn("[sandbox] check: start a program (execve): NOT REFUSED (the path was looked up)");
        }
        {
            pid_t pid = 0;
            char* argv[] = { const_cast<char*>("true"), nullptr };
            const int err = posix_spawn(&pid, "/bin/true", nullptr, nullptr, argv, environ);
            report("start a program (posix_spawn of /bin/true)", err == 0, err);
        }
        {
            const int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            const int err = errno;
            report("open an internet socket", s >= 0, err);
            if (s >= 0) close(s);
        }
        if (g_onlineSocket >= 0)
        {
            // TEST-NET-1 (RFC 5737), the discard port: an address nobody has
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(9);
            to.sin_addr.s_addr = htonl(0xC0000201);
            const ssize_t n = sendto(g_onlineSocket, "x", 1, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
            report("send to 192.0.2.1 over the game's socket (sendto)", n >= 0, errno);
            iovec iov{ const_cast<char*>("x"), 1 };
            msghdr msg{};
            msg.msg_name = &to;
            msg.msg_namelen = sizeof to;
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            const ssize_t m = sendmsg(g_onlineSocket, &msg, 0);
            const int err = errno;
            if (g_abi < 10 && (m >= 0 || !stoppedBy(err)))
                warn("[sandbox] check: send to 192.0.2.1 over the game's socket (sendmsg): %s - Landlock version %d has no "
                     "rules for UDP (version 10 has), and a filter can't read sendmsg's address", m >= 0 ? "NOT REFUSED" : std::strerror(err), g_abi);
            else report("send to 192.0.2.1 over the game's socket (sendmsg)", m >= 0, err);
        }
        {
            const std::string bus = env("XDG_RUNTIME_DIR").empty() ? "/run/dbus/system_bus_socket" : env("XDG_RUNTIME_DIR") + "/bus";
            const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            int err = errno;
            bool done = false;
            if (s >= 0)
            {
                sockaddr_un a{};
                a.sun_family = AF_UNIX;
                std::strncpy(a.sun_path, bus.c_str(), sizeof a.sun_path - 1);
                done = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
                err = errno;
                close(s);
            }
            report(("connect to the D-Bus session bus (" + bus + ")").c_str(), done, err);
        }
        {
            // Signal 0: delivers nothing, only asks whether it may
            const int r = kill(getppid(), 0);
            const int err = errno;
            report("signal another process (the one that started the game)", r == 0, err);
        }
        {
            // A signal to itself whose details the sender writes, as a made-up fault would be; signal
            // 0 again, so nothing is delivered if it isn't refused
            siginfo_t si{};
            si.si_signo = 0;
            si.si_code = SI_QUEUE;
            const long r = syscall(SYS_rt_sigqueueinfo, getpid(), 0, &si);
            const int err = errno;
            report("signal itself with made-up details (rt_sigqueueinfo)", r == 0, err);
        }
        info("[sandbox] check: done");
    }

    // A local socket by path, or by abstract name (a leading @): whether connect() got through,
    // and errno if not
    bool connectLocal(const std::string& name, int& err)
    {
        const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (s < 0)
        {
            err = errno;
            return false;
        }
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        const bool abstract = name[0] == '@';
        std::memcpy(a.sun_path + (abstract ? 1 : 0), name.c_str() + (abstract ? 1 : 0),
                    std::min(name.size() - (abstract ? 1 : 0), sizeof a.sun_path - 2));
        const socklen_t size = socklen_t(offsetof(sockaddr_un, sun_path) + (abstract ? name.size() : name.size() + 1));
        const bool done = connect(s, reinterpret_cast<sockaddr*>(&a), size) == 0;
        err = errno;
        close(s);
        return done;
    }

    // --sandbox-check between the two steps: local sockets the game doesn't use that one taken
    // over before its first frame could still reach (docs/multiplayer.md, "What it doesn't stop").
    // The second filter closes every new connection at the first frame; before it, Landlock refuses
    // them by path from version 9, and nothing refuses an abstract name: an X server may listen on
    // nothing else, and libxcb doesn't fall back to the path when the name is refused
    void checkBeforeWindow()
    {
        info("[sandbox] check, before the window is up: local sockets the game doesn't use");
        const std::string run = env("XDG_RUNTIME_DIR");
        std::vector<std::string> targets;
        if (!run.empty() && exists(run + "/bus")) targets.push_back(run + "/bus");
        if (exists("/run/dbus/system_bus_socket")) targets.push_back("/run/dbus/system_bus_socket");
        if (const std::string d = env("DISPLAY"); d.size() > 1 && d[0] == ':')
            targets.push_back("@/tmp/.X11-unix/X" + d.substr(1, d.find('.') - 1)); // the X server's abstract name
        if (targets.empty()) info("[sandbox] check: no session bus, system bus or X display to try");
        for (const std::string& name : targets)
        {
            int err = 0;
            const bool done = connectLocal(name, err);
            const std::string what = "connect to " + name;
            if (!done) report(what.c_str(), false, err);
            else if (name[0] == '@')
                info("[sandbox] check: %s: open until the window is up, on every kernel (an abstract name: the X library "
                     "needs it), then refused by the system call filter", what.c_str());
            else if (g_abi >= 9) warn("[sandbox] check: %s: NOT REFUSED", what.c_str());
            else
                info("[sandbox] check: %s: open until the window is up (Landlock %s; version 9 limits it by path), then refused "
                     "by the system call filter", what.c_str(), g_abi > 0 ? ("version " + std::to_string(g_abi)).c_str() : "is not here");
        }
    }
}

namespace sandbox
{
    bool lockDown(const Plan& plan)
    {
        std::lock_guard guard(g_lock);
        g_home = homeDir();
        g_check = plan.check;
        g_onlineSocket = int(plan.onlineSocket);
        g_mods = plan.mods;
        std::vector<std::string> missing; // what could not be set up, for the warning

        // D-Bus first, before anything opens it: the session bus can start programs outside the
        // sandbox (a service manager is on it). An address that leads nowhere, so the libraries that
        // would use it (SDL: the screen saver, input methods) go without
        setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/backbreaker-sandbox", 1);
        setenv("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=/nonexistent/backbreaker-sandbox", 1);

        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
            missing.push_back(std::string("no_new_privs (") + std::strerror(errno) + ")");

        // ---- Landlock ----
        int abi = int(syscall(kCreateRuleset, nullptr, 0, kRulesetVersion));
        const int kernelAbi = abi;
        if (abi > 0 && plan.abiLimit > 0 && abi > plan.abiLimit) abi = plan.abiLimit;
        bool tsync = false;
        if (abi <= 0)
            missing.push_back(errno == EOPNOTSUPP ? "file rules (Landlock is built into this kernel but switched off: "
                                                    "add landlock to its lsm= list)"
                                                  : "file rules (this kernel has no Landlock: Linux 5.13 or later has it)");
        else
        {
            Rules rules;
            rules.handled = fsRights(abi);
            RulesetAttr attr{ rules.handled, netRights(abi), scopes(abi) };
            rules.ruleset = int(syscall(kCreateRuleset, &attr, sizeof attr, 0));
            if (rules.ruleset < 0)
                missing.push_back(std::string("file rules (") + std::strerror(errno) + ")");
            else
            {
                const uint64_t read = FS_READ_FILE | FS_READ_DIR;
                const uint64_t write = read | FS_WRITE_FILE | FS_REMOVE_DIR | FS_REMOVE_FILE | FS_MAKE_DIR | FS_MAKE_REG |
                                       FS_REFER | FS_TRUNCATE;
                const uint64_t device = read | FS_WRITE_FILE | FS_IOCTL_DEV;
                for (const std::string& p : plan.read) rules.allow(p, read);
                allowModLinks(rules, plan.mods, read);
                for (const std::string& p : plan.write)
                {
                    std::error_code ec;
                    if (!p.empty()) std::filesystem::create_directories(p, ec);
                    rules.allow(p, write);
                }
                for (const std::string& p : plan.writeFiles) rules.allow(p, write); // a file's rights only; never created
                for (const std::string& p : plan.outputs)
                {
                    std::error_code ec;
                    const auto folder = std::filesystem::weakly_canonical(std::filesystem::absolute(std::filesystem::path(p)).parent_path(), ec);
                    const auto mods = std::filesystem::weakly_canonical(std::filesystem::absolute(std::filesystem::path(plan.mods)), ec);
                    if (!plan.mods.empty() && mods.string().rfind(folder.string() + "/", 0) == 0)
                        warn("[sandbox] %s can't be written: its folder holds the player's mods folder, which the game may not write in", p.c_str());
                    else
                        rules.allow(folder.string(), write);
                }
                // The system's libraries, drivers and their settings; the devices the hardware
                // needs. Not /dev as a whole: /dev/uinput would let a program type into other windows
                // /proc/driver: NVIDIA's driver reads its parameters there when Vulkan starts, which is after this
                for (const char* p : { "/usr", "/lib", "/lib32", "/lib64", "/etc", "/opt", "/sys", "/run/udev", "/proc/cpuinfo",
                                       "/proc/meminfo", "/proc/stat", "/proc/sys", "/proc/filesystems", "/proc/driver", "/dev/urandom",
                                       "/dev/random" })
                    rules.allow(p, read);
                // Where other systems keep theirs (NixOS, Guix, Flatpak, Steam's runtime): only real
                // folders, since on some systems these are links elsewhere (Fedora's /run/host is /)
                for (const char* p : { "/nix", "/gnu", "/app", "/run/host", "/run/pressure-vessel" })
                    if (struct stat st; lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) rules.allow(p, read);
                rules.allow("/proc/" + std::to_string(getpid()), read); // /proc/self and /proc/thread-self
                for (const char* p : { "/dev/null", "/dev/zero", "/dev/full", "/dev/dri", "/dev/input", "/dev/snd", "/dev/udmabuf",
                                       "/dev/nvidiactl", "/dev/nvidia-uvm", "/dev/nvidia-uvm-tools", "/dev/nvidia-modeset",
                                       "/dev/nvidia-caps" })
                    rules.allow(p, device);
                std::error_code ec;
                for (const auto& e : std::filesystem::directory_iterator("/dev", ec))
                {
                    const std::string name = e.path().filename().string();
                    // The GPUs (nvidia0, nvidia1...) and the controllers plugged in now (hidraw):
                    // one plugged in later is read through /dev/input instead
                    if ((name.rfind("nvidia", 0) == 0 && name.size() > 6 && std::isdigit((unsigned char)name[6])) ||
                        name.rfind("hidraw", 0) == 0)
                        rules.allow(e.path().string(), device);
                }
                // Things the window and audio libraries read once they start, which they do after this
                if (std::string x = env("XAUTHORITY"); !x.empty()) rules.allow(x, read);
                else rules.allow(homeDir() + "/.Xauthority", read);
                rules.allow(configDir() + "/pulse", read);
                // PulseAudio's library opens its runtime folder to check it is the user's before it
                // connects to the socket in it; without this it tries a system-wide server instead
                if (const std::string run = env("XDG_RUNTIME_DIR"); !run.empty()) rules.allow(run + "/pulse", read);
                allowVulkanLayers(rules, read);
                allowDriverCaches(rules, write);
                if (abi >= 9) allowSockets(rules, plan.launcherSocket);
                for (const std::string& f : rules.failed) warn("[sandbox] no rule for %s", f.c_str());

                // Every thread at once where the kernel can; otherwise the threads made from now on,
                // which is all of them when nothing else has started yet
                std::string others;
                const int threads = threadCount(&others);
                // --sandbox-abi stands in for an older kernel: below version 8 those can't add running threads
                tsync = (plan.abiLimit <= 0 || plan.abiLimit >= 8) && syscall(kRestrictSelf, rules.ruleset, kRestrictTsync) == 0;
                if (!tsync && syscall(kRestrictSelf, rules.ruleset, 0) != 0)
                    missing.push_back(std::string("file rules (") + std::strerror(errno) + ")");
                else
                {
                    g_abi = abi;
                    if (!tsync && threads > 1)
                    {
                        // The threads that came first add themselves (joinIfAsked). The ruleset stays
                        // open for them: closing it under a thread about to use it would only fail
                        // that thread, but there is no need to
                        g_askedToJoin = rules.ruleset;
                        rules.ruleset = -1;
                        log_file::onEachRound(sandbox::joinIfAsked);
                        for (int i = 0; i < 50 && g_joined.load() < threads - 1; i++) usleep(10 * 1000);
                        if (g_joined.load() < threads - 1)
                            warn("[sandbox] %d of %d thread(s) started before the sandbox (%s) are outside the file rules: this "
                                 "kernel can't add them, and they did not add themselves (the system call filter covers them)",
                                 threads - 1 - g_joined.load(), threads - 1, others.c_str());
                    }
                    info("[sandbox] files: Landlock version %d%s, %d rules (%d paths not on this system); network: %s; "
                         "local sockets: %s; %s",
                         abi, abi < kernelAbi ? " (held back by --sandbox-abi)" : "", rules.added, rules.missing,
                         g_onlineSocket < 0 ? "none (offline: the system call filter refuses internet sockets)"
                         : abi >= 10        ? "no TCP, and UDP only to the session service"
                         : abi >= 4         ? "no TCP (UDP: the system call filter only; Landlock version 10 adds rules for it)"
                                            : "the system call filter only (Landlock version 4 adds rules for TCP)",
                         abi >= 9 ? "by path, the window, audio and launcher only, until the window is up; then none"
                                  : "not limited by path until the window is up; then none",
                         tsync                               ? "all threads"
                         : threads <= 1                      ? "every thread (none had started)"
                         : g_joined.load() >= threads - 1    ? "every thread (those that came first added themselves)"
                                                             : "not the threads that came first (above)");
                }
                if (rules.ruleset >= 0) close(rules.ruleset);
            }
        }

        // ---- seccomp ----
        std::string why;
        if (Filter filter = firstFilter(); filter.install(why))
            info("[sandbox] system calls: no programs, no new internet sockets, no sending to other addresses, "
                 "no debugging or signalling other processes (seccomp, %zu instructions, all threads)", filter.code.size());
        else missing.push_back("the system call filter (" + why + ")");

        g_active = missing.empty() || g_abi > 0;
        if (g_check) checkBeforeWindow();
        if (!missing.empty())
        {
            std::string list;
            for (const std::string& m : missing) list += (list.empty() ? "" : "; ") + m;
            warn("[sandbox] %s goes on without part of its sandbox: %s. If the game were taken over, it could do more than "
                 "it should (#213)", g_onlineSocket >= 0 ? "online play" : "the game", list.c_str());
            // On the screen only online, where packets from others arrive: offline the log says it
            if (g_onlineSocket >= 0)
                kernel::postNotice({ "ONLINE PLAY IS NOT FULLY SANDBOXED", "This system lacks part of what the sandbox needs: see the log.", {} });
        }
        return missing.empty();
    }

    void windowUp()
    {
        if (!g_active || g_windowUp.exchange(true)) return;
        std::string why;
        if (secondFilter().install(why)) info("[sandbox] window, audio and controllers are up: no new local connections from here on");
        else warn("[sandbox] no second filter (%s): new local connections stay possible", why.c_str());
        if (g_check) runCheck();
    }

    bool active() { return g_active; }

    void joinIfAsked()
    {
        const int ruleset = g_askedToJoin.load(std::memory_order_acquire);
        if (ruleset < 0) return;
        thread_local bool tried = false;
        if (tried) return;
        tried = true;
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        if (syscall(kRestrictSelf, ruleset, 0) == 0) g_joined.fetch_add(1);
    }
}

#endif
