// Tests runtime/settings.cpp (issues #9, #115, #89): reading and writing game/settings.ini.
//
// What is checked, through real files in a temporary directory:
//   - no file: the defaults (1280x720, no position, windowed, scale 1, 60 fps)
//   - a file written by a build before #115 (no resolution_scale key): scale 1, the rest kept; and
//     one from before #89 (no fps key): 60 fps
//   - save then load gives back every key, resolution_scale included - the window writes the file
//     when it closes, and must not drop the scale
//   - hand-edited lines: spaces around the key and value, CRLF line ends, only the one key
//   - resolution_scale out of range or not a number: the nearest valid value (or 1)
//   - fps: 30 or 60, anything else the default (60)
//   - anisotropy: 1-16, default 16; out of range the nearest, not a number the default
//   - native_720p: 0 or 1, default 1; anything else the default
//   - skip_intro: 0 or 1, default 0; anything else the default
//   - timing_reports: 0 or 1, default 0; anything else the default
//   - show_achievements: 0 or 1, default 0; anything else the default
//   - memory_export: auto, import or staging, default auto; anything else the default
//   - online: 0 or 1, default 0; online_name: 1 to 15 printable ASCII characters or none;
//     online_server: a host name or address with an optional port or none; anything else is
//     dropped, and none of the three can smuggle a second line into the file when it is saved;
//     online_record: 0 or 1, default 0; anything else the default
//   - the project's session service: its name and key are valid settings values, a saved file
//     keeps an empty server empty (so a release that moves the service moves every game), and
//     isProjectServer knows its name only (either case, with or without the default port)
//   - a file that can't be written: save returns false
//
// No game files. Build and run: docs/testing.md / .github/workflows/ci.yml
//   clang++ -std=c++20 -Wall -Wextra -O2 -I runtime tests/settings_test.cpp runtime/settings.cpp -o build/settings_test

#include "../runtime/settings.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

static int failures = 0, checks = 0;

static void ok(bool good, const char* what)
{
    checks++;
    if (!good) failures++, printf("FAIL %s\n", what);
}

static std::string g_dir;

static std::string write(const char* name, const char* text)
{
    std::string path = g_dir + "/" + name;
    FILE* f = fopen(path.c_str(), "wb");
    fputs(text, f);
    fclose(f);
    return path;
}

static uint32_t scaleOf(const char* name, const char* text) { return settings::load(write(name, text)).resolutionScale; }
static uint32_t fpsOf(const char* name, const char* text) { return settings::load(write(name, text)).fps; }
static uint32_t anisoOf(const char* name, const char* text) { return settings::load(write(name, text)).anisotropy; }
static bool nativeOf(const char* name, const char* text) { return settings::load(write(name, text)).native720p; }
static bool skipOf(const char* name, const char* text) { return settings::load(write(name, text)).skipIntro; }
static bool timingOf(const char* name, const char* text) { return settings::load(write(name, text)).timingReports; }
static bool achievementsOf(const char* name, const char* text) { return settings::load(write(name, text)).showAchievements; }
static settings::MemoryExport exportOf(const char* name, const char* text) { return settings::load(write(name, text)).memoryExport; }

int main()
{
    std::string tmpl = (std::filesystem::temp_directory_path() / "settings_test_XXXXXX").string();
    if (!mkdtemp(tmpl.data())) { perror("mkdtemp"); return 1; }
    g_dir = tmpl;

    {
        settings::Settings s = settings::load(g_dir + "/missing.ini");
        ok(s.width == 1280 && s.height == 720, "no file: 1280x720");
        ok(!s.hasPosition && !s.fullscreen, "no file: no position, windowed");
        ok(s.resolutionScale == 1, "no file: scale 1");
        ok(s.fps == 60, "no file: 60 fps");
        ok(s.anisotropy == 16, "no file: anisotropy 16");
        ok(s.native720p, "no file: native 720p");
        ok(!s.skipIntro, "no file: boot logos shown");
    }
    {
        // exactly what the presenter wrote before #115
        settings::Settings s = settings::load(write("old.ini", "width=2560\nheight=1362\nx=0\ny=0\nfullscreen=0\n"));
        ok(s.width == 2560 && s.height == 1362, "old file: window size kept");
        ok(s.hasPosition && s.x == 0 && s.y == 0, "old file: position kept");
        ok(s.resolutionScale == 1, "old file: scale 1");
        ok(s.fps == 60, "old file: 60 fps");
    }
    {
        settings::Settings a;
        a.width = 1920; a.height = 1080; a.x = 40; a.y = 30; a.hasPosition = true;
        a.fullscreen = true; a.resolutionScale = 3; a.fps = 30; a.anisotropy = 4;
        a.fullscreen = true; a.resolutionScale = 3; a.fps = 30; a.native720p = false; a.skipIntro = true;
        std::string path = g_dir + "/roundtrip.ini";
        ok(settings::save(a, path), "save succeeds");
        settings::Settings b = settings::load(path);
        ok(b.width == 1920 && b.height == 1080 && b.x == 40 && b.y == 30 && b.hasPosition, "round trip: window");
        ok(b.fullscreen, "round trip: fullscreen");
        ok(b.resolutionScale == 3, "round trip: resolution_scale kept");
        ok(b.fps == 30, "round trip: fps kept");
        ok(b.anisotropy == 4, "round trip: anisotropy kept");
        ok(!b.native720p, "round trip: native_720p=0 kept");
        ok(b.skipIntro, "round trip: skip_intro=1 kept");
        // and again: a second close of the window writes the same file
        ok(settings::save(b, path) && settings::load(path).resolutionScale == 3, "second save keeps the scale");
        ok(settings::load(path).fps == 30, "second save keeps fps");
    }
    {
        settings::Settings s = settings::load(write("only.ini", "resolution_scale=2\n"));
        ok(s.resolutionScale == 2, "only the key: scale 2");
        ok(s.width == 1280 && s.height == 720 && !s.hasPosition, "only the key: window defaults");
    }
    ok(scaleOf("spaces.ini", "  resolution_scale = 2  \n") == 2, "spaces around key and value");
    ok(scaleOf("crlf.ini", "width=1280\r\nresolution_scale=4\r\n") == 4, "CRLF line ends");
    ok(scaleOf("noeol.ini", "resolution_scale=2") == 2, "no newline at the end");
    ok(scaleOf("high.ini", "resolution_scale=9\n") == 4, "9 -> 4");
    ok(scaleOf("zero.ini", "resolution_scale=0\n") == 1, "0 -> 1");
    ok(scaleOf("negative.ini", "resolution_scale=-2\n") == 1, "-2 -> 1");
    ok(scaleOf("word.ini", "resolution_scale=two\n") == 1, "not a number -> 1");
    ok(scaleOf("suffix.ini", "resolution_scale=2x\n") == 1, "trailing junk -> 1");
    ok(scaleOf("empty.ini", "resolution_scale=\n") == 1, "empty value -> 1");
    ok(scaleOf("last.ini", "resolution_scale=2\nresolution_scale=3\n") == 3, "the last line wins");
    ok(scaleOf("other.ini", "resolution_scale_x=3\nmy_resolution_scale=3\n") == 1, "similar keys are not the key");
    {
        // a file written before #89, the user's kind: every other key kept, 60 fps
        settings::Settings s = settings::load(write("pre89.ini", "width=2560\nheight=1362\nx=0\ny=0\nfullscreen=0\nresolution_scale=2\n"));
        ok(s.fps == 60 && s.resolutionScale == 2 && s.width == 2560, "file from before #89: 60 fps, the rest kept");
    }
    ok(fpsOf("fps30.ini", "fps=30\n") == 30, "fps=30");
    ok(fpsOf("fps60.ini", "fps=60\n") == 60, "fps=60");
    ok(fpsOf("fpsspace.ini", " fps = 30 \r\n") == 30, "fps with spaces and CRLF");
    ok(fpsOf("fps120.ini", "fps=120\n") == 60, "fps=120 -> 60");
    ok(fpsOf("fps45.ini", "fps=45\n") == 60, "fps=45 -> 60");
    ok(fpsOf("fps30x.ini", "fps=30x\n") == 60, "fps=30x -> 60");
    ok(fpsOf("fpsempty.ini", "fps=\n") == 60, "empty fps -> 60");
    ok(fpsOf("fpslast.ini", "fps=60\nfps=30\n") == 30, "fps: the last line wins");
    ok(fpsOf("fpsother.ini", "max_fps=30\nfps_cap=30\n") == 60, "similar keys are not fps");

    {
        // the user's file before the anisotropy key: 16, the rest kept
        settings::Settings s = settings::load(write("preaniso.ini", "width=2560\nheight=1362\nresolution_scale=2\nfps=60\n"));
        ok(s.anisotropy == 16 && s.resolutionScale == 2, "file without anisotropy: 16, the rest kept");
    }
    ok(anisoOf("aniso1.ini", "anisotropy=1\n") == 1, "anisotropy=1 (off)");
    ok(anisoOf("aniso8.ini", " anisotropy = 8 \r\n") == 8, "anisotropy with spaces and CRLF");
    ok(anisoOf("aniso32.ini", "anisotropy=32\n") == 16, "anisotropy=32 -> 16");
    ok(anisoOf("aniso0.ini", "anisotropy=0\n") == 1, "anisotropy=0 -> 1");
    ok(anisoOf("anisoword.ini", "anisotropy=max\n") == 16, "not a number -> 16");
    ok(nativeOf("pre720.ini", "width=2560\nheight=1362\nresolution_scale=2\nfps=60\n"), "file without native_720p: on");
    ok(!nativeOf("native0.ini", "native_720p=0\n"), "native_720p=0");
    ok(nativeOf("native1.ini", " native_720p = 1 \r\n"), "native_720p=1 with spaces and CRLF");
    ok(nativeOf("nativeword.ini", "native_720p=off\n"), "native_720p=off -> the default (1)");
    ok(!skipOf("noskip.ini", "width=2560\nheight=1362\nnative_720p=1\n"), "file without skip_intro: logos shown");
    ok(skipOf("skip1.ini", " skip_intro = 1 \r\n"), "skip_intro=1 with spaces and CRLF");
    ok(!skipOf("skip0.ini", "skip_intro=0\n"), "skip_intro=0");
    ok(!skipOf("skipword.ini", "skip_intro=yes\n"), "skip_intro=yes -> the default (0)");
    ok(!timingOf("notiming.ini", "width=2560\nheight=1362\nshow_fps=1\n"), "file without timing_reports: off");
    ok(timingOf("timing1.ini", " timing_reports = 1 \r\n"), "timing_reports=1 with spaces and CRLF");
    ok(!timingOf("timing0.ini", "timing_reports=0\n"), "timing_reports=0");
    ok(!timingOf("timingword.ini", "timing_reports=on\n"), "timing_reports=on -> the default (0)");
    {
        settings::Settings a;
        a.timingReports = true;
        const std::string path = write("timingtrip.ini", "");
        ok(settings::save(a, path) && settings::load(path).timingReports, "round trip: timing_reports=1 kept");
    }
    ok(!achievementsOf("noachievements.ini", "width=2560\nheight=1362\nshow_fps=1\n"), "file without show_achievements: off");
    ok(achievementsOf("achievements1.ini", " show_achievements = 1 \r\n"), "show_achievements=1 with spaces and CRLF");
    ok(!achievementsOf("achievements0.ini", "show_achievements=0\n"), "show_achievements=0");
    ok(!achievementsOf("achievementsword.ini", "show_achievements=on\n"), "show_achievements=on -> the default (0)");
    {
        settings::Settings a;
        a.showAchievements = true;
        const std::string path = write("achievementstrip.ini", "");
        ok(settings::save(a, path) && settings::load(path).showAchievements, "round trip: show_achievements=1 kept");
    }
    {
        using settings::MemoryExport;
        ok(exportOf("noexport.ini", "width=2560\nheight=1362\ntiming_reports=1\n") == MemoryExport::Auto, "file without memory_export: auto");
        ok(exportOf("exportstaging.ini", " memory_export = staging \r\n") == MemoryExport::Staging, "memory_export=staging with spaces and CRLF");
        ok(exportOf("exportimport.ini", "memory_export=import\n") == MemoryExport::Import, "memory_export=import");
        ok(exportOf("exportauto.ini", "memory_export=auto\n") == MemoryExport::Auto, "memory_export=auto");
        ok(exportOf("exportword.ini", "memory_export=1\n") == MemoryExport::Auto, "memory_export=1 -> the default (auto)");
        ok(exportOf("exportcase.ini", "memory_export=Staging\n") == MemoryExport::Auto, "memory_export=Staging (capital) -> the default: the words are lower case");
        for (MemoryExport m : { MemoryExport::Auto, MemoryExport::Import, MemoryExport::Staging })
        {
            settings::Settings a;
            a.memoryExport = m;
            const std::string path = write("exporttrip.ini", "");
            ok(settings::save(a, path) && settings::load(path).memoryExport == m, "round trip: memory_export kept");
            MemoryExport back = MemoryExport::Auto;
            ok(settings::parse(settings::name(m), back) && back == m, "name and parse agree");
        }
        MemoryExport untouched = MemoryExport::Staging;
        ok(!settings::parse("fast", untouched) && untouched == MemoryExport::Staging, "parse leaves the value alone on a word it doesn't know");
    }

    {
        using settings::load;
        settings::Settings d = load(write("noonline.ini", "width=2560\nshow_fps=1\n"));
        ok(!d.online && d.onlineName.empty() && d.onlineServer.empty(), "file without the online keys: off, no name, no server");
        settings::Settings a = load(write("online1.ini", " online = 1 \r\n online_name = Joe Montana \r\nonline_server = play.example.org:31000 \r\n"));
        ok(a.online && a.onlineName == "Joe Montana" && a.onlineServer == "play.example.org:31000", "the three online keys with spaces and CRLF");
        ok(!load(write("onlineword.ini", "online=yes\n")).online, "online=yes -> the default (0)");
        ok(load(write("name15.ini", "online_name=123456789012345\n")).onlineName == "123456789012345", "a name of 15 characters");
        ok(load(write("name16.ini", "online_name=1234567890123456\n")).onlineName.empty(), "a name of 16 characters -> none");
        ok(load(write("namectl.ini", "online_name=Joe\x1b[31m\n")).onlineName.empty(), "a name with a control character -> none");
        ok(load(write("nameutf.ini", "online_name=Jo\xc3\xa9\n")).onlineName.empty(), "a name outside ASCII -> none");
        ok(load(write("nameeq.ini", "online_name=a=b\n")).onlineName == "a=b", "a name with an equals sign");
        ok(load(write("server4.ini", "online_server=192.0.2.7\n")).onlineServer == "192.0.2.7", "a server by IPv4 address");
        ok(load(write("server6.ini", "online_server=[2001:db8::7]:31000\n")).onlineServer == "[2001:db8::7]:31000", "a server by IPv6 address and port");
        ok(load(write("serverbad.ini", "online_server=play.example.org/path?x\n")).onlineServer.empty(), "a server with a path -> none");
        ok(load(write("serverspace.ini", "online_server=play example\n")).onlineServer.empty(), "a server with a space -> none");
        ok(load(write("serverlong.ini", ("online_server=" + std::string(settings::kMaxOnlineServer + 1, 'a') + "\n").c_str())).onlineServer.empty(),
           "a server name over the limit -> none");
        ok(load(write("serverlimit.ini", ("online_server=" + std::string(settings::kMaxOnlineServer, 'a') + "\n").c_str())).onlineServer.size() ==
               settings::kMaxOnlineServer, "a server name at the limit");
        const std::string path = write("onlinetrip.ini", "");
        ok(settings::save(a, path), "save with the online keys");
        settings::Settings b = load(path);
        ok(b.online && b.onlineName == a.onlineName && b.onlineServer == a.onlineServer, "round trip: the online keys kept");
        const std::string key(64, 'a');
        ok(load(write("key.ini", ("online_server_key = " + key + " \r\n").c_str())).onlineServerKey == key, "a server key of 64 hexadecimal characters");
        ok(load(write("keyshort.ini", "online_server_key=abcd\n")).onlineServerKey.empty(), "a short server key -> none");
        ok(load(write("keyword.ini", ("online_server_key=" + std::string(64, 'g') + "\n").c_str())).onlineServerKey.empty(), "a server key that is not hexadecimal -> none");
        b.onlineServerKey = key;
        ok(settings::save(b, path) && load(path).onlineServerKey == key, "round trip: the server key kept");
        ok(settings::validOnlineServer(settings::kProjectServer) && settings::validOnlineServerKey(settings::kProjectServerKey),
           "the project's server name and key are valid settings values");
        settings::Settings on = d;
        on.online = true;
        ok(settings::save(on, path) && load(path).online && load(path).onlineServer.empty() && load(path).onlineServerKey.empty(),
           "online=1 with no server saved: the server and key stay empty, not the project's");
        ok(settings::isProjectServer("play.owmybackbreaker.com") && settings::isProjectServer("Play.OwMyBackbreaker.com:31000"),
           "the project's server: its name, either case, with the default port");
        ok(!settings::isProjectServer("play.owmybackbreaker.com:31001") && !settings::isProjectServer("owmybackbreaker.com") &&
           !settings::isProjectServer("play.owmybackbreaker.com.example.org") && !settings::isProjectServer("3.221.42.105") &&
           !settings::isProjectServer(""), "not the project's server: another port, another name, an address, none");
        ok(!d.onlineRecord && !b.onlineRecord, "online_record: 0 without the key");
        ok(load(write("record1.ini", " online_record = 1 \r\n")).onlineRecord, "online_record=1 with spaces and CRLF");
        ok(!load(write("recordword.ini", "online_record=yes\n")).onlineRecord, "online_record=yes -> the default (0)");
        b.onlineRecord = true;
        ok(settings::save(b, path) && load(path).onlineRecord, "round trip: online_record kept");
        b.onlineRecord = false;
        b.onlineServerKey = "k\nonline=1";
        b.online = false;
        ok(settings::save(b, path) && !load(path).online && load(path).onlineServerKey.empty(), "a key with a line break is not written");
        // Values that never came from load (a caller's mistake): not written, so no line of theirs is read back
        settings::Settings evil;
        evil.onlineName = "x\nonline=1";
        evil.onlineServer = "h\nfullscreen=1";
        ok(settings::save(evil, path), "save with a name and a server that hold a line break");
        settings::Settings c = load(path);
        ok(!c.online && !c.fullscreen && c.onlineName.empty() && c.onlineServer.empty(), "neither became a line of its own");
        ok(settings::validOnlineName("Player") && !settings::validOnlineName("") && settings::validOnlineServer("localhost") &&
               !settings::validOnlineServer(""), "the two checks on their own");
    }

    ok(!settings::save(settings::Settings{}, g_dir + "/no/such/dir/settings.ini"), "unwritable path: save fails");

    std::filesystem::remove_all(g_dir);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
