// Checks runtime/online/packet_check.h and inflate.h: what the runtime hands the game of a match
// datagram from the other player (#214). The packed vectors were made by Python's zlib (level 9, as
// the game packs); the rest is built here. No game files: real matches are checked by
// tests/fuzz/datagram_check_test.cpp over recordings. Build:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/packet_check_test.cpp -o build/packet_check_test
#include "../runtime/online/packet_check.h"

#include <cstdio>
#include <string>
#include <vector>

using online::Side;
using online::packets::Refusal;

static int failures = 0, checks = 0;

static void expect(bool ok, const std::string& what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what.c_str());
    }
}

namespace
{
    // zlib.compress(chain, 9): a frame, a packet-message list and a header with an acknowledgement
    // (a dynamic Huffman block), and the match stage with an Idle packet (a fixed one)
#include "packet_check_vectors.inc"

    using Bytes = std::vector<uint8_t>;

    // A packet: its header (a sequence number and the flags word), data and acknowledgements
    Bytes packet(bool comms, unsigned type, size_t length, bool reliable = true, unsigned acks = 0)
    {
        const uint32_t flags = 0xAA000000u | (reliable ? 0x01000000u : 0) | (comms ? 0x00800000u : 0) | (type << 18) |
                               uint32_t(length << 3) | acks;
        Bytes p = { 0x00, 0x01, 0x00, 0x2A, uint8_t(flags >> 24), uint8_t(flags >> 16), uint8_t(flags >> 8), uint8_t(flags) };
        for (size_t i = 0; i < length; i++) p.push_back(uint8_t(i * 7));
        for (unsigned i = 0; i < acks * 4; i++) p.push_back(uint8_t(i));
        return p;
    }

    Bytes join(std::initializer_list<Bytes> parts)
    {
        Bytes out;
        for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
        return out;
    }

    // A datagram: the length of its game data, the marker, the game data
    Bytes datagram(uint8_t marker, const Bytes& data)
    {
        Bytes d = { uint8_t((data.size() + 1) >> 8), uint8_t(data.size() + 1), marker };
        d.insert(d.end(), data.begin(), data.end());
        return d;
    }

    uint32_t adler(const Bytes& b) { return online::inflate_detail::adler32(b.data(), b.size()); }

    // A zlib stream of stored blocks, built by hand: a header, each block, the Adler-32
    Bytes stored(const Bytes& data, size_t perBlock = 65535)
    {
        Bytes z = { 0x78, 0x01 };
        size_t at = 0;
        do
        {
            const size_t n = std::min(perBlock, data.size() - at);
            const bool last = at + n == data.size();
            z.push_back(last ? 1 : 0);
            z.push_back(uint8_t(n));
            z.push_back(uint8_t(n >> 8));
            z.push_back(uint8_t(~n));
            z.push_back(uint8_t(~n >> 8));
            z.insert(z.end(), data.begin() + long(at), data.begin() + long(at + n));
            at += n;
        } while (at < data.size());
        const uint32_t a = adler(data);
        for (int s = 24; s >= 0; s -= 8) z.push_back(uint8_t(a >> s));
        return z;
    }

    // Deflate's bits, the first in the lowest bit of each byte: fields go lowest bit first,
    // Huffman codes highest bit first
    struct Bits
    {
        std::vector<int> bits;
        void field(unsigned value, int n) { for (int i = 0; i < n; i++) bits.push_back((value >> i) & 1); }
        void code(unsigned value, int n) { for (int i = n - 1; i >= 0; i--) bits.push_back((value >> i) & 1); }
        // After a zlib header (78 01)
        Bytes stream() const
        {
            Bytes z = { 0x78, 0x01 };
            for (size_t i = 0; i < bits.size(); i += 8)
            {
                uint8_t b = 0;
                for (size_t j = 0; j < 8 && i + j < bits.size(); j++) b |= uint8_t(bits[i + j] << j);
                z.push_back(b);
            }
            return z;
        }
    };

    void appendAdler(Bytes& z, const Bytes& data)
    {
        const uint32_t a = adler(data);
        for (int s = 24; s >= 0; s -= 8) z.push_back(uint8_t(a >> s));
    }

    // A fixed Huffman block: one byte, then `repeats` copies of 258 bytes at distance 1 (a few
    // bytes that inflate to 1 + 258 * repeats)
    Bytes expanding(unsigned repeats, Bytes* inflated = nullptr)
    {
        Bits b;
        b.field(1, 1); // the last block
        b.field(1, 2); // fixed Huffman
        b.code(0x30 + 0x41, 8); // a literal, 'A'
        for (unsigned i = 0; i < repeats; i++)
        {
            b.code(0xC0 + (285 - 280), 8); // length 258
            b.code(0, 5);                  // distance 1
        }
        b.code(0, 7); // the end of the block
        const Bytes out(1 + 258 * size_t(repeats), 0x41);
        Bytes z = b.stream();
        appendAdler(z, out);
        if (inflated) *inflated = out;
        return z;
    }

    struct Result
    {
        online::packets::Verdict verdict;
        Bytes plain;
    };

    Result prepare(const Bytes& d, Side side)
    {
        uint8_t out[online::packets::kMaxPlain];
        size_t size = 0;
        const auto v = online::prepareDatagram(d.data(), d.size(), side, out, size);
        return { v, Bytes(out, out + size) };
    }

    Refusal refusal(const Bytes& d, Side side) { return prepare(d, side).verdict.refusal; }

    bool inflates(const Bytes& z, Bytes& out, size_t capacity = 4096)
    {
        out.assign(capacity, 0);
        size_t n = 0;
        const bool ok = online::inflateZlib(z.data(), z.size(), out.data(), capacity, n);
        out.resize(ok ? n : 0);
        return ok;
    }
}

static void testInflate()
{
    Bytes out;
    expect(inflates(kDynamicChainPacked, out) && out == kDynamicChain, "a dynamic Huffman block inflates to what was packed");
    expect(inflates(kFixedChainPacked, out) && out == kFixedChain, "a fixed Huffman block inflates to what was packed");
    expect(inflates(stored(kDynamicChain), out) && out == kDynamicChain, "a stored block");
    expect(inflates(stored(kDynamicChain, 100), out) && out == kDynamicChain, "several stored blocks");
    expect(inflates(stored({}), out) && out.empty(), "an empty stream");

    // Exactly the capacity, and one byte past it
    expect(inflates(kDynamicChainPacked, out, kDynamicChain.size()) && out == kDynamicChain, "output that fills the capacity");
    expect(!inflates(kDynamicChainPacked, out, kDynamicChain.size() - 1), "output past the capacity is refused");
    expect(!inflates(stored(kDynamicChain), out, kDynamicChain.size() - 1), "a stored block past the capacity is refused");

    // Every shorter stream is refused, and so is one byte more
    bool allShort = true;
    for (const Bytes* z : { &kDynamicChainPacked, &kFixedChainPacked })
        for (size_t n = 0; n < z->size(); n++)
            if (inflates(Bytes(z->begin(), z->begin() + long(n)), out)) allShort = false;
    expect(allShort, "every truncated stream is refused");
    Bytes longer = kDynamicChainPacked;
    longer.push_back(0);
    expect(!inflates(longer, out), "a byte after the Adler-32 is refused");

    // Each bit of the stream changed: refused, or the same bytes come out (the padding after the
    // last block, which deflate ignores, or a code length of a symbol the block doesn't use): no
    // single changed bit gets other bytes past the Adler-32
    size_t changed = 0, same = 0;
    for (size_t i = 0; i < kDynamicChainPacked.size() * 8; i++)
    {
        Bytes z = kDynamicChainPacked;
        z[i / 8] ^= uint8_t(1 << (i % 8));
        if (!inflates(z, out)) continue;
        if (out == kDynamicChain) same++;
        else changed++;
    }
    expect(changed == 0, "no changed bit gets other bytes through (" + std::to_string(changed) + " did)");
    expect(same < 16, "few changed bits leave the same bytes (" + std::to_string(same) + ")");

    // The header
    Bytes z = kFixedChainPacked;
    z[0] = 0x79; // method 9
    expect(!inflates(z, out), "a method other than deflate");
    z = stored(kFixedChain);
    z[0] = 0x88; // a 64 KB window: past what zlib allows
    z[1] = 0x1C; // (0x881C % 31 == 0)
    expect(!inflates(z, out), "a window larger than 32 KB");
    z = stored(kFixedChain);
    z[1] = 0x20 | 0x1D; // a preset dictionary (0x783D % 31 == 0)
    expect(!inflates(z, out), "a preset dictionary");

    // A stored block whose NLEN isn't LEN's complement
    z = stored(kFixedChain);
    z[5] ^= 1;
    expect(!inflates(z, out), "a stored block with a bad NLEN");

    // Block type 3 doesn't exist: header 78 01, then BFINAL 1, BTYPE 11
    expect(!inflates({ 0x78, 0x01, 0x07, 0x00, 0x00, 0x00, 0x01 }, out), "block type 3");

    // A fixed block that copies from before the output's start: literal 'a', then length 3
    // distance 2. Bits, first in the lowest: BFINAL 1, BTYPE 01, 'a' (0x61 + 0x30 in 8 bits,
    // reversed), length code 257 (7 bits 0000001), distance code 1 (5 bits 00001), end (0000000)
    for (unsigned distanceCode : { 0u, 1u })
    {
        Bits b;
        b.field(1, 1);
        b.field(1, 2);
        b.code(0x30 + 'a', 8);
        b.code(1, 7);            // length 3
        b.code(distanceCode, 5); // distance 1, or 2
        b.code(0, 7);
        Bytes z2 = b.stream();
        appendAdler(z2, { 'a', 'a', 'a', 'a' });
        if (distanceCode == 0)
            expect(inflates(z2, out) && out == Bytes({ 'a', 'a', 'a', 'a' }), "a copy from the byte before");
        else
            expect(!inflates(z2, out), "a distance before the output's start is refused");
    }
    expect(inflates(expanding(4), out) && out.size() == 1033, "copies of 258 bytes");

    // Lengths of a dynamic block's code-length code that over-subscribe: 19 codes, all of length 1
    {
        Bits b;
        b.field(1, 1);
        b.field(2, 2);  // dynamic Huffman
        b.field(0, 5);  // 257 literal codes
        b.field(0, 5);  // 1 distance code
        b.field(15, 4); // 19 code-length codes
        for (int i = 0; i < 19; i++) b.field(1, 3);
        Bytes z2 = b.stream();
        for (int i = 0; i < 8; i++) z2.push_back(0);
        expect(!inflates(z2, out), "an over-subscribed code-length code is refused");
    }

    // Arbitrary bytes after a valid header never get past the end of either buffer (the sanitizers
    // say so when they are on) and almost never inflate
    uint32_t seed = 214;
    size_t random = 0;
    for (int i = 0; i < 20000; i++)
    {
        Bytes r = { 0x78, 0xDA };
        const size_t n = 4 + (seed % 120);
        for (size_t j = 0; j < n; j++)
        {
            seed = seed * 1103515245u + 12345u;
            r.push_back(uint8_t(seed >> 16));
        }
        if (inflates(r, out, 64)) random++;
    }
    expect(random == 0, "20000 streams of random bytes: none inflates (" + std::to_string(random) + " did)");
}

static void testPackets()
{
    const Bytes frame = packet(false, 5, 300), messages = packet(false, 1, 3), controllers = packet(false, 7, 26);
    const Bytes ack = packet(true, 7, 0, false, 2), idle = packet(true, 8, 0, false), stage = packet(false, 6, 1);

    // What each side receives
    expect(refusal(datagram(0x55, join({ frame, messages, ack })), Side::Joined) == Refusal::None, "the game that joined takes frames");
    expect(refusal(datagram(0x55, join({ controllers, ack })), Side::Host) == Refusal::None, "the host takes controllers");
    expect(refusal(datagram(0x55, frame), Side::Host) == Refusal::Side, "the host never receives frames");
    expect(refusal(datagram(0x55, controllers), Side::Joined) == Refusal::Side, "the game that joined never receives controllers");
    expect(refusal(datagram(0x55, frame), Side::Unknown) == Refusal::None && refusal(datagram(0x55, controllers), Side::Unknown) == Refusal::None,
           "a game that is neither takes what either side receives");
    expect(refusal(datagram(0x55, packet(true, 0, 86)), Side::Host) == Refusal::None, "a join request to the host");
    expect(refusal(datagram(0x55, packet(true, 0, 86)), Side::Joined) == Refusal::Side, "a join request to the game that joined");
    expect(refusal(datagram(0x55, packet(true, 1, 87)), Side::Joined) == Refusal::None, "a join response, two machines");
    expect(refusal(datagram(0x55, packet(true, 1, 2)), Side::Joined) == Refusal::None, "a join response that refuses");
    expect(refusal(datagram(0x55, packet(true, 1, 50)), Side::Joined) == Refusal::Length, "a join response of a length nobody makes");

    // Types nobody sends in a match of two
    for (unsigned t : { 2u, 3u, 6u, 10u, 14u, 15u, 19u, 31u })
        expect(refusal(datagram(0x55, packet(true, t, 0)), Side::Unknown) == Refusal::Kind, "comms type " + std::to_string(t) + " is refused");
    for (unsigned t : { 0u, 3u, 4u, 10u, 31u })
        expect(refusal(datagram(0x55, packet(false, t, 4)), Side::Unknown) == Refusal::Kind, "game type " + std::to_string(t) + " is refused");

    // Lengths
    expect(refusal(datagram(0x55, packet(false, 7, 27)), Side::Host) == Refusal::Length, "controllers of 27 bytes");
    expect(refusal(datagram(0x55, packet(false, 6, 2)), Side::Joined) == Refusal::Length, "a match stage of 2 bytes");
    // (Data in an unreliable packet: the framing check refuses it plain, these rules packed)
    expect(refusal(datagram(0x55, packet(true, 7, 4, false)), Side::Host) == Refusal::Framing, "an ACKs packet with data");
    expect(refusal(datagram(0xAA, stored(packet(true, 7, 4, false))), Side::Host) == Refusal::Length, "a packed one too");
    for (size_t n : { 1u, 12u, 23u, 34u, 44u })
        expect(refusal(datagram(0x55, packet(false, 2, n)), Side::Joined) == Refusal::None, "a lobby of " + std::to_string(n) + " bytes");
    for (size_t n : { 0u, 2u, 13u, 22u, 24u, 45u })
        expect(refusal(datagram(0x55, packet(false, 2, n)), Side::Joined) == Refusal::Length, "no lobby of " + std::to_string(n) + " bytes");
    expect(refusal(datagram(0x55, packet(true, 13, 1173)), Side::Host) == Refusal::None, "a data stream's full piece");

    // The reliable bit
    expect(refusal(datagram(0xAA, stored(packet(false, 5, 300, false))), Side::Joined) == Refusal::Reliable, "an unreliable frame");
    expect(refusal(datagram(0x55, packet(true, 8, 0, true)), Side::Joined) == Refusal::Reliable, "a reliable Idle");

    // How the packets fill the game data
    expect(refusal(datagram(0x55, join({ idle, idle, idle, idle, idle })), Side::Joined) == Refusal::None, "five packets");
    expect(refusal(datagram(0x55, join({ idle, idle, idle, idle, idle, idle })), Side::Joined) == Refusal::Packets, "six packets");
    Bytes leftover = join({ frame, idle });
    leftover.push_back(0);
    expect(refusal(datagram(0x55, leftover), Side::Joined) == Refusal::Packets, "a byte after the last packet");
    Bytes cut = join({ frame, idle });
    cut.resize(cut.size() + 8);
    expect(refusal(datagram(0x55, cut), Side::Joined) != Refusal::None, "a header without the marker after the last packet");

    // Packed: the game is handed the same packets, plain
    const Bytes chain = join({ frame, messages, ack });
    const Result packed = prepare(datagram(0xAA, stored(chain)), Side::Joined);
    expect(packed.verdict && packed.plain == datagram(0x55, chain), "a packed datagram reaches the game plain");
    const Result vector = prepare(datagram(0xAA, kDynamicChainPacked), Side::Joined);
    expect(vector.verdict && vector.plain == datagram(0x55, kDynamicChain), "zlib's packing reaches the game plain");
    const Result plain = prepare(datagram(0x55, chain), Side::Joined);
    expect(plain.verdict && plain.plain == datagram(0x55, chain), "a plain datagram reaches the game as it came");
    expect(refusal(datagram(0xAA, stored(join({ controllers }))), Side::Joined) == Refusal::Side, "packed packets are checked too");
    Bytes bad = stored(chain);
    bad[bad.size() - 1] ^= 1;
    expect(refusal(datagram(0xAA, bad), Side::Joined) == Refusal::Unpack, "a packed datagram whose Adler-32 is wrong");
    // 1033 bytes fit a plain datagram (and aren't packets), 1291 don't
    expect(refusal(datagram(0xAA, expanding(4)), Side::Joined) == Refusal::Packets, "a packed stream is unpacked before its packets are read");
    expect(refusal(datagram(0xAA, expanding(5)), Side::Joined) == Refusal::Unpack,
           "packed data that would not fit a plain datagram is refused");

    // The framing check still comes first
    expect(refusal({ 0x00, 0x05, 0x55, 1, 2 }, Side::Joined) == Refusal::Framing, "a length field that is not the length");
    expect(refusal({ 0x00, 0x01, 0x33 }, Side::Joined) == Refusal::Framing, "an unknown marker");
}

int main()
{
    testInflate();
    testPackets();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
