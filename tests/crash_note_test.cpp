// Checks runtime/online/crash_note.h, the note a crash in an online match leaves for the next
// start (#223): what the crash handlers write is what the next start reads, and a note that is
// cut short, of another format or with a strange crash text is not one. No game files:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/crash_note_test.cpp -o build/crash_note_test
#include "../runtime/online/crash_note.h"

#include <cstdio>
#include <string>

using namespace online::crash_note;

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

static std::string written(int64_t when, uint64_t session, uint64_t player, const char* crash)
{
    char text[512];
    const size_t n = format(text, sizeof text, when, session, player, crash);
    return std::string(text, n);
}

int main()
{
    Note n;
    const std::string text = written(1796256000, 0x0123456789ABCDEFull, 0x00096120BB3458A6ull,
                                     "SIGSEGV at guest 0000000B (lr 8234ABCD), build 7d69b43");
    check(parse(text, n), "what the crash handlers write reads back");
    check(n.when == 1796256000 && n.session == 0x0123456789ABCDEFull && n.player == 0x00096120BB3458A6ull,
          "the time, the match and the player");
    check(n.crash == "SIGSEGV at guest 0000000B (lr 8234ABCD), build 7d69b43", "and where it crashed");
    check(text.rfind(kHeader, 0) == 0 && text.back() == '\n', "a header first, a line each");

    // The crash's text is the report's: printable, and no longer than the service takes
    check(parse(written(1, 2, 3, "tab\there\x01"), n) && n.crash == "tab?here?", "anything not printable becomes '?'");
    const std::string longer(200, 'x');
    check(parse(written(1, 2, 3, longer.c_str()), n) && n.crash.size() == kMaxText, "cut to what a report carries");
    check(!parse(written(1, 2, 3, ""), n), "a crash that says nothing is no note");
    char small[64];
    const size_t cut = format(small, sizeof small, 1, 2, 3, "SIGSEGV");
    check(cut == sizeof small - 1 && !parse(std::string(small, cut), n), "a note that did not fit is no note");

    // What else could be in the file
    n.player = 7;
    check(!parse("", n) && !parse("backbreaker crash note 2\n", n), "empty, or another format");
    check(!parse(text.substr(0, text.find("crash ")), n), "a line missing (written halfway)");
    std::string bad = text;
    bad.replace(bad.find("player ") + 7, 16, "00096120BB3458A");
    check(!parse(bad, n), "an XUID of the wrong length");
    bad = text;
    bad.replace(bad.find("when ") + 5, 1, "x");
    check(!parse(bad, n), "a time that isn't a number");
    check(n.player == 7, "and what was there is left as it was");
    check(parse(text + "later 1\n", n), "a line it doesn't know is passed over");

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
