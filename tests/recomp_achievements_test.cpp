// Checks runtime/recomp_achievements.h and .cpp (issue #178): the lines the runtime sends
// RecompLauncher, what it reads of the launcher's, and the connection itself against a socket this
// test listens on, as the launcher does. No game files:
//   clang++ -std=c++20 -Wall -Wextra -O2 -pthread tests/recomp_achievements_test.cpp runtime/recomp_achievements.cpp -o build/recomp_achievements_test
//
// What is checked:
//   - each line's exact text: hello, native_list, native (new and earlier), save_loaded
//   - strings: quotes, backslashes and control characters escaped, UTF-8 left as it is
//   - the launcher's lines: the type of each, whatever else it carries; a "t" further in isn't it;
//     lines that arrive in pieces; lines that aren't JSON objects
//   - no RL_SESSION: nothing connects and every call does nothing
//   - a session: hello, the list and the earlier unlocks in that order; an earlier unlock the list
//     doesn't have isn't sent; "quiet" is seen at the next frame; an unlock carries the frame; an
//     unlock that isn't in the list isn't sent; a save is; after the launcher goes away the calls
//     do nothing and the pop-ups aren't quiet any more
#include "../runtime/recomp_achievements.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0, checks = 0;

static void check(bool ok, const char* what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static void same(const std::string& got, const std::string& want, const char* what)
{
    check(got == want, what);
    if (got != want) printf("     got  %s\n     want %s\n", got.c_str(), want.c_str());
}

// What the launcher's end has received within the wait, as lines
static std::vector<std::string> lines(int fd, int waitMs = 200)
{
    std::string bytes;
    pollfd p{ fd, POLLIN, 0 };
    while (poll(&p, 1, waitMs) > 0)
    {
        char buf[4096];
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        bytes.append(buf, size_t(n));
        waitMs = 20; // the rest of what was sent together
    }
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t nl; (nl = bytes.find('\n', start)) != std::string::npos; start = nl + 1)
        out.push_back(bytes.substr(start, nl - start));
    if (start < bytes.size()) out.push_back("(no newline) " + bytes.substr(start));
    return out;
}

static void say(int fd, const char* text) { check(send(fd, text, strlen(text), MSG_NOSIGNAL) == ssize_t(strlen(text)), "the launcher's end writes"); }

int main()
{
    namespace ra = recomp_achievements;
    using namespace ra::wire;

    // ---- the lines sent ----
    same(hello("x360"), R"({"t":"hello","sdk":1,"console":"x360","memory":false})", "hello");
    same(native(7, 12345), R"({"t":"native","id":7,"frame":12345})", "a new unlock");
    same(nativeEarlier(7), R"({"t":"native","id":7,"earlier":true})", "an earlier unlock");
    same(saveLoaded(0), R"({"t":"save_loaded","frame":0})", "a save, before the first frame");
    same(saveLoaded(18446744073709551615ull), R"({"t":"save_loaded","frame":18446744073709551615})", "the largest frame number");
    same(nativeList({}), R"({"t":"native_list","achievements":[]})", "an empty list");
    same(nativeList({ { 1, "First of Many", "Win a game.", 40 }, { 2, "Say \"Cheese\"", "Back\\slash\nand a tab\t.", 10 } }),
         R"({"t":"native_list","achievements":[{"id":1,"title":"First of Many","description":"Win a game.","gamerscore":40},)"
         R"({"id":2,"title":"Say \"Cheese\"","description":"Back\\slash\nand a tab\t.","gamerscore":10}]})",
         "a list of two, with characters to escape");
    same(escape("caf\xC3\xA9 \xE2\x84\xA2"), "caf\xC3\xA9 \xE2\x84\xA2", "UTF-8 is left as it is");
    same(escape(std::string("a\x01" "b\x1F", 4)), "a\\u0001b\\u001f", "control characters");
    same(escape("\r"), "\\r", "a carriage return");
    check(nativeList({ { 1, "line\nbreak", "", 0 } }).find('\n') == std::string::npos, "a line never has a newline inside");

    // ---- the launcher's lines ----
    same(messageType(R"({"t":"quiet"})"), "quiet", "quiet");
    same(messageType(R"(  { "t" : "quiet" }  )"), "quiet", "spaces around everything");
    same(messageType(R"({"achievements":[{"id":10,"t":"inner"}],"unlocked":[11],"t":"list"})"), "list", "the type after other fields, not the one further in");
    same(messageType(R"({"note":"t","t":"peek","address":25})"), "peek", "a value that reads \"t\" isn't the key");
    same(messageType(R"({"note":"a \"t\": \"no\" in a string","t":"quiet"})"), "quiet", "quotes escaped inside a string");
    same(messageType(R"({"a":{"t":"inner"}})"), "", "only a type further in: none");
    same(messageType(R"({"t":5})"), "", "a type that isn't a string: none");
    same(messageType(R"(["t","quiet"])"), "", "an array: none");
    same(messageType(""), "", "an empty line: none");
    same(messageType("{\"t\":\"qui"), "", "a line cut short: none");
    same(messageType("quiet"), "", "not JSON: none");
    {
        std::string pending;
        auto a = takeTypes(pending, "{\"t\":\"qui");
        check(a.empty() && pending == "{\"t\":\"qui", "half a line: kept, no type yet");
        auto b = takeTypes(pending, "et\"}\n{\"t\":\"list\",\"achievements\":[]}\r\n\nnot json\n{\"t\":\"pe");
        check(b.size() == 2 && b[0] == "quiet" && b[1] == "list", "the rest of it, a second line, an empty one and one that isn't JSON");
        check(pending == "{\"t\":\"pe", "the start of the next line is kept");
        auto c = takeTypes(pending, std::string(64, 'x'), 32);
        check(c.empty() && pending.empty(), "a line past the limit is dropped");
    }

    // ---- no RL_SESSION: nothing happens (in a child, since start() is once per process) ----
    fflush(stdout);
    if (pid_t child = fork(); child == 0)
    {
        unsetenv("RL_SESSION");
        bool quietly = !ra::start({ { 1, "A", "B", 10 } }, { 1 }) && !ra::connected() && !ra::quietToasts();
        ra::unlocked(1);
        ra::saveLoaded();
        ra::frame(1);
        _exit(quietly && !ra::connected() ? 0 : 1);
    }
    else
    {
        int status = 1;
        waitpid(child, &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "no RL_SESSION: not connected, and every call returns");
    }

    // ---- RL_SESSION names a socket nobody listens on: a warning, and the same nothing ----
    std::string tmpl = (std::filesystem::temp_directory_path() / "recomp_achievements_test_XXXXXX").string();
    if (!mkdtemp(tmpl.data())) { perror("mkdtemp"); return 1; }
    const std::string path = tmpl + "/rl.sock";
    fflush(stdout);
    if (pid_t child = fork(); child == 0)
    {
        setenv("RL_SESSION", path.c_str(), 1);
        _exit(!ra::start({ { 1, "A", "B", 10 } }, {}) && !ra::connected() ? 0 : 1);
    }
    else
    {
        int status = 1;
        waitpid(child, &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "RL_SESSION with no launcher behind it: not connected");
    }

    // ---- a session ----
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strcpy(address.sun_path, path.c_str());
    if (bind(server, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 || listen(server, 1) != 0) { perror("listen"); return 1; }
    setenv("RL_SESSION", path.c_str(), 1);

    const std::vector<ra::Native> list = { { 1, "First of Many", "Win a game.", 40 }, { 2, "Quarter Pounder", "Sack the quarterback.", 20 } };
    check(ra::start(list, { 2, 31 }), "the launcher is there: connected"); // 31 isn't in the list
    check(ra::connected() && !ra::quietToasts(), "connected, and not quiet before the launcher says so");
    int launcher = accept(server, nullptr, nullptr);
    if (launcher < 0) { perror("accept"); return 1; }
    {
        auto got = lines(launcher);
        check(got.size() == 3, "three lines on connect: hello, the list, one earlier unlock");
        if (got.size() == 3)
        {
            same(got[0], hello("x360"), "first: hello");
            same(got[1], nativeList(list), "second: the list");
            same(got[2], nativeEarlier(2), "third: the unlock earned before, and not the one outside the list");
        }
    }
    check(ra::start(list, {}) && lines(launcher, 50).empty(), "a second start() sends nothing again");

    say(launcher, "{\"t\":\"qui");
    ra::frame(100);
    check(!ra::quietToasts(), "half of \"quiet\": not quiet yet");
    say(launcher, "et\"}\n{\"t\":\"peek\",\"address\":25,\"size\":4,\"seq\":7}\n");
    ra::frame(101);
    check(ra::quietToasts(), "\"quiet\" read at the next frame");
    check(lines(launcher, 50).empty(), "nothing is answered to the launcher's own messages (peek is for memory lists)");

    ra::unlocked(1);
    ra::unlocked(31); // an online achievement: not in the list, not sent
    ra::saveLoaded();
    {
        auto got = lines(launcher);
        check(got.size() == 2, "an unlock in the list and a save: two lines, none for the unlock outside the list");
        if (got.size() == 2)
        {
            same(got[0], native(1, 101), "the unlock, with the frame it came in");
            same(got[1], saveLoaded(101), "the save");
        }
    }

    close(launcher); // RecompLauncher goes away
    ra::frame(102);
    check(!ra::connected(), "the launcher closed its end: seen at the next frame");
    check(!ra::quietToasts(), "no launcher, no toast of its: the game's own pop-up is back");
    ra::unlocked(2);
    ra::saveLoaded();
    ra::frame(103);
    check(!ra::connected(), "calls after that do nothing");

    close(server);
    std::filesystem::remove_all(tmpl);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
