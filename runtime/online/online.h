#pragma once
// Online play (roadmap phase 12, #223): the runtime's connection to the session service.
//
// One UDP socket, connected to the service and to nothing else, and encrypted: the game knows the
// service's public key beforehand, the two make a Noise handshake (noise.h), and every packet after
// it is sealed and numbered. Everything goes through it: the
// requests that stand in for the Xbox LIVE side of the game's own session calls (kernel/xsession.cpp)
// and the match traffic of the game's socket (kernel/xnet.cpp), which the service relays between
// the members of one session. The match traffic is sealed a second time, with keys only the two
// players hold, so whoever relays it can neither read it nor make any of it. A game never learns
// where another player is: a peer is a virtual address the service made up (10.x.y.z), and that
// is all the game or this code ever holds.
//
// The format is docs/online-protocol.md; tools/session_service.py is the service.
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace online
{
    constexpr uint16_t kProtocol = 3;
    // The revision of this build's online code. Raise it in the same change that fixes a hole
    // another player or a service could use: a service is then told (--min-revision) to take no
    // game older than the fix, so that players who have not updated are kept out of reach. And in
    // a change to how two games play each other: the service only lets games of one revision meet.
    // 2: sessions step at 60 a second (runtime/frame_rate.cpp), not 30.
    // 3: what the other player sent that stops the game's online update ends the match, not the
    //    game (online/peer_guards.h); the service asks for it before strangers meet.
    // 4: the runtime checks the other player's packets before the game reads them
    //    (online/packet_check.h), and both machines keep 1/30 s a frame in a session
    //    (frame_rate.cpp); the service asks for it from the release it comes in.
    constexpr uint16_t kRevision = 4;
    constexpr uint16_t kDefaultPort = 31000;
    constexpr size_t kMaxPayload = 1300; // what the service relays for one datagram of match traffic
    // One datagram of the game's own (its are 1264 at most): the payload less the number and the
    // tag it travels with between the two players (noise.h, kDatagramOverhead)
    constexpr size_t kMaxDatagram = kMaxPayload - 24;
    constexpr size_t kMaxName = 15;      // a gamertag

    // Requests (the byte after the sequence number)
    enum Op : uint8_t
    {
        kCreate = 1, kJoin = 2, kLeave = 3, kSearch = 4, kSearchId = 5, kQosSet = 6, kQosGet = 7,
        kModify = 8, kState = 9, kCode = 10, kResolve = 11, kPeerKey = 12, kReport = 13, kWork = 14,
    };
    // What a report is about (kReport's first byte; docs/online-protocol.md, "Reports"), and what
    // its reply says: u8 kept (0) or not (1), or reported already (2), then u8 what the service's
    // check found: nothing to check (0), confirmed (1), not confirmed (2). kReportCrash: the game
    // crashed in a match with that player, and the player chose to say so (crash_note.h).
    enum ReportKind : uint8_t { kReportFraming = 1, kReportPlayer = 2, kReportCrash = 3 };
    constexpr size_t kMaxReportWords = 120; // a player's own words in a report
    // A reply's status. kNoAnswer is made here, when the service did not answer in time.
    enum Status : uint8_t
    {
        kOk = 0, kBadRequest = 1, kNoSession = 2, kFull = 3, kNotMember = 4, kNotHost = 5, kLimit = 6,
        kOtherGame = 7, // a friend code's session is another game's: the body is that game's tag
        kNoAnswer = 0xFF,
    };

    struct Config
    {
        std::string server; // host or host:port
        std::string name;   // the gamertag other players see; empty: none chosen yet (nameChosen())
        std::string identityFile; // where this installation's identity (its secret key) is kept
        std::string serviceKey;   // the service's public key, 64 hexadecimal characters: nothing is believed without it
        std::array<uint8_t, 16> game{}; // which game this is (game_tag.h): the service keeps different ones apart
        // Called once the socket is open and connected, and before anything is read from it: where
        // the sandbox goes (runtime/sandbox.h), since after this the game takes packets
        std::function<void()> beforeFirstPacket;
    };

    // Whether this build has online play at all (CMake's BB_ONLINE). False in every release until
    // online play is finished (docs/multiplayer.md, "Security"): start() then does nothing and returns false.
    bool built();

    // Makes the handshake with the service and waits for it, a few seconds at most. False when
    // nobody who holds the service's key answers (the game then runs as it does offline). Once,
    // before the game starts.
    bool start(const Config& config);
    void stop(); // says goodbye and ends the thread
    // Tells the service this game is leaving, so that its session ends now and not when the
    // service has heard nothing for 20 seconds. Once; from every way the process ends.
    void goodbye();

    bool connected();   // the service answered the hello and has been heard from lately
    int64_t socketHandle(); // the one socket to the service, or -1 (for the sandbox's check)
    uint32_t address(); // this game's virtual address, as the guest holds one (10.x.y.z = 0x0Axxyyzz)
    uint64_t xuid();    // this installation's online XUID
    // What other players see: the name chosen, or this installation's "Player NNNN" while there is
    // none (a first start, or the service refused the one given) or while the service hides it
    std::string name();
    bool nameChosen();          // the player has a name the service took
    std::string refusedName();  // the name start() was given and the service refused, or empty
    // Changes the name other players see (kernel/online_name.cpp): the game connects again under
    // it, a new handshake as at the start, so the service checks it the same way, and the old
    // connection ends. Only outside a session. `done` runs once, on the network thread, with 0 when
    // the service took the name, kNameNotTaken when it does not take that name (the old one stays,
    // and the game connects again under it), kNoAnswer, or another refusal of the game. False
    // when not connected, the name is not 1 to kMaxName printable ASCII characters, or a change
    // is on its way.
    constexpr uint8_t kNameNotTaken = 3;
    bool rename(const std::string& name, std::function<void(uint8_t status)> done);
    const uint8_t* game(); // this game's tag, 16 bytes
    // Called (on the network thread) when connected() changes after start()
    void onConnectionChange(std::function<void(bool)> callback);

    // A request to the service. `done` runs on the network thread, once, with the reply's status
    // and body, or kNoAnswer. Requests are sent one at a time, in the order they were made.
    using Reply = std::function<void(uint8_t status, const uint8_t* body, size_t size)>;
    void request(Op op, std::vector<uint8_t> body, Reply done);
    // The same, waiting for the reply on the calling thread
    uint8_t call(Op op, std::vector<uint8_t> body, std::vector<uint8_t>* reply = nullptr);

    // Match traffic. A peer is the virtual address of another member of this game's session; the
    // service drops what is addressed to anyone else. At most kMaxDatagram bytes. The first
    // datagrams to a peer wait a moment, while the service is asked for that player's key; false
    // when the service says the peer is no member of this game's session.
    bool sendTo(uint32_t peer, const uint8_t* data, size_t size);
    // The next datagram that arrived, or false. `size` is its length; when that is more than
    // `capacity` the datagram was cut to fit.
    bool receive(uint32_t& peer, uint8_t* out, size_t capacity, size_t& size);
    bool pending(); // a datagram waits

    // Peers this game has been told of (a search result, a session it joined) or heard from (a
    // datagram of theirs that opened under the key the two share). The
    // address calls only ever translate these (XNetXnAddrToInAddr, XNetInAddrToXnAddr).
    void addPeer(uint32_t peer);
    bool isPeer(uint32_t peer);
    std::vector<uint32_t> peers();
    // What one of the match's players sent stopped the game's update (peer_guards.cpp): every
    // peer is cut off, so nothing from them reaches the game and nothing goes to them, and both
    // games then find the other gone. Until the session is left (kernel/xsession.cpp), which
    // calls uncutPeers(). Says how many were cut.
    size_t cutPeers();
    void uncutPeers();
    // The fuzz harness's (BB_FUZZ builds only, #214): connected at `address`, knowing these peers,
    // as a game it loads a capture of was. Nothing goes to a service.
    void setIdentity(uint32_t address, const std::vector<uint32_t>& peers);

    // ---- byte order helpers for request bodies ----
    inline void put8(std::vector<uint8_t>& v, uint8_t x) { v.push_back(x); }
    inline void put16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(uint8_t(x >> 8)); v.push_back(uint8_t(x)); }
    inline void put32(std::vector<uint8_t>& v, uint32_t x) { put16(v, uint16_t(x >> 16)); put16(v, uint16_t(x)); }
    inline void put64(std::vector<uint8_t>& v, uint64_t x) { put32(v, uint32_t(x >> 32)); put32(v, uint32_t(x)); }
    inline void putBytes(std::vector<uint8_t>& v, const void* p, size_t n) { v.insert(v.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
    inline uint16_t get16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
    inline uint32_t get32(const uint8_t* p) { return uint32_t(get16(p)) << 16 | get16(p + 2); }
    inline uint64_t get64(const uint8_t* p) { return uint64_t(get32(p)) << 32 | get32(p + 4); }
}
