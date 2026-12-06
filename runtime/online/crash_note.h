#pragma once
// A report after a crash (#223; docs/online-protocol.md, "Reports"). A game that crashes in a
// match with another player can't say so then: the crash handlers (main.cpp) leave a note in the
// player's logs folder, and at the next start, once online play is connected, the game asks the
// player whether to report it (kernel/xsession.cpp, offerCrashReport). Asked first, because most
// crashes are the game's own bugs and not the other player's doing; the report says where the
// game crashed, for a developer to tell a known bug from something new, and goes to a moderator
// like every other report. The service remembers a match for a day (CRASH_SECONDS), so an older
// note is dropped without asking.
//
// The note is a few lines of text: what format() writes and parse() reads. Those two use
// standard headers only (tests/crash_note_test.cpp builds them alone); format() is also what the
// crash handlers call, into a buffer of their own, with nothing allocated.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace online::crash_note
{
    constexpr int64_t kKeepSeconds = 24 * 3600; // a match the service still remembers (CRASH_SECONDS)
    constexpr size_t kMaxText = 120;            // where it crashed, as a report carries it (MAX_NOTE)
    constexpr const char* kHeader = "backbreaker crash note 1";

    struct Note
    {
        int64_t when = 0;     // the crash: seconds since 1970, UTC
        uint64_t session = 0; // the service's id of the match: its 8 bytes, the first the highest
        uint64_t player = 0;  // the other player's XUID
        std::string crash;    // where it crashed: printable ASCII, at most kMaxText
    };

    // The note into out (cap bytes, at least 64): the length written. `crash` is cut to kMaxText
    // and anything not printable ASCII in it becomes '?'.
    inline size_t format(char* out, size_t cap, int64_t when, uint64_t session, uint64_t player, const char* crash)
    {
        char text[kMaxText + 1];
        size_t n = 0;
        for (; crash && crash[n] && n < kMaxText; n++) text[n] = crash[n] >= 0x20 && crash[n] < 0x7F ? crash[n] : '?';
        text[n] = 0;
        const int w = std::snprintf(out, cap, "%s\nwhen %lld\nsession %016llX\nplayer %016llX\ncrash %s\n", kHeader,
                                    (long long)when, (unsigned long long)session, (unsigned long long)player, text);
        return w < 0 ? 0 : size_t(w) < cap ? size_t(w) : cap - 1;
    }

    // A note's text back; false when it is not one (another format, a line missing, a crash too long)
    inline bool parse(const std::string& text, Note& out)
    {
        Note n;
        bool when = false, session = false, player = false, crash = false;
        size_t at = 0;
        bool first = true;
        while (at < text.size())
        {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            const std::string line = text.substr(at, end - at);
            at = end + 1;
            if (first)
            {
                if (line != kHeader) return false;
                first = false;
                continue;
            }
            const size_t space = line.find(' ');
            if (space == std::string::npos) continue;
            const std::string key = line.substr(0, space), value = line.substr(space + 1);
            char* stop = nullptr;
            if (key == "when")
            {
                n.when = std::strtoll(value.c_str(), &stop, 10);
                when = !value.empty() && *stop == 0;
            }
            else if (key == "session" || key == "player")
            {
                const uint64_t v = std::strtoull(value.c_str(), &stop, 16);
                const bool ok = value.size() == 16 && *stop == 0;
                if (key == "session") { n.session = v; session = ok; }
                else { n.player = v; player = ok; }
            }
            else if (key == "crash")
            {
                n.crash = value;
                crash = !value.empty() && value.size() <= kMaxText;
                for (char c : value) crash = crash && c >= 0x20 && c < 0x7F;
            }
        }
        if (first || !when || !session || !player || !crash) return false;
        out = n;
        return true;
    }

    // ---- the runtime's (crash_note.cpp) ----

    // Where the note goes (the player's logs folder, which the sandbox lets the game write): made
    // now if missing, so once, before the sandbox
    void init(const std::string& folder);
    // A match with another player began (kernel/xsession.cpp: a remote player joined the session),
    // and ended (that player left, or the session did; 0: whoever it was)
    void arm(const uint8_t session[8], uint64_t player);
    void disarm(uint64_t player);
    bool armed(); // a match with another player is on
    // From the crash handlers: the note, if a match was on, and whether one was. Opens, writes and
    // closes a file and nothing more. A run's first note stays: a later call leaves it.
    bool write(const char* crash);
    // At the next start: the note, if there is one (it stays until remove())
    bool read(Note& out);
    void remove(); // the player answered, or it is too old to ask about: a later write() leaves a note again
}
