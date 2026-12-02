#pragma once
// Online play (roadmap phase 12, #223): the runtime's connection to the session service.
//
// One UDP socket, connected to the service and to nothing else. Everything goes through it: the
// requests that stand in for the Xbox LIVE side of the game's own session calls (kernel/xsession.cpp)
// and the match traffic of the game's socket (kernel/xnet.cpp), which the service relays between
// the members of one session. A game never learns where another player is: a peer is a virtual
// address the service made up (10.x.y.z), and that is all the game or this code ever holds.
//
// The format is docs/online-protocol.md; tools/session_service.py is the service.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace online
{
    constexpr uint16_t kProtocol = 1;
    constexpr uint16_t kDefaultPort = 31000;
    constexpr size_t kMaxPayload = 1300; // one datagram of match traffic (the game's are 1264 at most)
    constexpr size_t kMaxName = 15;      // a gamertag

    // Requests (the byte after the sequence number)
    enum Op : uint8_t
    {
        kCreate = 1, kJoin = 2, kLeave = 3, kSearch = 4, kSearchId = 5, kQosSet = 6, kQosGet = 7,
        kModify = 8, kState = 9, kCode = 10, kResolve = 11,
    };
    // A reply's status. kNoAnswer is made here, when the service did not answer in time.
    enum Status : uint8_t
    {
        kOk = 0, kBadRequest = 1, kNoSession = 2, kFull = 3, kNotMember = 4, kNotHost = 5, kLimit = 6,
        kNoAnswer = 0xFF,
    };

    struct Config
    {
        std::string server; // host or host:port
        std::string name;   // the gamertag other players see
        std::string identityFile; // where this installation's identity is kept
    };

    // Whether this build has online play at all (CMake's BB_ONLINE). False in every release until
    // the traffic is encrypted: start() then does nothing and returns false.
    bool built();

    // Says hello to the service and waits for its answer, a few seconds at most. False when there
    // is none (the game then runs as it does offline). Once, before the game starts.
    bool start(const Config& config);
    void stop(); // says goodbye and ends the thread
    // Tells the service this game is leaving, so that its session ends now and not when the
    // service has heard nothing for 20 seconds. Once; from every way the process ends.
    void goodbye();

    bool connected();   // the service answered the hello and has been heard from lately
    uint32_t address(); // this game's virtual address, as the guest holds one (10.x.y.z = 0x0Axxyyzz)
    uint64_t xuid();    // this installation's online XUID
    const std::string& name();
    // Called (on the network thread) when connected() changes after start()
    void onConnectionChange(std::function<void(bool)> callback);

    // A request to the service. `done` runs on the network thread, once, with the reply's status
    // and body, or kNoAnswer. Requests are sent one at a time, in the order they were made.
    using Reply = std::function<void(uint8_t status, const uint8_t* body, size_t size)>;
    void request(Op op, std::vector<uint8_t> body, Reply done);
    // The same, waiting for the reply on the calling thread
    uint8_t call(Op op, std::vector<uint8_t> body, std::vector<uint8_t>* reply = nullptr);

    // Match traffic. A peer is the virtual address of another member of this game's session; the
    // service drops what is addressed to anyone else.
    bool sendTo(uint32_t peer, const uint8_t* data, size_t size);
    // The next datagram that arrived, or false. `size` is its length; when that is more than
    // `capacity` the datagram was cut to fit.
    bool receive(uint32_t& peer, uint8_t* out, size_t capacity, size_t& size);
    bool pending(); // a datagram waits

    // Peers this game has been told of (a search result, a session it joined) or heard from. The
    // address calls only ever translate these (XNetXnAddrToInAddr, XNetInAddrToXnAddr).
    void addPeer(uint32_t peer);
    bool isPeer(uint32_t peer);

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
