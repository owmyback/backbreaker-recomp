// #214: the runtime's own reading of a match datagram (runtime/online/packet_check.h, inflate.h),
// without the game: any input, as either side, must leave both buffers alone, and what passes must
// be a plain datagram that passes again unchanged. libFuzzer, with the sanitizers:
//   clang++ -std=c++20 -O1 -g -fsanitize=fuzzer,address,undefined -I runtime tests/fuzz/fuzz_packets.cpp -o build/fuzz_packets
//   build/fuzz_packets -max_len=1276 CORPUS_DIR SEEDS_DIR
// Seeds: datagram_check_test --export writes a recording's datagrams one file each.
#include "online/packet_check.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    for (const online::Side side : { online::Side::Unknown, online::Side::Host, online::Side::Joined })
    {
        uint8_t out[online::packets::kMaxPlain];
        size_t n = 0;
        if (!online::prepareDatagram(data, size, side, out, n)) continue;
        if (n < 3 + 8 || n > sizeof out || out[2] != online::datagram::kMarkerPlain || size_t(out[0] << 8 | out[1]) + 2 != n)
        {
            std::fprintf(stderr, "fuzz_packets: what passes is not a plain datagram\n");
            std::abort();
        }
        uint8_t again[online::packets::kMaxPlain];
        size_t m = 0;
        if (!online::prepareDatagram(out, n, side, again, m) || m != n || std::memcmp(out, again, n) != 0)
        {
            std::fprintf(stderr, "fuzz_packets: the plain datagram a datagram passes as does not pass as itself\n");
            std::abort();
        }
    }
    return 0;
}
