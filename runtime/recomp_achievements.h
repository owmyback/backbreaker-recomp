#pragma once
// Recomp Achievements (#178): the game's unlocks reported to RecompLauncher, which shows its own
// toast, marks the game Beaten and Mastered and keeps the leaderboards. The launcher starts the
// game with RL_SESSION set to a local socket (Linux) or a named pipe (Windows); each side sends
// one JSON object per line. Started any other way there is no RL_SESSION and nothing here does
// anything. The runtime never talks to accounts or servers: only to the launcher that started it.
//
// This is the runtime's own client for that channel, written from its description
// (github.com/elripalda/RecompAchievements, docs/SPEC.md, version 1), with none of the library's
// code: the library's licence isn't one GPLv3 code can be linked with. Of the channel's messages
// a game with native achievements needs four, and reads one:
//   hello        once, on connect
//   native_list  the achievements the launcher is to know: id, title, description, gamerscore
//   native       an unlock; "earlier": true for one earned before this session (the launcher
//                keeps those as Casual, so they can't move anyone up a leaderboard)
//   save_loaded  the game opened a save (unlocks right after it aren't Ranked)
//   quiet        from the launcher: it shows the toast, so the runtime's own pop-up stays away
//
// The lines are built and read by the functions in wire, which need nothing else from the
// runtime: tests/recomp_achievements_test.cpp checks them without game files.
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace recomp_achievements
{
    struct Native
    {
        uint32_t id = 0;
        std::string title, description; // UTF-8
        uint32_t gamerscore = 0;
    };

    // Connects to the launcher if it started the game, and sends hello, the list and one "earlier"
    // unlock for each id in `earlier` that the list has. Once, before the game runs. Returns
    // whether the launcher is there.
    bool start(const std::vector<Native>& list, const std::vector<uint32_t>& earlier);

    // A new unlock. Ids the list given to start() doesn't have are not sent. Any thread.
    void unlocked(uint32_t id);

    // The game opened a save. Any thread.
    void saveLoaded();

    // The game's frame count, at each swap: the number the messages carry, and where the
    // launcher's messages are read. Costs one atomic load when no launcher is there.
    void frame(uint64_t number);

    // The launcher shows the unlock's toast itself: the runtime's own pop-up stays away.
    bool quietToasts();

    bool connected();

    namespace wire
    {
        constexpr int kChannelVersion = 1; // docs/SPEC.md "version 1"; hello's "sdk"

        // A JSON string's contents: quotes, backslashes and control characters escaped, UTF-8 as it is
        inline std::string escape(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() + 2);
            for (unsigned char c : text)
            {
                if (c == '"') out += "\\\"";
                else if (c == '\\') out += "\\\\";
                else if (c == '\n') out += "\\n";
                else if (c == '\r') out += "\\r";
                else if (c == '\t') out += "\\t";
                else if (c < 0x20)
                {
                    char u[8];
                    std::snprintf(u, sizeof u, "\\u%04x", unsigned(c));
                    out += u;
                }
                else out += char(c);
            }
            return out;
        }

        // The lines, without their newline. "memory": false - the launcher gets no console memory
        // to run rules on; the game's own unlocks are all it is sent.
        inline std::string hello(const char* console)
        {
            return "{\"t\":\"hello\",\"sdk\":" + std::to_string(kChannelVersion) + ",\"console\":\"" + escape(console) +
                   "\",\"memory\":false}";
        }

        inline std::string nativeList(const std::vector<Native>& list)
        {
            std::string out = "{\"t\":\"native_list\",\"achievements\":[";
            for (size_t i = 0; i < list.size(); i++)
            {
                const Native& a = list[i];
                if (i) out += ',';
                out += "{\"id\":" + std::to_string(a.id) + ",\"title\":\"" + escape(a.title) + "\",\"description\":\"" +
                       escape(a.description) + "\",\"gamerscore\":" + std::to_string(a.gamerscore) + '}';
            }
            return out + "]}";
        }

        inline std::string native(uint32_t id, uint64_t frame)
        {
            return "{\"t\":\"native\",\"id\":" + std::to_string(id) + ",\"frame\":" + std::to_string(frame) + '}';
        }

        inline std::string nativeEarlier(uint32_t id)
        {
            return "{\"t\":\"native\",\"id\":" + std::to_string(id) + ",\"earlier\":true}";
        }

        inline std::string saveLoaded(uint64_t frame) { return "{\"t\":\"save_loaded\",\"frame\":" + std::to_string(frame) + '}'; }

        // The "t" of a line from the launcher: the string value of the key "t" in the line's own
        // object (not in an object or array inside it). Empty when there is none, or the line
        // isn't an object. Nothing else of the launcher's messages is read.
        inline std::string messageType(std::string_view line)
        {
            size_t i = 0;
            int depth = 0;
            // line[i] is the opening quote; leaves i after the closing one
            auto readString = [&](std::string& out) {
                out.clear();
                for (i++; i < line.size() && line[i] != '"'; i++)
                {
                    if (line[i] == '\\' && ++i >= line.size()) return false;
                    out += line[i]; // an escaped character as it stands: enough to compare names
                }
                if (i >= line.size()) return false;
                i++;
                return true;
            };
            auto skipSpace = [&] { while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) i++; };
            skipSpace();
            if (i >= line.size() || line[i] != '{') return {};
            std::string text, value;
            while (i < line.size())
            {
                const char c = line[i];
                if (c == '"')
                {
                    if (!readString(text)) return {};
                    skipSpace();
                    if (depth != 1 || i >= line.size() || line[i] != ':') continue; // a value, or a key further in
                    i++;
                    skipSpace();
                    if (text == "t") return i < line.size() && line[i] == '"' && readString(value) ? value : std::string();
                    continue;
                }
                if (c == '{' || c == '[') depth++;
                else if (c == '}' || c == ']') depth--;
                i++;
            }
            return {};
        }

        // Bytes from the launcher, as they come, into whole lines: appends to `pending`, takes each
        // finished line out of it and returns their types. A line longer than `limit` is dropped
        // (the launcher's own lines for this game are a few bytes).
        inline std::vector<std::string> takeTypes(std::string& pending, std::string_view bytes, size_t limit = 1 << 20)
        {
            std::vector<std::string> types;
            pending.append(bytes);
            size_t start = 0;
            for (size_t nl; (nl = pending.find('\n', start)) != std::string::npos; start = nl + 1)
                if (std::string type = messageType(std::string_view(pending).substr(start, nl - start)); !type.empty())
                    types.push_back(std::move(type));
            pending.erase(0, start);
            if (pending.size() > limit) pending.clear();
            return types;
        }
    }
}
