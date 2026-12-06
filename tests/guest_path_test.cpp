// Tests that a guest path stays inside the host folder its mount stands for (#112):
// runtime/kernel/guest_path.h (the rules), runtime/kernel/files.cpp (every path the file imports
// take) and runtime/kernel/xam_content.cpp (the names of saved content).
//
// The first part is the rules as text, the same on every host, with the Windows cases in it: a
// drive name, a data stream, a device name, a name Windows would change. The second part links the
// real file imports and content calls and tries the paths against folders and links made in a
// temporary directory, with a folder beside the mounts that nothing may read, change or add to.
// No game files:
//
//   X=third_party/XenonRecomp
//   clang++ -std=c++20 -O2 -march=x86-64-v3 -Wall -pthread -I runtime/sdk -I runtime -I $X/XenonUtils -I $X/thirdparty/simde \
//       tests/guest_path_test.cpp runtime/kernel/objects.cpp runtime/kernel/files.cpp runtime/kernel/pack_overlay.cpp \
//       runtime/kernel/xam_content.cpp runtime/memory.cpp -o build/guest_path_test && build/guest_path_test

#include "kernel/guest_path.h"
#include "kernel/kernel.h"
#include "kernel/objects.h"
#include "kernel/import_support.h"
#include "debug/thread_times.h"
#include "recomp_achievements.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace gp = kernel::guest_path;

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
PPC_FUNC(__imp__NtWriteFile);
PPC_FUNC(__imp__NtQueryFullAttributesFile);
PPC_FUNC(__imp__XamContentCreateEx);
PPC_FUNC(__imp__XamContentSetThumbnail);

static int failures = 0, checks = 0;
static void ok(bool good, const std::string& what)
{
    checks++;
    if (!good) failures++, std::printf("FAIL %s\n", what.c_str());
}

constexpr uint32_t kSuccess = 0, kNameNotFound = 0xC0000034, kPathNotFound = 0xC000003A;
constexpr uint32_t kErrorInvalidParameter = 87;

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
static uint32_t attributesFor(const std::string& path)
{
    const uint32_t str = mem::kernelAlloc(8), attr = mem::kernelAlloc(12);
    mem::write16(str, uint16_t(path.size()));
    mem::write16(str + 2, uint16_t(path.size() + 1));
    mem::write32(str + 4, guestText(path));
    mem::write32(attr, 0);
    mem::write32(attr + 4, str);
    mem::write32(attr + 8, 0);
    return attr;
}

constexpr uint32_t kOpen = 1, kOpenIf = 3; // CreateDisposition: open existing, open or create
// NtCreateFile; the handle through `handle`
static uint32_t open(const std::string& path, bool write, uint32_t disposition, uint32_t& handle)
{
    mem::write32(g_scratch, 0);
    const uint32_t status = callArgs(__imp__NtCreateFile, { g_scratch, write ? 0xC0000000u : 0x80000000u, attributesFor(path), g_scratch + 0x10, 0, 0, 1, disposition });
    handle = status == kSuccess ? mem::read32(g_scratch) : 0;
    return status;
}
// Opens for reading and returns what the file holds, or "<status>" in angle brackets
static std::string readAll(const std::string& path)
{
    uint32_t h = 0;
    const uint32_t status = open(path, false, kOpen, h);
    if (status != kSuccess)
    {
        char s[16];
        std::snprintf(s, sizeof s, "<%08X>", status);
        return s;
    }
    const uint32_t buf = mem::kernelAlloc(0x100);
    mem::write64(g_scratch + 0x20, 0);
    callArgs(__imp__NtReadFile, { h, 0, 0, 0, g_scratch + 0x10, buf, 0xFF, g_scratch + 0x20 });
    return std::string((const char*)mem::host(buf), mem::read32(g_scratch + 0x14));
}
// Opens for writing, creating the file if it isn't there, and writes `text`; the open's status
static uint32_t writeAll(const std::string& path, const std::string& text)
{
    uint32_t h = 0;
    const uint32_t status = open(path, true, kOpenIf, h);
    if (status != kSuccess) return status;
    mem::write64(g_scratch + 0x20, 0);
    callArgs(__imp__NtWriteFile, { h, 0, 0, 0, g_scratch + 0x10, guestText(text), uint32_t(text.size()), g_scratch + 0x20 });
    return kSuccess;
}
static uint32_t queryAttributes(const std::string& path)
{
    return callArgs(__imp__NtQueryFullAttributesFile, { attributesFor(path), mem::kernelAlloc(0x38) });
}

static std::string hostText(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
// Every file and folder under `dir`, as one sorted text: to see that nothing was added or changed
static std::string snapshot(const fs::path& dir)
{
    std::vector<std::string> lines;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        lines.push_back(fs::relative(it->path(), dir).string() + (it->is_regular_file() ? " = " + hostText(it->path()) : "/"));
    std::sort(lines.begin(), lines.end());
    std::string all;
    for (auto& l : lines) all += l + "\n";
    return all;
}

// XCONTENT_DATA for a saved game with this file name, in guest memory
static uint32_t contentData(const std::string& fileName)
{
    const uint32_t p = mem::kernelAlloc(0x134);
    mem::write32(p, 1);     // the hard drive
    mem::write32(p + 4, 1); // a saved game
    mem::write16(p + 8, 'T');
    std::memcpy(mem::host(p + 0x108), fileName.data(), std::min<size_t>(fileName.size(), 42));
    return p;
}
// XamContentCreateEx with "create always" (which removes what is there first) under root name "save"
static uint32_t createContent(const std::string& fileName)
{
    static const uint32_t root = guestText("save");
    return callArgs(__imp__XamContentCreateEx, { 0, root, contentData(fileName), 2, 0, 0, 0, 0 });
}

static std::string joined(const std::vector<std::string>& v)
{
    std::string s;
    for (auto& c : v) s += (s.empty() ? "" : "|") + c;
    return s;
}

int main()
{
    // ---- The rules, as text ----
    for (const char* good : { "media", "x.bin", "My Save (1).sav", "a&b", "save.1.dat", ".hidden", "a.b.c", "conx", "com10", "com0", "lpt", "console.txt",
                              "nulls", "auxiliary", "\xC3\x84\xC3\x96", "name with  spaces", "#$%'()-@[]^_`{}~!" })
        ok(gp::validComponent(good), std::string("a file name is accepted: ") + good);
    for (const char* bad : { "", ".", "..", "a/b", "a\\b", "D:", "c:", "file:stream", ":", "a<b", "a>b", "a\"b", "a|b", "a?b", "a*", "*", "name.", "name ", "...",
                             "tab\tname", "nl\nname", "del\x7F", "NUL", "nul", "Nul.txt", "nul.tar.gz", "CON", "con.txt", "con .txt", "PRN", "aux.c", "COM1",
                             "com9.log", "LPT1", "lpt9" })
        ok(!gp::validComponent(bad), std::string("not a file name: \"") + bad + "\"");
    ok(gp::validComponent(std::string(255, 'a')) && !gp::validComponent(std::string(256, 'a')), "a name can be 255 bytes and not 256");
    ok(!gp::validComponent(std::string_view("a\0b", 3)), "a name with a zero byte in it is refused");

    struct { const char* rest; bool valid; const char* parts; } cases[] = {
        { "", true, "" },
        { "\\", true, "" },
        { "\\media\\x.bin", true, "media|x.bin" },
        { "media/x.bin", true, "media|x.bin" },
        { "\\a\\.\\b\\\\c\\", true, "a|b|c" },
        { "\\a\\..\\b", true, "b" },
        { "\\..", true, "" },
        { "\\..\\..\\x", true, "x" },                     // ".." at the root stays at the root
        { "\\media\\..\\..\\..\\x", true, "x" },
        { "\\a\\b\\..\\..\\..\\..\\c\\d", true, "c|d" },
        { "..\\..\\..\\..\\..\\home\\user\\.bashrc", true, "home|user|.bashrc" },
        { "\\D:\\x", false, "" },
        { "\\a\\file:stream", false, "" },
        { "\\NUL", false, "" },
        { "\\saves\\con.txt", false, "" },
        { "\\name.\\x", false, "" },
        { "\\a\\...\\b", false, "" },
        { "\\a\\b \\c", false, "" },
        { "\\a\\*\\c", false, "" },
    };
    for (auto& c : cases)
    {
        std::vector<std::string> parts;
        const bool valid = gp::components(c.rest, parts);
        ok(valid == c.valid && (!valid || joined(parts) == c.parts), std::string("components of \"") + c.rest + "\" (" + joined(parts) + ")");
    }

    // ---- Folders and links ----
    mem::init();
    g_scratch = mem::kernelAlloc(0x40);
    ctx.r1.u64 = mem::kernelAlloc(0x200); // a stack frame for the calls that read arguments from it

    const fs::path root = fs::temp_directory_path() / ("guest_path_test_" + std::to_string(getpid()));
    const fs::path disc = root / "disc", cache = root / "cache", saves = root / "saves", update = root / "update", mods = root / "mods", outside = root / "outside";
    for (const fs::path& d : { disc / "media", cache, saves, update, mods / "media", outside })
        fs::create_directories(d);
    std::ofstream(disc / "media" / "file.txt") << "disc file";
    std::ofstream(disc / "media" / "replaced.txt") << "the disc's";
    std::ofstream(update / "patch.txt") << "update file";
    std::ofstream(mods / "media" / "replaced.txt") << "the mod's";
    std::ofstream(outside / "secret.txt") << "secret";
    std::ofstream(cache / "real.txt") << "cache file";
    kernel::initFileSystem(disc.string(), cache.string(), saves.string(), update.string());
    const std::string outsideBefore = snapshot(outside);
    auto outsideUntouched = [&] { return snapshot(outside) == outsideBefore; };

    // What works has to keep working
    ok(readAll("game:\\media\\file.txt") == "disc file", "a file on the disc reads");
    ok(readAll("GAME:\\MEDIA\\FILE.TXT") == "disc file", "whatever the case of its path");
    ok(readAll("\\Device\\Cdrom0\\media\\file.txt") == "disc file", "by its device path as well");
    ok(readAll("game:\\media\\.\\..\\media\\file.txt") == "disc file", "\".\" and \"..\" inside the mount work");
    ok(readAll("update:\\patch.txt") == "update file", "a file of the update reads");
    ok(readAll("cache:\\real.txt") == "cache file", "a file in the cache reads");
    ok(writeAll("cache:\\new\\made.txt", "made") == kSuccess && hostText(cache / "new" / "made.txt") == "made", "a new file in a new folder of the cache is written");
    ok(queryAttributes("game:\\media\\file.txt") == kSuccess, "a file's attributes are found");

    // ".." does not leave a mount, from any of them
    for (const char* path : { "game:\\..\\outside\\secret.txt", "game:\\media\\..\\..\\..\\outside\\secret.txt", "\\Device\\Cdrom0\\..\\outside\\secret.txt",
                              "update:\\..\\outside\\secret.txt", "cache:\\..\\outside\\secret.txt", "cache:\\..\\..\\..\\..\\..\\..\\..\\..\\etc\\hostname",
                              "game:\\..\\cache\\real.txt" })
    {
        const std::string got = readAll(path);
        ok(got == "<C0000034>", std::string("not found: ") + path + " (" + got + ")");
        ok(queryAttributes(path) == kNameNotFound, std::string("no attributes for ") + path);
    }
    // Written through "..", a file lands inside the mount, at the root ".." stopped at
    ok(writeAll("cache:\\..\\..\\outside\\planted.txt", "planted") == kSuccess, "a write through \"..\" succeeds");
    ok(hostText(cache / "outside" / "planted.txt") == "planted" && outsideUntouched(), "and lands inside the cache's folder, not beside it");

    // A component that isn't a plain name refuses the path, and nothing is made
    {
        const std::string cacheBefore = snapshot(cache);
        for (const char* path : { "cache:\\D:\\x.txt", "cache:\\a:b", "cache:\\file.txt:stream", "cache:\\NUL", "cache:\\con.txt", "cache:\\name.", "cache:\\dir \\x.txt",
                                  "cache:\\a*b", "game:\\media\\file.txt:x" })
        {
            ok(writeAll(path, "x") == kPathNotFound, std::string("refused: ") + path);
            ok(queryAttributes(path) == kNameNotFound, std::string("no attributes for ") + path);
        }
        ok(snapshot(cache) == cacheBefore && outsideUntouched(), "nothing was created for the refused paths");
    }

    // A device whose name only begins like a mount's is not that mount
    ok(readAll("\\Device\\Cdrom0x\\media\\file.txt") == "<C000003A>", "\\Device\\Cdrom0x is no device");

    // Links in a mount's folder: one that leads out of the mount is not followed, for reading or
    // for writing; one that stays inside is
    fs::create_directory_symlink(outside, cache / "out");
    fs::create_symlink(outside / "secret.txt", cache / "secret-link.txt");
    fs::create_directory_symlink(outside, disc / "media" / "out");
    fs::create_directory_symlink(cache / "new", cache / "in");
    ok(readAll("cache:\\out\\secret.txt") == "<C000003A>", "a folder link out of the cache is not read through");
    ok(writeAll("cache:\\out\\planted.txt", "planted") == kPathNotFound, "nor written through");
    ok(readAll("cache:\\secret-link.txt") == "<C000003A>", "a file link out of the cache is not read");
    ok(writeAll("cache:\\secret-link.txt", "overwritten") == kPathNotFound, "nor written");
    ok(readAll("game:\\media\\out\\secret.txt") == "<C000003A>", "a folder link out of the disc is not read through");
    ok(queryAttributes("cache:\\out\\secret.txt") == kNameNotFound, "and has no attributes");
    ok(outsideUntouched(), "the folder beside the mounts is as it was");
    ok(readAll("cache:\\in\\made.txt") == "made", "a link that stays inside the cache is followed");

    // A mount whose own folder is a link (game/ on another drive, say) works: the folder it
    // leads to is the mount
    fs::create_directory_symlink(disc, root / "disc-link");
    kernel::addMount("\\Device\\Linked", (root / "disc-link").string(), false);
    ok(readAll("\\Device\\Linked\\media\\file.txt") == "disc file", "a mount whose folder is a link reads");
    ok(readAll("\\Device\\Linked\\..\\outside\\secret.txt") == "<C0000034>", "and \"..\" doesn't leave it either");

    // The mods folder: a file in it replaces the disc's, ".." still stays in, and a link in it is
    // followed wherever the player pointed it
    kernel::setDiscOverlay(mods.string());
    fs::create_symlink(outside / "secret.txt", mods / "media" / "linked.txt");
    ok(readAll("game:\\media\\replaced.txt") == "the mod's", "a file in the mods folder replaces the disc's");
    ok(readAll("game:\\media\\file.txt") == "disc file", "a file the mods folder doesn't have is the disc's");
    ok(readAll("game:\\..\\outside\\secret.txt") == "<C0000034>" && readAll("game:\\media\\..\\..\\mods\\media\\replaced.txt") == "<C0000034>", "\"..\" doesn't leave the disc or reach the mods folder's parent");
    ok(readAll("game:\\media\\linked.txt") == "secret", "a link the player put in the mods folder is followed");

    // ---- Saved content: its file name becomes a folder that is created, mounted and removed ----
    ok(createContent("save1") == 0 && fs::is_directory(saves / "00000001" / "save1"), "a package with a plain name is created under the saves folder");
    ok(writeAll("save:\\data.bin", "saved") == kSuccess && hostText(saves / "00000001" / "save1" / "data.bin") == "saved", "and written through its mount");
    ok(writeAll("save:\\..\\..\\..\\outside\\planted.txt", "planted") == kSuccess && fs::exists(saves / "00000001" / "save1" / "outside" / "planted.txt") && outsideUntouched(),
       "\"..\" in a package's mount stays in the package");
    {
        const std::string savesBefore = snapshot(saves);
        for (const char* name : { "..", ".", "", "..\\..\\outside", "../outside", "a/b", "D:", "x:y", "NUL", "con.sav", "save.", "save " })
            ok(createContent(name) == kErrorInvalidParameter, std::string("a package named \"") + name + "\" is refused");
        ok(snapshot(saves) == savesBefore && outsideUntouched(), "nothing was created or removed for the refused names");
        // The thumbnail is written beside the package's folder, under the same name
        const uint32_t png = guestText("png");
        callArgs(__imp__XamContentSetThumbnail, { 0, contentData("..\\..\\outside\\secret.txt"), png, 3, 0 });
        callArgs(__imp__XamContentSetThumbnail, { 0, contentData(".."), png, 3, 0 });
        ok(snapshot(saves) == savesBefore && outsideUntouched(), "a thumbnail for a refused name is written nowhere");
    }
    ok(createContent("save1") == 0 && !fs::exists(saves / "00000001" / "save1" / "data.bin"), "\"create always\" still replaces a package");

    std::error_code ec;
    fs::remove_all(root, ec);
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
