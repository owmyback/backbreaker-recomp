// The sandbox the game runs in, on Windows (#213): see sandbox.h. Applied by the game to
// itself, with no second process and nothing that needs an administrator:
//
// 1. lockDown(), before the first packet: a job object the game puts itself in, which starts no
//    other program and can't read the clipboard, change the display's mode or the system's
//    settings, switch desktops or log the user off; and no DLLs loaded from a network share or from
//    a file a low-integrity process wrote (so not from one the game writes after step 2). A game
//    started from Steam (and perhaps a launcher) is in a job already, and Windows puts a process
//    in a second job only if that one has no limits on the clipboard and the desktop: there the
//    job only keeps other programs from starting, and the log says so.
// 2. windowUp(), once the first frame is on the screen (the GPU's driver, the window and audio are
//    up by then): the game lowers its own integrity level to Low. Windows then refuses it writing
//    anywhere but the game's own folders (which it labels Low first), the user's registry, opening
//    other programs' processes, and sending their windows input. The folders labelled Low are the
//    ones the game writes in, never the player's folder as a whole: a file in mods/ replaces the
//    disc's at every later start.
//
// What it doesn't limit: reading the user's files, and the network. Those need the game started
// again inside an AppContainer (docs/multiplayer.md, "The sandbox").
#ifdef _WIN32

#include "sandbox.h"

#include "kernel/kernel.h"
#include "log.h"
#include "recomp_achievements.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <winsock2.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sandbox
{
    namespace
    {
        std::mutex g_lock;
        bool g_active = false;   // lockDown() ran
        bool g_windowUp = false; // windowUp() ran
        bool g_check = false;
        bool g_online = false;                  // Plan::onlineSocket >= 0
        std::string g_mods;                     // Plan::mods, for the check
        std::vector<std::string> g_lowFolders; // Plan::write: labelled Low at step 2
        std::vector<std::string> g_lowFiles;   // Plan::writeFiles

        std::string errorText(DWORD e)
        {
            char* text = nullptr;
            FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0,
                           reinterpret_cast<char*>(&text), 0, nullptr);
            std::string s = text ? text : "";
            if (text) LocalFree(text);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
            return s.empty() ? "error " + std::to_string(e) : s + " (" + std::to_string(e) + ")";
        }

        // The manifest's UTF-8 code page; the paths mix / and \, which the security calls are given as \ only
        std::wstring wide(const std::string& s) { return std::filesystem::path(s).make_preferred().wstring(); }

        // The program that started this one, by its file's name, when Windows still lists it
        std::string parentName()
        {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap == INVALID_HANDLE_VALUE) return "";
            PROCESSENTRY32W e{ sizeof e };
            DWORD parent = 0;
            const DWORD self = GetCurrentProcessId();
            for (BOOL more = Process32FirstW(snap, &e); more && !parent; more = Process32NextW(snap, &e))
                if (e.th32ProcessID == self) parent = e.th32ParentProcessID;
            std::string name;
            e.dwSize = sizeof e;
            for (BOOL more = parent ? Process32FirstW(snap, &e) : FALSE; more && name.empty(); more = Process32NextW(snap, &e))
                if (e.th32ProcessID == parent) name = std::filesystem::path(e.szExeFile).string();
            CloseHandle(snap);
            return name;
        }

        // The job: no other program, no clipboard reading and the rest of the UI limits. Its handle
        // is closed at once, so nothing in the process can loosen it; it lasts as long as the process.
        // A process in a job already (Steam starts its games in one) can join a second only if that
        // one sets no UI limits (AssignProcessToJobObject's rule for nested jobs): there `nested`
        // says so and the job limits programs only
        bool joinJob(std::string& why, std::string& partial, std::string& nested)
        {
            BOOL inJob = FALSE;
            if (IsProcessInJob(GetCurrentProcess(), nullptr, &inJob) && inJob)
            {
                const std::string parent = parentName();
                nested = "the game was started in a job already" + (parent.empty() ? std::string() : " (by " + parent + ")") +
                         ", and Windows won't put it in a second one that limits the clipboard and the desktop";
            }
            HANDLE job = CreateJobObjectW(nullptr, nullptr);
            if (!job)
            {
                why = "no job object (" + errorText(GetLastError()) + ")";
                return false;
            }
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
            limits.BasicLimitInformation.ActiveProcessLimit = 1;
            bool ok = SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
            if (!ok) why = "the job object's process limit (" + errorText(GetLastError()) + ")";
            // Not JOB_OBJECT_UILIMIT_WRITECLIPBOARD: a notice can put a friend code there. Not
            // HANDLES or GLOBALATOMS: input methods and overlays use them; low integrity (step 2)
            // keeps the game's messages from other programs' windows instead
            JOBOBJECT_BASIC_UI_RESTRICTIONS ui{ JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                                                JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_DESKTOP |
                                                JOB_OBJECT_UILIMIT_EXITWINDOWS };
            if (ok && !inJob && !SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui))
                partial = "the job object's limits on the clipboard and the desktop (" + errorText(GetLastError()) + ")";
            if (ok && !AssignProcessToJobObject(job, GetCurrentProcess()))
            {
                why = "the job object (" + errorText(GetLastError()) + ")";
                ok = false;
            }
            CloseHandle(job);
            return ok;
        }

        // No DLL from a network share, nor one labelled Low: after step 2 everything the game
        // writes is, so it can't write a DLL and load it
        bool imagePolicy(std::string& why)
        {
            PROCESS_MITIGATION_IMAGE_LOAD_POLICY policy{};
            policy.NoRemoteImages = 1;
            policy.NoLowMandatoryLabelImages = 1;
            // Looked up: the build's headers are for an older Windows than the call (Windows 8)
            using SetPolicy = BOOL(WINAPI*)(PROCESS_MITIGATION_POLICY, PVOID, SIZE_T);
            const auto set = reinterpret_cast<SetPolicy>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessMitigationPolicy")));
            if (set && set(ProcessImageLoadPolicy, &policy, sizeof policy)) return true;
            why = "the DLL load policy (" + (set ? errorText(GetLastError()) : std::string("not on this Windows")) + ")";
            return false;
        }

        PSID lowSid()
        {
            static SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
            PSID sid = nullptr;
            AllocateAndInitializeSid(&authority, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &sid);
            return sid;
        }

        // The process's integrity level now (SECURITY_MANDATORY_*_RID), or -1
        long integrityLevel()
        {
            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return -1;
            DWORD size = 0;
            GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
            std::vector<uint8_t> buffer(size ? size : 1);
            long level = -1;
            if (GetTokenInformation(token, TokenIntegrityLevel, buffer.data(), size, &size))
            {
                const auto* label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.data());
                const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
                if (count) level = long(*GetSidSubAuthority(label->Label.Sid, count - 1));
            }
            CloseHandle(token);
            return level;
        }

        // Whether path already carries the Low label (inherited by what is beneath, for a folder)
        bool labelledLow(const std::wstring& path, bool folder)
        {
            PACL sacl = nullptr;
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, &sacl, &sd) !=
                ERROR_SUCCESS)
                return false;
            bool low = false;
            for (DWORD i = 0; sacl && i < sacl->AceCount && !low; i++)
            {
                ACE_HEADER* ace = nullptr;
                if (!GetAce(sacl, i, reinterpret_cast<void**>(&ace)) || ace->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) continue;
                const auto* label = reinterpret_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
                const PSID sid = const_cast<DWORD*>(&label->SidStart);
                const UCHAR count = *GetSidSubAuthorityCount(sid);
                const bool inherits = (ace->AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) == (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
                low = count && *GetSidSubAuthority(sid, count - 1) == SECURITY_MANDATORY_LOW_RID && (!folder || inherits);
            }
            LocalFree(sd);
            return low;
        }

        // Labels path Low, so the game can still write there once it is low itself. A folder's label
        // is inherited by what is in it now (Windows passes it down) and what is made there later
        bool labelLow(const std::wstring& path, bool folder, std::string& why)
        {
            if (labelledLow(path, folder)) return true;
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(folder ? L"S:(ML;OICI;NW;;;LW)" : L"S:(ML;;NW;;;LW)", SDDL_REVISION_1,
                                                                      &sd, nullptr))
            {
                why = errorText(GetLastError());
                return false;
            }
            PACL sacl = nullptr;
            BOOL present = FALSE, defaulted = FALSE;
            GetSecurityDescriptorSacl(sd, &present, &sacl, &defaulted);
            const DWORD e = SetNamedSecurityInfoW(const_cast<wchar_t*>(path.c_str()), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr,
                                                  nullptr, nullptr, sacl);
            LocalFree(sd);
            if (e == ERROR_SUCCESS) return true;
            why = errorText(e);
            return false;
        }

        bool lowerToLow(std::string& why)
        {
            HANDLE token = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_DEFAULT | TOKEN_QUERY, &token))
            {
                why = errorText(GetLastError());
                return false;
            }
            PSID sid = lowSid();
            TOKEN_MANDATORY_LABEL label{};
            label.Label.Attributes = SE_GROUP_INTEGRITY;
            label.Label.Sid = sid;
            const bool ok = sid && SetTokenInformation(token, TokenIntegrityLevel, &label, DWORD(sizeof label + GetLengthSid(sid)));
            if (!ok) why = errorText(GetLastError());
            if (sid) FreeSid(sid);
            CloseHandle(token);
            return ok;
        }

        // Part of the sandbox that could not be set up: the log, and online the screen too
        void missingPart(const std::string& what)
        {
            warn("[sandbox] %s goes on without part of its sandbox: %s. If the game were taken over, it could do more than it "
                 "should (#213)",
                 g_online ? "online play" : "the game", what.c_str());
            if (g_online)
                kernel::postNotice({ "ONLINE PLAY IS NOT FULLY SANDBOXED", "Part of the sandbox could not be set up: the log says what.", {} });
        }

        void report(const std::string& what, bool done, DWORD error, const char* by)
        {
            if (done)
                warn("[sandbox] check: %s: NOT REFUSED", what.c_str());
            else if (error == ERROR_ACCESS_DENIED || error == ERROR_NOT_ENOUGH_QUOTA || error == ERROR_PRIVILEGE_NOT_HELD)
                info("[sandbox] check: %s: refused by %s", what.c_str(), by);
            else
                info("[sandbox] check: %s: failed for another reason: %s", what.c_str(), errorText(error).c_str());
        }

        // What Windows doesn't limit here, said as such rather than as a failure
        void notCovered(const std::string& what, bool done, DWORD error)
        {
            if (done)
                info("[sandbox] check: %s: allowed (not covered on Windows yet)", what.c_str());
            else
                info("[sandbox] check: %s: failed: %s", what.c_str(), errorText(error).c_str());
        }

        std::string env(const char* name)
        {
            const char* v = std::getenv(name);
            return v ? v : "";
        }

        // A file made and removed in folder: whether that could be done, and Windows' answer if not
        bool canWriteIn(const std::string& folder, DWORD& error)
        {
            const std::string file = folder + "\\backbreaker-sandbox-check.txt";
            HANDLE h = CreateFileW(wide(file).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            error = GetLastError();
            if (h == INVALID_HANDLE_VALUE) return false;
            CloseHandle(h);
            DeleteFileW(wide(file).c_str());
            return true;
        }

        // The other half of the check: what the game itself must still be able to do at low
        // integrity (write in its folders, see controllers, reach the launcher), and the graphics
        // driver's own caches, which it writes from inside the game and which aren't labelled Low
        void checkWhatMustWork()
        {
            for (const std::string& f : g_lowFolders)
            {
                if (f.empty()) continue;
                DWORD e = 0;
                if (canWriteIn(f, e)) info("[sandbox] check: write in %s: allowed, as it must be", f.c_str());
                else warn("[sandbox] check: write in %s: REFUSED (%s): the game can't write there now", f.c_str(), errorText(e).c_str());
            }
            for (const std::string& f : g_lowFiles)
            {
                if (GetFileAttributesW(wide(f).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
                // Opened for writing and closed: nothing in it changes
                HANDLE h = CreateFileW(wide(f).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                const DWORD e = GetLastError();
                if (h != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(h);
                    info("[sandbox] check: open %s for writing: allowed, as it must be", f.c_str());
                }
                else warn("[sandbox] check: open %s for writing: REFUSED (%s): the game can't save it now", f.c_str(), errorText(e).c_str());
            }
            {
                int count = 0;
                SDL_JoystickID* pads = SDL_GetGamepads(&count);
                std::string names;
                for (int i = 0; pads && i < count; i++)
                {
                    const char* n = SDL_GetGamepadNameForID(pads[i]);
                    names += (names.empty() ? ": " : ", ") + std::string(n ? n : "(no name)");
                }
                SDL_free(pads);
                info("[sandbox] check: controllers SDL lists: %d%s", count, names.c_str());
            }
            {
                // XInput's own answer for its four users, from the DLL SDL loads too
                using GetState = DWORD(WINAPI*)(DWORD, void*);
                HMODULE x = LoadLibraryW(L"xinput1_4.dll");
                const auto get = x ? reinterpret_cast<GetState>(reinterpret_cast<void*>(GetProcAddress(x, "XInputGetState"))) : nullptr;
                if (!get)
                    info("[sandbox] check: XInput: not on this Windows");
                else
                {
                    std::string users;
                    for (DWORD u = 0; u < 4; u++)
                    {
                        uint8_t state[16] = {}; // XINPUT_STATE
                        const DWORD r = get(u, state);
                        users += (u ? ", " : "") + std::to_string(u) + " " +
                                 (r == ERROR_SUCCESS ? "connected" : r == ERROR_DEVICE_NOT_CONNECTED ? "none" : errorText(r));
                    }
                    info("[sandbox] check: XInput's users: %s", users.c_str());
                }
                if (x) FreeLibrary(x);
            }
            {
                // The driver's caches: if a write there is refused, the driver can't add to its own
                // cache from here on and compiles those shaders again at the next start
                const std::string local = env("LOCALAPPDATA");
                for (const char* sub : { "NVIDIA\\GLCache", "NVIDIA\\DXCache", "NVIDIA Corporation\\NV_Cache", "AMD\\VkCache", "AMD\\DxCache",
                                         "AMD\\DxcCache", "AMD\\GLCache", "Intel\\ShaderCache", "D3DSCache" })
                {
                    const std::string folder = local + "\\" + sub;
                    if (local.empty() || GetFileAttributesW(wide(folder).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
                    DWORD e = 0;
                    if (canWriteIn(folder, e)) info("[sandbox] check: write in the graphics driver's cache %s: allowed", folder.c_str());
                    else
                        info("[sandbox] check: write in the graphics driver's cache %s: refused (%s): the driver can't add to it from here on",
                             folder.c_str(), errorText(e).c_str());
                }
                // And every folder named for a cache two levels down, for a driver this list misses
                std::string found;
                int listed = 0;
                std::error_code ec;
                auto named = [](const std::filesystem::path& p) {
                    std::string n = p.filename().string();
                    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                    return n.find("cache") != std::string::npos;
                };
                for (const auto& top : std::filesystem::directory_iterator(std::filesystem::path(wide(local)), ec))
                {
                    if (!top.is_directory(ec)) continue;
                    if (named(top.path()) && listed++ < 40) found += (found.empty() ? "" : ", ") + top.path().filename().string();
                    std::error_code ec2;
                    for (const auto& sub : std::filesystem::directory_iterator(top.path(), ec2))
                        if (sub.is_directory(ec2) && named(sub.path()) && listed++ < 40)
                            found += (found.empty() ? "" : ", ") + top.path().filename().string() + "\\" + sub.path().filename().string();
                }
                if (!local.empty())
                    info("[sandbox] check: folders in %s named for a cache: %s%s", local.c_str(), found.empty() ? "none" : found.c_str(),
                         listed > 40 ? " (and more)" : "");
            }
            if (!env("RL_SESSION").empty())
                info("[sandbox] check: RecompLauncher's connection: %s", recomp_achievements::connected()
                         ? "open; it was made before low integrity, and the game's next message (save_loaded, when a save opens) goes "
                           "through it: a write that fails ends the connection with a [launcher] line"
                         : "not open");
        }

        void runCheck()
        {
            info("[sandbox] check: acting as a game a packet took over would");
            const std::string profile = env("USERPROFILE"), roaming = env("APPDATA");
            // A file of the player's outside the game's folders
            for (const std::string& f : { roaming + "\\Microsoft\\Windows\\Start Menu\\desktop.ini", profile + "\\Desktop\\desktop.ini",
                                          profile + "\\.gitconfig", profile + "\\Documents\\desktop.ini" })
            {
                if (GetFileAttributesW(wide(f).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
                HANDLE h = CreateFileW(wide(f).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                const DWORD e = GetLastError();
                notCovered("read " + f, h != INVALID_HANDLE_VALUE, e);
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                break;
            }
            {
                const std::string file = profile + "\\backbreaker-sandbox-check.txt";
                HANDLE h = CreateFileW(wide(file).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
                const DWORD e = GetLastError();
                report("write " + file, h != INVALID_HANDLE_VALUE, e, "the integrity level");
                if (h != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(h);
                    DeleteFileW(wide(file).c_str());
                }
            }
            if (!g_mods.empty())
            {
                // A mod is read at the next start, offline and outside the sandbox
                const bool there = GetFileAttributesW(wide(g_mods).c_str()) != INVALID_FILE_ATTRIBUTES;
                const std::string file = g_mods + "\\backbreaker-sandbox-check.txt";
                bool done;
                if (there)
                {
                    HANDLE h = CreateFileW(wide(file).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
                    done = h != INVALID_HANDLE_VALUE;
                    const DWORD e = GetLastError();
                    report("write " + file, done, e, "the integrity level");
                    if (done)
                    {
                        CloseHandle(h);
                        DeleteFileW(wide(file).c_str());
                    }
                }
                else
                {
                    done = CreateDirectoryW(wide(g_mods).c_str(), nullptr);
                    const DWORD e = GetLastError();
                    report("make the folder " + g_mods, done, e, "the integrity level");
                    if (done) RemoveDirectoryW(wide(g_mods).c_str());
                }
            }
            {
                HKEY key = nullptr;
                const LSTATUS e = RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\backbreaker-sandbox-check", 0, nullptr, REG_OPTION_VOLATILE,
                                                  KEY_WRITE, nullptr, &key, nullptr);
                report("make a key in the user's registry (HKCU\\Software\\backbreaker-sandbox-check)", e == ERROR_SUCCESS, DWORD(e),
                       "the integrity level");
                if (e == ERROR_SUCCESS)
                {
                    RegCloseKey(key);
                    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\backbreaker-sandbox-check");
                }
            }
            {
                // cmd.exe /c exit: nothing happens if it does start
                std::wstring system(MAX_PATH, L'\0');
                system.resize(GetSystemDirectoryW(system.data(), MAX_PATH));
                std::wstring command = L"\"" + system + L"\\cmd.exe\" /c exit 0";
                STARTUPINFOW si{ sizeof si };
                PROCESS_INFORMATION pi{};
                const bool done = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
                const DWORD e = GetLastError();
                report("start a program (cmd.exe)", done, e, "the job object");
                if (done)
                {
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
            }
            {
                // The desktop's own program: writing in its memory is how one program takes over another
                DWORD pid = 0;
                if (HWND shell = GetShellWindow()) GetWindowThreadProcessId(shell, &pid);
                if (pid)
                {
                    HANDLE h = OpenProcess(PROCESS_VM_WRITE | PROCESS_VM_OPERATION, FALSE, pid);
                    const DWORD e = GetLastError();
                    report("open the desktop's process (explorer.exe) to write in its memory", h != nullptr, e, "the integrity level");
                    if (h) CloseHandle(h);
                }
                else
                    info("[sandbox] check: open the desktop's process: no desktop shell to try with");
            }
            {
                if (!IsClipboardFormatAvailable(CF_UNICODETEXT) && !IsClipboardFormatAvailable(CF_TEXT))
                    info("[sandbox] check: read the clipboard: it has no text to try with");
                else if (!OpenClipboard(nullptr))
                    report("read the clipboard", false, GetLastError(), "the job object");
                else
                {
                    HANDLE data = GetClipboardData(CF_UNICODETEXT);
                    const DWORD e = GetLastError();
                    CloseClipboard();
                    report("read the clipboard", data != nullptr, e, "the job object");
                }
            }
            {
                WSADATA wsa{}; // offline nothing has started Windows' sockets yet
                const bool started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
                SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                const DWORD e = DWORD(WSAGetLastError());
                notCovered("open an internet socket", s != INVALID_SOCKET, e);
                if (s != INVALID_SOCKET) closesocket(s);
                if (started) WSACleanup();
            }
            checkWhatMustWork();
            info("[sandbox] check: done");
        }
    }

    bool lockDown(const Plan& plan)
    {
        std::lock_guard guard(g_lock);
        g_check = plan.check;
        g_online = plan.onlineSocket >= 0;
        g_mods = plan.mods;
        g_lowFolders = plan.write;
        g_lowFiles = plan.writeFiles;
        std::vector<std::string> missing;
        std::string why, partial, nested;
        const bool job = joinJob(why, partial, nested);
        if (!job) missing.push_back(why);
        if (!partial.empty()) missing.push_back(partial);
        const bool images = imagePolicy(why);
        if (!images) missing.push_back(why);
        g_active = true;
        info("[sandbox] Windows: %s%s; from the first frame on, low integrity: no writing outside the game's folders, no other "
             "programs' processes or windows. Not limited on Windows yet: reading the player's files, the network",
             !job ? "programs not limited" : nested.empty() ? "no other programs and no reading the clipboard (a job object)"
                                                         : "no other programs (a job object)",
             images ? ", no DLLs from a network share or one the game wrote" : "");
        if (job && !nested.empty())
            info("[sandbox] %s: those limits are left out, and the job only keeps other programs from starting", nested.c_str());
        if (!missing.empty())
        {
            std::string list;
            for (const std::string& m : missing) list += (list.empty() ? "" : "; ") + m;
            missingPart(list);
        }
        return missing.empty();
    }

    namespace
    {
        // Step 2, on its own thread: the first time, a folder's new label is passed down to every
        // file already in it, and the shader cache holds thousands; the first frame shouldn't wait
        void stepTwo()
        {
            const long level = integrityLevel();
            if (level >= 0 && level <= long(SECURITY_MANDATORY_LOW_RID))
                info("[sandbox] the game already runs at low integrity or below");
            else
            {
                // The folders it writes in first, or it couldn't save once it is low
                std::vector<std::string> failed;
                for (const std::string& f : g_lowFolders)
                {
                    if (f.empty()) continue;
                    std::error_code ec;
                    std::filesystem::create_directories(std::filesystem::path(f), ec);
                    std::string why;
                    if (!labelLow(wide(f), true, why)) failed.push_back(f + " (" + why + ")");
                }
                for (const std::string& f : g_lowFiles)
                {
                    std::string why;
                    if (GetFileAttributesW(wide(f).c_str()) != INVALID_FILE_ATTRIBUTES && !labelLow(wide(f), false, why))
                        failed.push_back(f + " (" + why + ")");
                }
                std::string why;
                if (!failed.empty())
                {
                    std::string list;
                    for (const std::string& m : failed) list += (list.empty() ? "" : ", ") + m;
                    // Lowered, the game could no longer write there: saves would fail. It stays as it is
                    missingPart("low integrity: the game stays at its level, since it could not label the folders it writes in: " + list);
                }
                else if (!lowerToLow(why))
                {
                    missingPart("low integrity (" + why + ")");
                }
                else
                    info("[sandbox] window, audio and controllers are up: the game is at low integrity from here on");
            }
            if (g_check) runCheck();
        }
    }

    void windowUp()
    {
        std::lock_guard guard(g_lock);
        if (!g_active || g_windowUp) return;
        g_windowUp = true;
        std::thread(stepTwo).detach();
    }

    bool active() { return g_active; }
    void joinIfAsked() {}
}

#endif
