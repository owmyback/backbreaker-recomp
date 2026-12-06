// Checks runtime/online/datagram_check.h against real datagrams and against inputs that must be
// rejected (#214). It reads files, so it runs where the captures are, not in CI: point it at a
// capture's .seeds/ folder (every datagram there must pass) and, with --reject, at the fuzzer's
// findings (each must be rejected). Until the framing predicate is written the --reject side is
// expected to fail, so run it without --reject first.
//
// A file that is a match recording (online_record, runtime/online/record.h) counts as all the
// datagrams in it: a whole match between two people checked at once, by the check as it is now,
// whatever the recording game's check said then. --export DIR writes each different datagram of
// the PASS side to DIR, one file each, as inputs for the fuzzer (tests/fuzz).
//
//   clang++ -std=c++20 -Wall -Wextra -O2 -I runtime tests/fuzz/datagram_check_test.cpp -o build/datagram_check_test
//   build/datagram_check_test PASS_DIR_OR_FILE... [--reject REJECT_FILE...] [--export DIR]
#include "online/datagram_check.h"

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
    };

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
        size_t at = kRecordHeader, count = 0, droppedThen = 0;
        while (at + kRecordHead <= b.size())
        {
            const uint32_t ms = uint32_t(b[at]) << 24 | uint32_t(b[at + 1]) << 16 | uint32_t(b[at + 2]) << 8 | b[at + 3];
            const size_t size = size_t(b[at + 10]) << 8 | b[at + 11];
            if (at + kRecordHead + size > b.size()) break;
            if (b[at + 8] == 0) droppedThen++;
            char where[64];
            std::snprintf(where, sizeof where, " record %zu (%u.%03u s)", count, ms / 1000, ms % 1000);
            out.push_back({ p.string() + where, std::vector<uint8_t>(b.begin() + long(at + kRecordHead), b.begin() + long(at + kRecordHead + size)) });
            at += kRecordHead + size;
            count++;
        }
        std::printf("%s: a recording of %zu datagrams, %zu of them dropped by the game that recorded it%s\n", p.string().c_str(), count,
                    droppedThen, at == b.size() ? "" : "; it ends inside a record");
    }
}

int main(int argc, char** argv)
{
    std::vector<std::filesystem::path> reject;
    std::vector<Datagram> pass;
    std::filesystem::path exportTo;
    bool toReject = false;
    for (int i = 1; i < argc; i++)
    {
        if (std::strcmp(argv[i], "--reject") == 0) { toReject = true; continue; }
        if (std::strcmp(argv[i], "--export") == 0 && i + 1 < argc) { exportTo = argv[++i]; continue; }
        for (const auto& f : files(argv[i]))
        {
            if (toReject) { reject.push_back(f); continue; }
            auto bytes = readFile(f);
            if (isRecording(bytes)) readRecording(f, bytes, pass);
            else pass.push_back({ f.string(), std::move(bytes) });
        }
    }

    int failures = 0;
    size_t passed = 0, reported = 0;
    for (const auto& d : pass)
    {
        if (!online::checkDatagram(d.bytes.data(), d.bytes.size()))
        {
            if (reported++ < 50) std::fprintf(stderr, "FAIL: %s (%zu bytes) should pass but was rejected\n", d.where.c_str(), d.bytes.size());
            failures++;
        }
        else
            passed++;
    }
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
        if (online::checkDatagram(bytes.data(), bytes.size()))
        {
            std::fprintf(stderr, "FAIL: %s (%zu bytes) should be rejected but passed\n", f.string().c_str(), bytes.size());
            failures++;
        }
        else
            rejected++;
    }
    std::printf("%zu datagrams pass, %zu rejected, %d failures\n", passed, rejected, failures);
    return failures ? 1 : 0;
}
