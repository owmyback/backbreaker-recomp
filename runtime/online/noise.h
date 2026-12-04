#pragma once
// The handshake between a game and the session service, and the numbering of the packets after
// it (docs/online-protocol.md, version 2).
//
// The handshake is Noise_IK_25519_ChaChaPoly_BLAKE2b, as the Noise Protocol Framework's
// specification (revision 34) defines it, with nothing added: the pattern WireGuard uses. The
// game is always the initiator and knows the service's public key beforehand (pinned: a setting);
// the service learns the game's from the first message, encrypted. Two messages, after which both
// hold two keys, one for each direction, that nobody else can know, and each has proof of the
// other's key. This file is the initiator's half only: the game never answers a handshake.
//
// Nothing here touches a socket or guest memory, so tests/noise_test.cpp runs it against the
// published vectors of two other implementations and against the service's own code.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace online::noise
{
    struct Keys
    {
        uint8_t send[32];    // this side's packets
        uint8_t receive[32]; // the other side's
    };

    class Initiator
    {
    public:
        // `staticSecret` is this installation's key, `serviceKey` the service's public one.
        // `ephemeralSecret` is for the tests' vectors: left out, a new one is made (and
        // good() is false if the system gave no random bytes).
        Initiator(const uint8_t staticSecret[32], const uint8_t serviceKey[32], const uint8_t* prologue, size_t prologueSize,
                  const uint8_t* ephemeralSecret = nullptr);
        ~Initiator();
        Initiator(const Initiator&) = delete;
        Initiator& operator=(const Initiator&) = delete;

        bool good() const { return good_; }
        // -> e, es, s, ss, payload. The message is 96 bytes longer than the payload. False when
        // the service's key is not a usable one; once.
        bool write(const uint8_t* payload, size_t size, std::vector<uint8_t>& message);
        // <- e, ee, se, payload. False when the message is not the answer to ours from the holder
        // of the service's key: nothing is kept of it then, and the same Initiator may be shown
        // another candidate (a forged answer must not be able to stop the real one). True once.
        bool read(const uint8_t* message, size_t size, std::vector<uint8_t>& payload, Keys& keys);
        // What both sides hashed: the same on both when the handshake is done (the tests compare)
        const uint8_t* handshakeHash() const { return h_; }

    private:
        void mixHash(const uint8_t* data, size_t size);
        bool mixKey(const uint8_t theirPublic[32], const uint8_t mySecret[32]);

        uint8_t h_[64], ck_[64], k_[32];
        uint8_t s_[32], e_[32], rs_[32];
        bool good_ = true, wrote_ = false, done_ = false;
    };

    // The players' own keys, for the match traffic the service relays between them. Each game
    // makes a key pair for every connection to the service and tells the service the public half
    // in its handshake; the service gives it to the other members of the game's session. Two
    // players then hold the same two keys (one for each direction) without sending each other
    // anything, and the relay, which has neither secret, can't read their packets or make one.
    // What this leans on is the service handing out the right public keys: it could put itself
    // between two players by giving each a key of its own. A relay that is not the service can't.
    struct PairKeys
    {
        uint8_t send[32];
        uint8_t receive[32];
    };
    // False when the other key gives no shared secret (low order) or is this game's own.
    bool pairKeys(PairKeys& keys, const uint8_t mySecret[32], const uint8_t theirPublic[32]);

    // A datagram between two players: u64 number, the sealed datagram, its tag
    constexpr size_t kDatagramOverhead = 8 + 16;
    // `out` gets size + kDatagramOverhead bytes. `counter` must never repeat for a key.
    void sealDatagram(uint8_t* out, const uint8_t key[32], uint64_t counter, const uint8_t* data, size_t size);

    class ReplayWindow;
    // `out` gets size - kDatagramOverhead bytes. False when it is too short, its number was taken
    // before, or its tag is wrong; the window takes the number only when all is right.
    bool openDatagram(uint8_t* out, const uint8_t key[32], ReplayWindow& window, const uint8_t* packet, size_t size);

    // One try at a new installation's puzzle (docs/online-protocol.md, "New installations"):
    // Argon2id of "bb-online work", the game's public key and the number (u64, big-endian), salted
    // with the service's public key. `work` is memoryKiB KiB, 8-byte aligned. The service's is
    // work_hash in tools/session_service.py; tests/noise_test.cpp holds the two to one value.
    void workHash(uint8_t out[32], void* work, uint32_t memoryKiB, uint32_t passes, const uint8_t gameKey[32], uint64_t nonce,
                  const uint8_t serviceKey[32]);
    // Whether a try's hash starts with `bits` zero bits: it solves the puzzle
    bool solves(const uint8_t hash[32], unsigned bits);

    // Which packet numbers have been taken, so that a recorded packet sent again is dropped.
    // Packets may arrive out of order: one up to 255 behind the newest is still taken, once.
    class ReplayWindow
    {
    public:
        static constexpr uint64_t kSize = 256;
        bool fresh(uint64_t counter) const; // not seen and not too old
        void take(uint64_t counter);        // after the packet's tag was checked, never before

    private:
        uint64_t highest_ = 0, seen_[kSize / 64] = {};
        bool any_ = false;
    };
}
