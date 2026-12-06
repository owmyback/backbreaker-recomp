#pragma once
// A zlib stream's inflater (RFC 1950 around RFC 1951), for what the other player of a match sends
// (#214). The game packs a datagram's packets with zlib (marker 0xAA, runtime/online/datagram_check.h)
// and unpacks them with its own copy of zlib (sub_82670D20). The runtime unpacks them here
// first, checks the packets (packet_check.h), and hands the game the plain datagram, so the game's
// unpacker never reads a stream a peer made.
//
// Written for that and nothing else: the output stops at `capacity` (a datagram's worth), every read
// is checked against the input's end, and every step consumes input or writes output, so a stream
// can neither run past either buffer nor loop. Codes are decoded a bit at a time from canonical
// counts (as zlib's contrib/puff does), which is slow and has no tables to get wrong: a datagram is
// a kilobyte. Header-only and standard C++ only, so tests/packet_check_test.cpp checks it without
// the game.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace online
{
    namespace inflate_detail
    {
        constexpr int kMaxBits = 15;     // the longest code deflate has
        constexpr int kMaxLiterals = 286; // literal/length codes a dynamic block may define
        constexpr int kMaxDistances = 30;
        constexpr int kFixedLiterals = 288; // the fixed block's code has two more, never used

        struct Huffman
        {
            uint16_t count[kMaxBits + 1]; // codes of each length; count[0] is the unused symbols
            uint16_t symbol[kFixedLiterals]; // the symbols in canonical order
        };

        class Reader
        {
          public:
            Reader(const uint8_t* in, size_t size, uint8_t* out, size_t capacity)
                : m_in(in), m_size(size), m_out(out), m_capacity(capacity)
            {
            }

            // `n` bits (n <= 16), the first of them in the lowest bit; -1 past the input's end
            int bits(int n)
            {
                uint32_t value = m_bits;
                while (m_count < n)
                {
                    if (m_at == m_size) return -1;
                    value |= uint32_t(m_in[m_at++]) << m_count;
                    m_count += 8;
                }
                m_bits = value >> n;
                m_count -= n;
                return int(value & ((1u << n) - 1));
            }

            // A symbol of `h`, or -1 (no input) or -2 (a code `h` doesn't have)
            int decode(const Huffman& h)
            {
                int code = 0, first = 0, index = 0;
                for (int len = 1; len <= kMaxBits; len++)
                {
                    const int bit = bits(1);
                    if (bit < 0) return -1;
                    code |= bit;
                    const int count = h.count[len];
                    if (code - count < first) return h.symbol[index + (code - first)];
                    index += count;
                    first += count;
                    first <<= 1;
                    code <<= 1;
                }
                return -2;
            }

            // Builds `h` from the code lengths of `n` symbols. 0 when the code is complete, more than
            // 0 when it is incomplete (that many codes are missing), less than 0 when it is
            // over-subscribed (a code no decoder could read)
            static int build(Huffman& h, const uint8_t* lengths, int n)
            {
                std::memset(h.count, 0, sizeof h.count);
                for (int s = 0; s < n; s++) h.count[lengths[s]]++;
                if (h.count[0] == n) return 0; // no codes: complete, though nothing can be decoded
                int left = 1;
                for (int len = 1; len <= kMaxBits; len++)
                {
                    left <<= 1;
                    left -= h.count[len];
                    if (left < 0) return left;
                }
                uint16_t offsets[kMaxBits + 1];
                offsets[1] = 0;
                for (int len = 1; len < kMaxBits; len++) offsets[len + 1] = uint16_t(offsets[len] + h.count[len]);
                for (int s = 0; s < n; s++)
                    if (lengths[s] != 0) h.symbol[offsets[lengths[s]]++] = uint16_t(s);
                return left;
            }

            // A stored block: the bits left in this byte go, then LEN, NLEN and LEN bytes
            bool stored()
            {
                m_bits = 0;
                m_count = 0;
                if (m_size - m_at < 4) return false;
                const size_t len = size_t(m_in[m_at]) | size_t(m_in[m_at + 1]) << 8;
                const size_t nlen = size_t(m_in[m_at + 2]) | size_t(m_in[m_at + 3]) << 8;
                m_at += 4;
                if (len != (~nlen & 0xFFFF)) return false;
                if (m_size - m_at < len || m_capacity - m_written < len) return false;
                std::memcpy(m_out + m_written, m_in + m_at, len);
                m_at += len;
                m_written += len;
                return true;
            }

            // The symbols of a Huffman-coded block, to its end-of-block code
            bool codes(const Huffman& literals, const Huffman& distances)
            {
                static constexpr uint16_t kLengthBase[29] = { 3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                                              31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
                static constexpr uint8_t kLengthExtra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                              2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
                static constexpr uint16_t kDistanceBase[30] = { 1,   2,   3,   4,   5,   7,    9,    13,   17,   25,
                                                                33,  49,  65,  97,  129, 193,  257,  385,  513,  769,
                                                                1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
                static constexpr uint8_t kDistanceExtra[30] = { 0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                                                6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
                for (;;)
                {
                    int symbol = decode(literals);
                    if (symbol < 0) return false;
                    if (symbol < 256)
                    {
                        if (m_written == m_capacity) return false;
                        m_out[m_written++] = uint8_t(symbol);
                        continue;
                    }
                    if (symbol == 256) return true;
                    symbol -= 257;
                    if (symbol >= 29) return false; // 286 and 287: in the fixed code, never meant to be used
                    const int lengthExtra = bits(kLengthExtra[symbol]);
                    if (lengthExtra < 0) return false;
                    const size_t length = size_t(kLengthBase[symbol]) + size_t(lengthExtra);
                    const int d = decode(distances);
                    if (d < 0 || d >= 30) return false;
                    const int distanceExtra = bits(kDistanceExtra[d]);
                    if (distanceExtra < 0) return false;
                    const size_t distance = size_t(kDistanceBase[d]) + size_t(distanceExtra);
                    if (distance > m_written) return false; // before the output's start
                    if (m_capacity - m_written < length) return false;
                    for (size_t i = 0; i < length; i++, m_written++) m_out[m_written] = m_out[m_written - distance];
                }
            }

            bool fixed()
            {
                uint8_t lengths[kFixedLiterals + kMaxDistances];
                int s = 0;
                for (; s < 144; s++) lengths[s] = 8;
                for (; s < 256; s++) lengths[s] = 9;
                for (; s < 280; s++) lengths[s] = 7;
                for (; s < kFixedLiterals; s++) lengths[s] = 8;
                for (; s < kFixedLiterals + kMaxDistances; s++) lengths[s] = 5;
                Huffman literals, distances;
                build(literals, lengths, kFixedLiterals);
                build(distances, lengths + kFixedLiterals, kMaxDistances);
                return codes(literals, distances);
            }

            bool dynamic()
            {
                static constexpr uint8_t kOrder[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
                const int nlen = bits(5), ndist = bits(5), ncode = bits(4);
                if (nlen < 0 || ndist < 0 || ncode < 0) return false;
                const int literalCount = nlen + 257, distanceCount = ndist + 1, codeCount = ncode + 4;
                if (literalCount > kMaxLiterals || distanceCount > kMaxDistances) return false;

                uint8_t lengths[kMaxLiterals + kMaxDistances] = {};
                for (int i = 0; i < codeCount; i++)
                {
                    const int len = bits(3);
                    if (len < 0) return false;
                    lengths[kOrder[i]] = uint8_t(len);
                }
                Huffman lengthCode;
                if (build(lengthCode, lengths, 19) != 0) return false; // the code lengths' own code is complete

                const int total = literalCount + distanceCount;
                std::memset(lengths, 0, sizeof lengths);
                for (int at = 0; at < total;)
                {
                    const int symbol = decode(lengthCode);
                    if (symbol < 0) return false;
                    if (symbol < 16)
                    {
                        lengths[at++] = uint8_t(symbol);
                        continue;
                    }
                    uint8_t value = 0;
                    int repeat;
                    if (symbol == 16)
                    {
                        if (at == 0) return false; // nothing to repeat
                        value = lengths[at - 1];
                        repeat = bits(2);
                        if (repeat < 0) return false;
                        repeat += 3;
                    }
                    else if (symbol == 17)
                    {
                        repeat = bits(3);
                        if (repeat < 0) return false;
                        repeat += 3;
                    }
                    else
                    {
                        repeat = bits(7);
                        if (repeat < 0) return false;
                        repeat += 11;
                    }
                    if (at + repeat > total) return false;
                    while (repeat--) lengths[at++] = value;
                }
                if (lengths[256] == 0) return false; // a block that could never end

                // An incomplete code is allowed only as a single code of one bit (RFC 1951 3.2.7; zlib's
                // rule): a block with one distance, say
                const auto single = [](const Huffman& h, int n) { return n - h.count[0] == 1 && h.count[1] == 1; };
                Huffman literals, distances;
                int err = build(literals, lengths, literalCount);
                if (err < 0 || (err > 0 && !single(literals, literalCount))) return false;
                err = build(distances, lengths + literalCount, distanceCount);
                if (err < 0 || (err > 0 && !single(distances, distanceCount))) return false;
                return codes(literals, distances);
            }

            // Every block, to the one marked last
            bool blocks()
            {
                for (;;)
                {
                    const int last = bits(1), type = bits(2);
                    if (last < 0 || type < 0) return false;
                    const bool ok = type == 0 ? stored() : type == 1 ? fixed() : type == 2 ? dynamic() : false;
                    if (!ok) return false;
                    if (last) return true;
                }
            }

            // The input's place after the deflate data: the rest of a byte that was begun is padding
            size_t at() const { return m_at; }
            size_t written() const { return m_written; }

          private:
            const uint8_t* m_in;
            size_t m_size;
            size_t m_at = 0;
            uint32_t m_bits = 0; // bits read from the input and not used yet...
            int m_count = 0;     // ...how many
            uint8_t* m_out;
            size_t m_capacity;
            size_t m_written = 0;
        };

        inline uint32_t adler32(const uint8_t* data, size_t size)
        {
            uint32_t a = 1, b = 0;
            for (size_t i = 0; i < size; i++)
            {
                a = (a + data[i]) % 65521;
                b = (b + a) % 65521;
            }
            return b << 16 | a;
        }
    }

    // Unpacks the zlib stream `in` (all `size` bytes of it) into `out`, at most `capacity` bytes.
    // False, with `written` unspecified, when it isn't one whole stream: a header zlib wouldn't
    // write (deflate, a window of 32 KB or less, no preset dictionary, the check bits), a block
    // deflate doesn't allow, output past `capacity`, an Adler-32 that doesn't match, or bytes after
    // the stream.
    inline bool inflateZlib(const uint8_t* in, size_t size, uint8_t* out, size_t capacity, size_t& written)
    {
        using namespace inflate_detail;
        written = 0;
        if (!in || !out || size < 2 + 2 + 4) return false; // a header, an empty block at least, the Adler-32
        const unsigned cmf = in[0], flg = in[1];
        if ((cmf & 0x0F) != 8 || (cmf >> 4) > 7) return false;
        if (((cmf << 8) | flg) % 31 != 0) return false;
        if (flg & 0x20) return false; // a preset dictionary: the game's packer has none
        Reader reader(in + 2, size - 2, out, capacity);
        if (!reader.blocks()) return false;
        const size_t at = 2 + reader.at();
        if (size - at != 4) return false; // the Adler-32, and nothing after it
        const uint32_t expected = uint32_t(in[at]) << 24 | uint32_t(in[at + 1]) << 16 | uint32_t(in[at + 2]) << 8 | in[at + 3];
        if (adler32(out, reader.written()) != expected) return false;
        written = reader.written();
        return true;
    }
}
