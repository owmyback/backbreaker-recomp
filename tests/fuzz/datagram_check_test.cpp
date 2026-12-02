// Checks runtime/online/datagram_check.h against real datagrams and against inputs that must be
// rejected (#214). It reads files, so it runs where the captures are, not in CI: point it at a
// capture's .seeds/ folder (every datagram there must pass) and, with --reject, at the fuzzer's
// findings (each must be rejected). Until the framing predicate is written the --reject side is
// expected to fail, so run it without --reject first.
//
//   clang++ -std=c++20 -Wall -Wextra -O2 -I runtime tests/fuzz/datagram_check_test.cpp -o build/datagram_check_test
//   build/datagram_check_test PASS_DIR_OR_FILE... [--reject REJECT_FILE...]
#include "online/datagram_check.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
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
}

int main(int argc, char** argv)
{
    std::vector<std::filesystem::path> pass, reject;
    bool toReject = false;
    for (int i = 1; i < argc; i++)
    {
        if (std::strcmp(argv[i], "--reject") == 0) { toReject = true; continue; }
        for (const auto& f : files(argv[i])) (toReject ? reject : pass).push_back(f);
    }

    int failures = 0;
    size_t passed = 0;
    for (const auto& f : pass)
    {
        const auto bytes = readFile(f);
        if (!online::checkDatagram(bytes.data(), bytes.size()))
        {
            std::fprintf(stderr, "FAIL: %s (%zu bytes) should pass but was rejected\n", f.string().c_str(), bytes.size());
            failures++;
        }
        else
            passed++;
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
