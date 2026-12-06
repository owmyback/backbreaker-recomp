// Checks what the runtime hands the game of a match datagram (runtime/online/packet_check.h: the
// framing, the unpacking and the packets) against real datagrams and against inputs that must be
// refused (#214). It reads files, so it runs where the captures are, not in CI: point it at a
// capture's .seeds/ folder (every datagram there must pass) and, with --reject, at the fuzzer's
// findings (each must be refused).
//
// A file that is a match recording (online_record, runtime/online/record.h) counts as all the
// datagrams in it: a whole match between two people checked at once, by the checks as they are
// now, whatever the recording game's said then, each as the side that received it (the record says
// from version 2 on; before that, the frames a game received make it the one that joined and the
// controllers the host). Other files are checked as --side says (host, joined; unknown by
// default). --framing checks the framing alone (datagram_check.h), as the session service's copy of
// it does (tests/test_session_service.py holds the two together). --export DIR writes each
// different datagram of the PASS side to DIR, one file each, as inputs for the fuzzer (tests/fuzz).
//
//   clang++ -std=c++20 -Wall -Wextra -O2 -I runtime tests/fuzz/datagram_check_test.cpp -o build/datagram_check_test
//   build/datagram_check_test [--side S] [--framing] PASS_DIR_OR_FILE... [--reject REJECT_FILE...] [--export DIR]
#include "online/packet_check.h"

#include <map>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace
{
    std::vector<uint8_t> readFile(const std::filesystem::path& p)
    {
        std::ifstream f(p, std::ios::binary);
        return { std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>() };
    }

    // Each regular file under `path` (a file is itself); directories one level deep
    std::vector<std::filesystem::path> files(const std::filesystem::path& path)
    {
        std::vector<std::filesystem::path> out;
        if (std::filesystem::is_directory(path))
            for (const auto& e : std::filesystem::directory_iterator(path))
            {
                if (e.is_regular_file()) out.push_back(e.path());
            }
        else
            out.push_back(path);
        return out;
    }

    struct Datagram
    {
        std::string where; // the file, and for a recording the record's place in it
        std::vector<uint8_t> bytes;
        online::Side side;
    };

    const char* sideName(online::Side s) { return s == online::Side::Host ? "the host" : s == online::Side::Joined ? "the game that joined" : "either side"; }

    // The game packet types in a datagram, as a bit set (for telling which side received a
    // recording made before the records said)
    uint32_t gameTypes(const std::vector<uint8_t>& d)
    {
        uint8_t plain[online::packets::kMaxPlain];
        size_t size = 0;
        if (!online::prepareDatagram(d.data(), d.size(), online::Side::Unknown, plain, size)) return 0;
        uint32_t types = 0;
        for (size_t at = 3; at + 8 <= size;)
        {
            const uint32_t flags = uint32_t(plain[at + 4]) << 24 | uint32_t(plain[at + 5]) << 16 | uint32_t(plain[at + 6]) << 8 | plain[at + 7];
            if (!(flags & online::packets::kCommsBit)) types |= 1u << ((flags >> 18) & 0x1F);
            at += 8 + ((flags >> 3) & 0x7FF) + 4 * (flags & 7);
        }
        return types;
    }

    constexpr char kRecordMagic[8] = { 'B', 'B', 'O', 'N', 'L', 'R', 'E', 'C' };
    constexpr size_t kRecordHeader = 32, kRecordHead = 12;

    bool isRecording(const std::vector<uint8_t>& b)
    {
        return b.size() >= kRecordHeader && std::memcmp(b.data(), kRecordMagic, 8) == 0;
    }

    // The datagrams of a recording, oldest first. Says how many the game that recorded it dropped,
    // and whether the file ends inside a record (a game that stopped while writing)
    void readRecording(const std::filesystem::path& p, const std::vector<uint8_t>& b, std::vector<Datagram>& out)
    {
        const unsigned version = unsigned(b[8]) << 8 | b[9];
        const size_t first = out.size();
        size_t at = kRecordHeader, count = 0, droppedThen = 0;
        while (at + kRecordHead <= b.size())
        {
            const uint32_t ms = uint32_t(b[at]) << 24 | uint32_t(b[at + 1]) << 16 | uint32_t(b[at + 2]) << 8 | b[at + 3];
            const size_t size = size_t(b[at + 10]) << 8 | b[at + 11];
            if (at + kRecordHead + size > b.size()) break;
            if (b[at + 8] == 0) droppedThen++;
            char where[64];
            std::snprintf(where, sizeof where, " record %zu (%u.%03u s)", count, ms / 1000, ms % 1000);
            const online::Side side = version >= 2 && b[at + 9] <= 2 ? online::Side(b[at + 9]) : online::Side::Unknown;
            out.push_back({ p.string() + where, std::vector<uint8_t>(b.begin() + long(at + kRecordHead), b.begin() + long(at + kRecordHead + size)), side });
            at += kRecordHead + size;
            count++;
        }
        std::string sides = "the side in each record";
        if (version < 2)
        {
            // Frames go only to the game that joined, controllers only to the host
            uint32_t types = 0;
            for (size_t i = first; i < out.size(); i++) types |= gameTypes(out[i].bytes);
            const bool frames = types & (1u << 5), controllers = types & (1u << 7);
            const online::Side side = frames == controllers ? online::Side::Unknown : frames ? online::Side::Joined : online::Side::Host;
            for (size_t i = first; i < out.size(); i++) out[i].side = side;
            sides = std::string("received by ") + sideName(side);
        }
        std::printf("%s: a recording of %zu datagrams (%s), %zu of them dropped by the game that recorded it%s\n", p.string().c_str(), count,
                    sides.c_str(), droppedThen, at == b.size() ? "" : "; it ends inside a record");
    }
}

int main(int argc, char** argv)
{
    std::vector<std::filesystem::path> reject;
    std::vector<Datagram> pass;
    std::filesystem::path exportTo;
    bool toReject = false, framingOnly = false;
    online::Side side = online::Side::Unknown;
    for (int i = 1; i < argc; i++)
    {
        if (std::strcmp(argv[i], "--reject") == 0) { toReject = true; continue; }
        if (std::strcmp(argv[i], "--framing") == 0) { framingOnly = true; continue; }
        if (std::strcmp(argv[i], "--export") == 0 && i + 1 < argc) { exportTo = argv[++i]; continue; }
        if (std::strcmp(argv[i], "--side") == 0 && i + 1 < argc)
        {
            const std::string s = argv[++i];
            side = s == "host" ? online::Side::Host : s == "joined" ? online::Side::Joined : online::Side::Unknown;
            continue;
        }
        for (const auto& f : files(argv[i]))
        {
            if (toReject) { reject.push_back(f); continue; }
            auto bytes = readFile(f);
            if (isRecording(bytes)) readRecording(f, bytes, pass);
            else pass.push_back({ f.string(), std::move(bytes), side });
        }
    }

    int failures = 0;
    size_t passed = 0, reported = 0, unpacked = 0;
    std::map<std::string, size_t> refused; // why, and how often
    uint8_t plain[online::packets::kMaxPlain];
    for (const auto& d : pass)
    {
        size_t size = 0;
        auto verdict = online::prepareDatagram(d.bytes.data(), d.bytes.size(), d.side, plain, size);
        if (framingOnly)
        {
            verdict = {};
            if (!online::checkDatagram(d.bytes.data(), d.bytes.size())) verdict.refusal = online::packets::Refusal::Framing;
        }
        if (!verdict)
        {
            char why[160];
            std::snprintf(why, sizeof why, "%s%s", online::packets::describe(verdict.refusal), "");
            if (verdict.refusal >= online::packets::Refusal::Kind)
                std::snprintf(why, sizeof why, "%s: %s packet of type %u, %u bytes, received by %s", online::packets::describe(verdict.refusal),
                              verdict.comms ? "a comms" : "a game", verdict.type, verdict.length, sideName(d.side));
            if (reported++ < 50) std::fprintf(stderr, "FAIL: %s (%zu bytes) should pass but was refused: %s\n", d.where.c_str(), d.bytes.size(), why);
            refused[why]++;
            failures++;
            continue;
        }
        passed++;
        if (!framingOnly && d.bytes[2] == online::datagram::kMarkerPacked) unpacked++;
        // A plain datagram is handed on as it came
        if (!framingOnly && d.bytes[2] == online::datagram::kMarkerPlain && (size != d.bytes.size() || std::memcmp(plain, d.bytes.data(), size) != 0))
        {
            std::fprintf(stderr, "FAIL: %s: a plain datagram was changed on its way to the game\n", d.where.c_str());
            failures++;
        }
    }
    for (const auto& [why, n] : refused) std::fprintf(stderr, "  %zu x %s\n", n, why.c_str());
    std::printf("%zu of the datagrams that pass were packed, and unpacked here\n", unpacked);
    if (reported > 50) std::fprintf(stderr, "(and %zu more)\n", reported - 50);
    if (!exportTo.empty())
    {
        std::filesystem::create_directories(exportTo);
        std::set<std::vector<uint8_t>> seen;
        for (const auto& d : pass)
            if (seen.insert(d.bytes).second)
            {
                char name[32];
                std::snprintf(name, sizeof name, "%016zx", std::hash<std::string>{}(std::string(d.bytes.begin(), d.bytes.end())));
                std::ofstream(exportTo / name, std::ios::binary).write(reinterpret_cast<const char*>(d.bytes.data()), long(d.bytes.size()));
            }
        std::printf("%zu different datagrams written to %s\n", seen.size(), exportTo.string().c_str());
    }
    size_t rejected = 0;
    for (const auto& f : reject)
    {
        const auto bytes = readFile(f);
        size_t size = 0;
        if (framingOnly ? online::checkDatagram(bytes.data(), bytes.size()) : bool(online::prepareDatagram(bytes.data(), bytes.size(), side, plain, size)))
        {
            std::fprintf(stderr, "FAIL: %s (%zu bytes) should be refused but passed\n", f.string().c_str(), bytes.size());
            failures++;
        }
        else
            rejected++;
    }
    std::printf("%zu datagrams pass, %zu rejected, %d failures\n", passed, rejected, failures);
    return failures ? 1 : 0;
}
