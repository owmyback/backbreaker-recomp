#pragma once
// The packets of a match datagram from the other player, checked before the game sees them
// (#214; docs/multiplayer.md, "The game's packets"). The framing check (datagram_check.h) keeps
// the game's datagram reader inside the datagram; this goes on to what is in it:
//   - packed game data is unpacked here (inflate.h) and the game is handed the plain datagram, so
//     the game's own unpacker never reads a stream a peer made;
//   - the packets fill the game data exactly, at most five of them;
//   - each packet is of a kind the other side's game sends to this side: the comms layer's
//     own packets and the game's, by type;
//   - each has the reliable bit its kind is sent with, and a data length its sender makes.
// Anything else is dropped, the whole datagram with it: the game reads that as nothing arriving
// that frame, which is what a datagram lost on the way looks like to it.
//
// The kinds and lengths are read from the Title Update 2 senders and checked against every
// datagram of the matches recorded so far (online_record): a length is exact where the sender
// writes fixed fields, a range where it writes lists or the game's own data, and a kind goes to
// one side where its sender runs only on the other (the game tests its own flag first). What a packet's data
// says is the game's business here; the messages inside the game's packets are not checked yet.
// Like the framing check, a rule here must never refuse what a real game sends: a refusal is a
// packet lost for good, and a reliable one lost for good stalls the match until the game gives up.
//
// Header-only and standard C++ only, so tests/packet_check_test.cpp and the fuzz harness check it
// without the game.
#include "datagram_check.h"
#include "inflate.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace online
{
    // Which side of a match this game is: the game's own flags say (0x82B7FF00 on the host,
    // 0x82B7A88B on the game that joined; docs/multiplayer.md). Unknown takes what either side
    // receives.
    enum class Side : uint8_t
    {
        Unknown = 0,
        Host = 1,
        Joined = 2,
    };

    namespace packets
    {
        constexpr size_t kMaxChain = datagram::kMaxBody - 1;    // the packets a plain datagram holds after its marker
        constexpr size_t kMaxPlain = 2 + datagram::kMaxBody;    // a whole plain datagram
        constexpr size_t kMaxPackets = 5;                       // what the game's sender puts in one
        constexpr size_t kMaxData = 1173;                       // a packet's data, the sender's ceiling
        constexpr uint32_t kReliableBit = 0x01000000, kCommsBit = 0x00800000;

        enum class Refusal : uint8_t
        {
            None,
            Framing,  // datagram_check.h said no
            Unpack,   // packed data that isn't one whole zlib stream of a plain datagram's size
            Packets,  // the packets don't fill the game data exactly, or there are more than five
            Kind,     // a type nobody sends in a match between two games of this project
            Side,     // a type the other side never sends to this one
            Reliable, // the reliable bit its kind isn't sent with
            Length,   // a data length its sender doesn't make
        };

        struct Verdict
        {
            Refusal refusal = Refusal::None;
            bool comms = false;  // for Kind, Side, Reliable and Length: the packet refused
            uint8_t type = 0;
            uint16_t length = 0;
            explicit operator bool() const { return refusal == Refusal::None; }
        };

        constexpr uint8_t kToHost = 1, kToJoined = 2, kToBoth = kToHost | kToJoined;

        // The pregame lobby's four places, each a bit and, when a player is in it, 87 more (a XUID,
        // twelve bits of choices, one, two and eight more: sub_821D33A8): 1, 12, 23, 34 or 44 bytes
        inline bool lobbyLength(size_t n)
        {
            for (unsigned players = 0; players <= 4; players++)
                if (n == (4 + 87 * players + 7) / 8) return true;
            return false;
        }

        // One packet: is it of a kind the other side sends this one, as it sends it?
        inline Refusal checkPacket(Side side, bool comms, unsigned type, bool reliable, size_t length)
        {
            uint8_t to = 0;
            bool sentReliable = true, fits = false;
            if (comms)
            {
                // kNmgCommsPacketType_*. Not here: 2, 3 and 10 (about a third machine: a match has
                // two), 6 (voice rides at a datagram's end, and these games have none), 14 and 15
                // (ranked matches' arbitration, which isn't offered)
                switch (type)
                {
                    case 0: // ClientToHost_JoinRequest: the machine and its one user
                        to = kToHost, fits = length == 86;
                        break;
                    case 1: // HostToClientJoinResponse: a refusal, or the session's machines (87 bytes for a
                            // match's two; a two-bit count allows four)
                        to = kToJoined, fits = length == 2 || (length >= 87 && length <= 87 + 3 * 86);
                        break;
                    case 4: // HostToClient_HostLeaving
                        to = kToJoined, fits = length == 0;
                        break;
                    case 5: // ClientToHost_LeaveRequest
                        to = kToHost, sentReliable = false, fits = length == 0;
                        break;
                    case 7: // ACKs: they ride in the header
                    case 8: // Idle
                        to = kToBoth, sentReliable = false, fits = length == 0;
                        break;
                    case 9: // UserDetails: a machine's one user
                        to = kToBoth, fits = length == 42;
                        break;
                    case 11: // DataStream_Request: two 32-bit fields
                        to = kToBoth, fits = length == 8;
                        break;
                    case 12: // DataStream_Response
                        to = kToBoth, fits = length == 9;
                        break;
                    case 13: // DataStream_Data: a piece of the stream
                        to = kToBoth, fits = length >= 1 && length <= kMaxData;
                        break;
                    case 16: // HostToClient_DropPlayers
                    case 18: // HostToClient_SessionStart
                        to = kToJoined, fits = length == 0;
                        break;
                    case 17: // ClientToHost_RemovedDroppedPlayers
                        to = kToHost, fits = length == 0;
                        break;
                    default:
                        return Refusal::Kind;
                }
            }
            else
            {
                // The game's types (sub_822FDA28); it marks a machine that sends it any other and
                // stops reading what that machine sent
                switch (type)
                {
                    case 1: // a list of packet messages, ended by an ID of its own
                        to = kToBoth, fits = length >= 1 && length <= kMaxData;
                        break;
                    case 2: // the pregame lobby's places: the host's (a joining game's lobby sends
                            // packet messages to the host instead)
                        to = kToJoined, fits = lobbyLength(length);
                        break;
                    case 5: // the host's frames
                    case 8: // match statistics (sent only on the host)
                    case 9: // statistics: clear the points scored (the same)
                        to = kToJoined, fits = length >= 1 && length <= kMaxData;
                        break;
                    case 6: // the match stage, six bits (the host's)
                        to = kToJoined, fits = length == 1;
                        break;
                    case 7: // the controllers of the game that joined
                        to = kToHost, fits = length == 26;
                        break;
                    default:
                        return Refusal::Kind;
                }
            }
            if (side == Side::Host && !(to & kToHost)) return Refusal::Side;
            if (side == Side::Joined && !(to & kToJoined)) return Refusal::Side;
            if (reliable != sentReliable) return Refusal::Reliable;
            if (!fits) return Refusal::Length;
            return Refusal::None;
        }

        // The packets of one datagram's game data, unpacked: `size` bytes of them
        inline Verdict checkPackets(const uint8_t* chain, size_t size, Side side)
        {
            if (!chain || size == 0) return { Refusal::Packets };
            size_t at = 0, count = 0;
            while (at < size)
            {
                if (size - at < datagram::kPacketHeader || ++count > kMaxPackets) return { Refusal::Packets };
                const uint32_t flags = uint32_t(chain[at + 4]) << 24 | uint32_t(chain[at + 5]) << 16 | uint32_t(chain[at + 6]) << 8 |
                                       chain[at + 7];
                if ((flags & datagram::kFlagsMask) != datagram::kFlagsValue) return { Refusal::Packets };
                const size_t length = (flags >> 3) & 0x7FF, acks = flags & 7;
                if (length > kMaxData) return { Refusal::Packets };
                const size_t end = at + datagram::kPacketHeader + length + 4 * acks;
                if (end > size) return { Refusal::Packets };
                const bool comms = (flags & kCommsBit) != 0;
                const unsigned type = (flags >> 18) & 0x1F;
                if (const Refusal r = checkPacket(side, comms, type, (flags & kReliableBit) != 0, length); r != Refusal::None)
                    return { r, comms, uint8_t(type), uint16_t(length) };
                at = end;
            }
            return {};
        }

        inline const char* describe(Refusal r)
        {
            switch (r)
            {
                case Refusal::None: return "fine";
                case Refusal::Framing: return "not in the game's framing";
                case Refusal::Unpack: return "packed data that does not unpack to a datagram";
                case Refusal::Packets: return "packets that do not fill it as the game's sender does";
                case Refusal::Kind: return "a type no game of this project sends";
                case Refusal::Side: return "a type the other side never sends this one";
                case Refusal::Reliable: return "a reliable bit its type is not sent with";
                case Refusal::Length: return "a length its sender does not make";
            }
            return "?";
        }
    }

    // What the runtime hands the game for `data` (size bytes), a datagram from the other player of
    // a match: `out` (packets::kMaxPlain bytes or more) gets it with its game data unpacked, marker
    // 0x55, and `outSize` its length. Refused, with nothing in `out`, when the game should never
    // see it (packets::Verdict says why).
    inline packets::Verdict prepareDatagram(const uint8_t* data, size_t size, Side side, uint8_t* out, size_t& outSize)
    {
        using namespace packets;
        outSize = 0;
        if (!out || !checkDatagram(data, size)) return { Refusal::Framing };
        const size_t body = size - 2; // checkDatagram: the length field says so
        size_t chain = 0;
        if (data[2] == datagram::kMarkerPacked)
        {
            if (!inflateZlib(data + 3, body - 1, out + 3, kMaxChain, chain)) return { Refusal::Unpack };
        }
        else
        {
            chain = body - 1;
            std::memcpy(out + 3, data + 3, chain);
        }
        const Verdict verdict = checkPackets(out + 3, chain, side);
        if (!verdict) return verdict;
        out[0] = uint8_t((chain + 1) >> 8);
        out[1] = uint8_t(chain + 1);
        out[2] = datagram::kMarkerPlain;
        outSize = 3 + chain;
        return verdict;
    }
}
