#pragma once
// A match datagram the service relayed and the runtime opened, before the game parses it (#214).
// The runtime hands the game only a datagram that fits the game's own framing; anything else it
// drops, as if nothing had arrived (runtime/kernel/xnet.cpp, WSARecvFrom). Header-only and standard
// C++ only, so a test checks it without the game, and the fuzz harness applies it where the runtime
// would (tests/fuzz/fuzz_receive.cpp).
//
// checkDatagram holds the framing rule, which is the game's own (sub_826717F8 reads it, sub_82670D20
// expands the packed kind). A datagram is:
//
//   u16 length      big-endian, the number of bytes that follow it; at most 1210, so a datagram is
//                   at most 1212 bytes and the game's 1264-byte destination always holds it
//   u8  marker      0x55 when the body is the game's packets plain, 0xAA when it is the same packets
//                   deflate-compressed (zlib: 0x78 and a header byte that matches it mod 31)
//   body            plain: a chain of packets, back to back, filling the body; at most 5 bytes of the
//                   body may be left over after the last packet, which is what the game's own walk
//                   bound leaves and the game keeps for next time
//                   packed: the deflate stream of that chain
//
//   A packet is 8 bytes of header followed by what the header says:
//     u32 something, then u32 flags big-endian whose high byte is 0xAA or 0xAB, and the packet is
//     8 + ((flags >> 3) & 0x7FF) + ((flags & 7) << 2) bytes long.
//
// Every part of the chain has to fit in the datagram: that is what keeps the game from reading or
// writing past what it was given. The last few bytes after the final packet are left over, as the
// game itself leaves them.
//
// Tightening it further must never reject a datagram the game's own sender makes; when the framing
// is unclear, accept — a false reject breaks real play, a false accept only leaves the parser where
// it was.
#include <cstddef>
#include <cstdint>

namespace online
{
    namespace datagram
    {
        // The game's own ceiling for a datagram body (sub_826717F8)
        constexpr size_t kMaxBody = 1210;
        constexpr uint8_t kMarkerPlain = 0x55;
        constexpr uint8_t kMarkerPacked = 0xAA;
        // A packet header: 4 bytes, then the flags word whose high byte carries the marker again
        // (0xAA or 0xAB: only its top 7 bits are compared)
        constexpr size_t kPacketHeader = 8;
        constexpr uint32_t kFlagsMask = 0xFE000000;
        constexpr uint32_t kFlagsValue = 0xAA000000;
        // A packet's payload prefix ((flags >> 3) & 0x7FF) only ever rides the 0xAB side of the
        // family, never the 0xAA side: this bit is set whenever the prefix is non-zero. Fitted to
        // the traffic seen (the capture's 512 datagrams and the 124,115 of a friend-code match,
        // 2026-12-03, none of it past the first quarter): should a real game ever send otherwise,
        // its datagram is dropped like any other this check refuses, and the log says so.
        constexpr uint32_t kFlagsPrefixBit = 0x01000000;
    }

    // True when `data` (size bytes) is a datagram the game's framing allows, i.e. one the runtime
    // may hand the game. False when the game should never see it.
    inline bool checkDatagram(const uint8_t* data, size_t size)
    {
        using namespace datagram;
        if (!data || size < 3)
            return false; // the length field and the marker at least

        const size_t body = (size_t(data[0]) << 8) | data[1]; // bytes after the length field
        if (body < 1 || body > kMaxBody)
            return false;
        if (body + 2 != size)
            return false; // the length field says how long the datagram is

        if (data[2] == kMarkerPacked)
        {
            if (body < 3)
                return false; // the marker and a deflate header
            const unsigned cmf = data[3], flg = data[4];
            if ((cmf & 0x0F) != 8) return false; // deflate, the only method the game's zlib uses
            if ((cmf >> 4) > 7) return false; // a window bigger than the game's buffer asks for
            if (((cmf << 8) | flg) % 31 != 0) return false; // the header's own check bits
            return true; // what the stream expands to is the unpacker's business
        }
        if (data[2] != kMarkerPlain)
            return false;

        if (body < 1 + kPacketHeader)
            return false; // a plain body holds whole packets: at least one header

        // The game walks packets while at least 6 bytes remain, and takes what the header says
        // without looking at the datagram's end; here the walk has to stay inside it.
        for (size_t at = 3; at + 5 < size;)
        {
            if (at + kPacketHeader > size)
                return false; // a header that runs past the datagram
            const uint32_t flags = (uint32_t(data[at + 4]) << 24) | (uint32_t(data[at + 5]) << 16) | (uint32_t(data[at + 6]) << 8) |
                                   data[at + 7];
            if ((flags & kFlagsMask) != kFlagsValue)
                return false; // the game drops the datagram itself on this
            const uint32_t prefix = (flags >> 3) & 0x7FF;
            if (prefix != 0 && (flags & kFlagsPrefixBit) == 0)
                return false; // a payload prefix rides only the 0xAB family
            at += kPacketHeader + prefix + ((flags & 7) << 2);
            if (at > size)
                return false; // the packet runs past the datagram
        }
        return true;
    }
}
