// The connection to the session service (online.h): one connected UDP socket and one thread that
// reads it. No guest state is touched here; the kernel's side is kernel/xsession.cpp and xnet.cpp.
//
// Nothing the socket delivers is acted on before it is authenticated, with three exceptions that
// can do no more than a lost packet can: a cookie (16 bytes this side sends back unread), a
// "another protocol version" refusal (believed only while not connected: the game then stays
// offline), and a handshake answer, which the handshake itself checks.
//
// Match traffic is authenticated twice: the packet by the service's key, and the datagram in it
// by the key this game shares with the player it comes from (the players' own keys, noise.h).
// The game is handed a datagram only when both hold.
#include "online.h"
#include "crypto.h"
#include "noise.h"
#include "datagram_check.h"
#include "../log.h"
#include "../kernel/kernel.h"

#ifdef _WIN32
#include <cstdlib>
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
constexpr socket_t kNoSocket = INVALID_SOCKET;
#else
#include <netdb.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
using socket_t = int;
constexpr socket_t kNoSocket = -1;
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace online
{
namespace
{
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;

    // Outside the encryption: game -> service, service -> game
    enum : uint8_t { kHello = 1, kInit = 2, kPacket = 3 };
    enum : uint8_t { kCookie = 0x81, kAnswer = 0x82, kPacketOut = 0x83, kRefused = 0x85 };
    // Inside a packet: from the game, to the game
    enum : uint8_t { kRequest = 2, kData = 3, kPing = 4, kBye = 5, kEcho = 6 };
    enum : uint8_t { kReply = 1, kDataIn = 2, kPong = 3 };
    // The first byte of a handshake's answer; kRefusedProtocol is the unencrypted refusal's reason
    enum : uint8_t { kWelcome = 0, kRefusedProtocol = 1, kRefusedFull = 2, kRefusedName = kNameNotTaken, kRefusedUpdate = 4, kRefusedAddress = 5,
                     kRefusedBanned = 6, kRefusedIdentity = 0xFE };
    // What a welcome's limits byte can say: kept out of matches with strangers (a ban of that scope)
    constexpr uint8_t kLimitStrangers = 0x01;
    constexpr uint8_t kLimitName = 0x02; // its name hidden: others see "Player" and four digits of the XUID
    constexpr uint8_t kLimitNew = 0x04;  // a new installation: strangers once it has solved its puzzle (solvePuzzle)
    constexpr uint16_t kForGood = 0xFFFF; // the days left of a ban without an end

    constexpr size_t kHelloSize = 32, kCookieSize = 16;
    constexpr size_t kHeaderOut = 13; // type, u32 index, u64 counter: what the game sends
    constexpr size_t kHeaderIn = 9;   // type, u64 counter: what it receives
    constexpr size_t kMaxPlain = 1 + 4 + kMaxPayload; // a packet's kind and body: match traffic is the largest
    constexpr char kPrologue[] = "backbreaker-recomp online"; // then the protocol version: both sides hash it into the handshake
    constexpr char kXuidLabel[] = "bb-online xuid";

    constexpr auto kHelloEvery = milliseconds(250);
    constexpr auto kHelloFor = milliseconds(3000);     // start() gives up after this
    constexpr auto kHandshakeFor = milliseconds(2000); // no answer to a handshake: ask for a new cookie and begin again
    constexpr auto kPingEvery = milliseconds(2000);
    constexpr auto kSilence = milliseconds(10000);     // nothing from the service for this long: not connected
    constexpr auto kResendEvery = milliseconds(400);
    constexpr int kTries = 8;                          // then the request has no answer
    constexpr size_t kQueueLimit = 256;                // datagrams waiting for the game; older ones go first
    constexpr size_t kPairWait = 16;                   // datagrams each way that wait while a player's key is asked for
    constexpr size_t kPairsAsking = 8;                 // players whose key is being asked for at once
    constexpr size_t kPairLimit = 4096;                // players met on one connection (a match has one other)
    constexpr auto kPairAskEvery = milliseconds(1000); // a key is asked for no more often
    constexpr int kPairBad = 16;                       // datagrams in a row that don't open: ask whether the key changed


    struct Pending
    {
        uint32_t seq;
        std::vector<uint8_t> packet; // the request as it goes into a packet: sequence number, operation, body
        Reply done;
        int tries = 0;
        Clock::time_point sentAt{};
    };
    struct Datagram
    {
        uint32_t peer;
        std::vector<uint8_t> data;
    };

    socket_t g_socket = kNoSocket;
    std::thread g_thread;
    std::atomic<bool> g_stop{false};
    std::atomic<bool> g_connected{false};
    std::atomic<bool> g_saidGoodbye{false};
    std::atomic<uint32_t> g_address{0};
    uint64_t g_xuid = 0;
    std::string g_server;
    // The name: written by start() and then by the network thread alone (a change of name is
    // applied there), so that thread reads it as it is; any other thread reads it under g_nameLock,
    // which is never held while another lock is taken
    std::mutex g_nameLock;
    std::string g_name, g_refusedName;
    bool g_nameChosen = false;
    struct Rename
    {
        bool active = false, applied = false; // asked for; the network thread has begun the new handshake
        std::string name, previous;
        std::function<void(uint8_t)> done;
    } g_rename;
    bool g_knockNow = false; // network thread: say hello now, not at the next knock
    Clock::time_point g_renameSince{}; // network thread: when the handshake under a new name began
    // Which game this is (game_tag.h): two that differ can't read each other's packets, so the
    // service never shows one the other's sessions
    std::array<uint8_t, 16> g_game{};
    uint8_t g_staticSecret[32], g_staticPublic[32], g_serviceKey[32];
    // For the players' own encryption. New with every handshake (the network thread makes it and
    // is the only one to use the secret): the keys two players share are then never the same on
    // two connections, so no number is ever used twice with a key.
    uint8_t g_matchSecret[32], g_matchPublic[32];

    // The network thread's alone: the way in, and what opens the service's packets
    enum class Link { Hello, Init, Up };
    Link g_link = Link::Hello;
    std::unique_ptr<noise::Initiator> g_handshake;
    std::vector<uint8_t> g_init; // the handshake's first message as sent, to send again
    Clock::time_point g_initSince{}, g_lastHeard{};
    bool g_wasUp = false; // the first connection is start()'s to announce, the later ones this thread's
    uint8_t g_receiveKey[32];
    noise::ReplayWindow g_window;
    bool g_toldRefusal = false;
    uint8_t g_limits = 0; // the latest welcome's (socket thread only)
    // The name the game is given while the service hides the one the player chose: the service
    // shows the same to others, made from the XUID the same way (tools/session_service.py, shown_name)
    std::string g_hiddenName;
    std::atomic<bool> g_nameHidden{ false };

    std::mutex g_sendLock; // what seals this game's packets: any thread sends
    uint8_t g_sendKey[32];
    uint32_t g_index = 0;
    uint64_t g_sent = 0;
    bool g_canSend = false;

    // The players' own keys: one entry for each player this game has exchanged match traffic
    // with on this connection. An entry that has keys stays until the connection ends, so its
    // window keeps refusing datagrams it has taken.
    struct Pair
    {
        bool ready = false;  // keys hold
        bool asking = false; // the service is being asked for the player's key
        uint8_t theirs[32]{};
        noise::PairKeys keys{};
        noise::ReplayWindow window;
        std::deque<std::vector<uint8_t>> out, in; // waiting for the key: the game's datagrams, the player's sealed ones
        Clock::time_point askedAt{};
        int bad = 0;
        bool toldBad = false;
        bool reported = false; // a datagram of this player's was reported to the service (once a player a connection)
    };
    std::mutex g_pairLock; // taken before g_sendLock and g_lock, never after them
    std::map<uint32_t, Pair> g_pairs;
    uint64_t g_pairSent = 0;       // one count for all players and connections: no number twice with any key
    uint64_t g_pairRefused = 0, g_pairToldAt = 1; // datagrams that did not open, and when the log next says so
    uint32_t g_pairGeneration = 0; // which connection the entries belong to

    std::mutex g_lock; // everything below
    std::condition_variable g_changed;
    std::deque<Pending> g_requests; // the front one is on the wire
    std::deque<Datagram> g_incoming;
    std::set<uint32_t> g_peers;
    std::set<uint32_t> g_cut; // cutPeers(): nothing from them reaches the game, nothing goes to them
    uint32_t g_nextSeq = 1;
    uint8_t g_refused = 0;
    uint16_t g_refusedDetail = 0; // after an update refusal the revision wanted, after a ban the days left
    uint64_t g_dropped = 0;
    std::function<void(bool)> g_onChange;

    void closeSocket()
    {
        if (g_socket == kNoSocket) return;
#ifdef _WIN32
        closesocket(g_socket);
#else
        close(g_socket);
#endif
        g_socket = kNoSocket;
    }

    void sendPacket(const uint8_t* p, size_t n)
    {
        // A send can fail (the service is not there: ECONNREFUSED from an earlier packet's ICMP
        // answer): nothing to do about it here, the silence timer notices
        (void)::send(g_socket, (const char*)p, int(n), 0);
    }

    // One encrypted packet: the header (type, index, number) is authenticated with what it carries.
    // The caller holds g_sendLock.
    bool sealAndSend(uint8_t kind, const uint8_t* body, size_t size)
    {
        if (!g_canSend || size > kMaxPlain - 1) return false;
        uint8_t plain[kMaxPlain], packet[kHeaderOut + kMaxPlain + crypto::kTagSize];
        plain[0] = kind;
        if (size) std::memcpy(plain + 1, body, size);
        const uint64_t counter = g_sent++;
        packet[0] = kPacket;
        for (int i = 0; i < 4; i++) packet[1 + i] = uint8_t(g_index >> (24 - i * 8));
        for (int i = 0; i < 8; i++) packet[5 + i] = uint8_t(counter >> (56 - i * 8));
        crypto::seal(packet + kHeaderOut, g_sendKey, counter, packet, kHeaderOut, plain, 1 + size);
        sendPacket(packet, kHeaderOut + 1 + size + crypto::kTagSize);
        return true;
    }

    bool sendSealed(uint8_t kind, const uint8_t* body = nullptr, size_t size = 0)
    {
        std::lock_guard guard(g_sendLock);
        return sealAndSend(kind, body, size);
    }

    // Wait for a packet, at most `ms`. 0 = nothing came.
    int receivePacket(uint8_t* buf, size_t capacity, int ms)
    {
#ifdef _WIN32
        WSAPOLLFD fd{ g_socket, POLLRDNORM, 0 };
        if (WSAPoll(&fd, 1, ms) <= 0) return 0;
#else
        pollfd fd{ g_socket, POLLIN, 0 };
        if (poll(&fd, 1, ms) <= 0) return 0;
#endif
        const auto n = ::recv(g_socket, (char*)buf, int(capacity), 0);
        return n > 0 ? int(n) : 0;
    }

    // This installation's identity: an X25519 secret key, 32 random bytes as hexadecimal, made once
    // and kept in the player's folder, readable by the player only. The service learns the public
    // key in the handshake, which proves this game holds the secret one; the XUID other players
    // see is a hash of the public key, so nobody can claim another installation's.
    // A file that holds no key (damaged, or edited) is never written over: it is moved aside to
    // online_identity.bad and the log says so, since a new key is a new installation to the
    // service. If it can't be moved, this run plays under a key of its own and keeps none.
    bool loadIdentity(const std::string& path, uint8_t secret[32])
    {
        bool have = false;
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (std::ifstream in(path, std::ios::binary); in)
        {
            std::string hex;
            in >> hex;
            if (hex.size() == 64)
            {
                have = true;
                for (size_t i = 0; i < 32 && have; i++)
                {
                    unsigned v = 0;
                    if (!isxdigit((unsigned char)hex[i * 2]) || !isxdigit((unsigned char)hex[i * 2 + 1]) ||
                        std::sscanf(hex.c_str() + i * 2, "%2x", &v) != 1)
                        have = false;
                    secret[i] = uint8_t(v);
                }
            }
            crypto::wipe(hex.data(), hex.size());
        }
        if (have)
        {
            std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec); // a file from before it was a key
            return true;
        }
        if (!crypto::randomBytes(secret, 32)) return false;
        if (exists)
        {
            const std::string aside = path + ".bad";
            std::filesystem::rename(path, aside, ec);
            if (ec)
            {
                warn("[online] %s holds no identity key, and could not be moved aside (%s): this run plays as a new installation, "
                     "and the file is left as it is",
                     path.c_str(), ec.message().c_str());
                return true;
            }
            std::filesystem::permissions(aside, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec);
            warn("[online] %s held no identity key (damaged or edited): it is kept as %s, and this game has a new identity, "
                 "a new installation to the session service",
                 path.c_str(), aside.c_str());
        }
        char hex[65];
        for (size_t i = 0; i < 32; i++) std::snprintf(hex + i * 2, 3, "%02x", secret[i]);
        {
            // Made empty and closed to others before the key goes in
            std::ofstream(path, std::ios::binary | std::ios::trunc);
            std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, ec);
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << hex << '\n';
            if (!out)
                warn("[online] could not write %s: this game gets a new identity at every start", path.c_str());
        }
        crypto::wipe(hex, sizeof hex);
        return true;
    }

    uint64_t xuidOf(const uint8_t publicKey[32])
    {
        uint8_t labelled[sizeof kXuidLabel - 1 + 32], h[6];
        std::memcpy(labelled, kXuidLabel, sizeof kXuidLabel - 1);
        std::memcpy(labelled + sizeof kXuidLabel - 1, publicKey, 32);
        crypto::hashShort(h, sizeof h, labelled, sizeof labelled);
        uint64_t low = 0;
        for (uint8_t b : h) low = low << 8 | b;
        return 0x0009000000000000ull | low; // an online XUID's form
    }

    void setConnected(bool on)
    {
        if (g_connected.exchange(on) == on) return;
        std::function<void(bool)> callback;
        {
            std::lock_guard guard(g_lock);
            callback = g_onChange;
        }
        if (on) info("[online] connected to the session service again");
        else warn("[online] the session service has not answered for %d s: not connected", int(kSilence.count() / 1000));
        if (callback) callback(on);
    }

    // ---- the players' own keys ----

    // The connection ended or a new one began: keys made with the old match key are done with
    void forgetPairs()
    {
        std::lock_guard guard(g_pairLock);
        for (auto& [peer, pair] : g_pairs) crypto::wipe(&pair.keys, sizeof pair.keys);
        g_pairs.clear();
        g_pairGeneration++; // g_pairSent goes on: it costs nothing never to begin a count again
    }

    // The game's datagram to a player, sealed with the key the two share. The caller holds g_pairLock.
    bool sendToPair(uint32_t peer, Pair& pair, const uint8_t* data, size_t size)
    {
        uint8_t body[4 + kMaxPayload];
        body[0] = uint8_t(peer >> 24); body[1] = uint8_t(peer >> 16); body[2] = uint8_t(peer >> 8); body[3] = uint8_t(peer);
        noise::sealDatagram(body + 4, pair.keys.send, g_pairSent++, data, size);
        return sendSealed(kData, body, 4 + size + noise::kDatagramOverhead);
    }

    // A datagram that opened with the key this game shares with a player, and that is not in the
    // game's framing: only that player could have sealed it. The runtime drops it before the game
    // sees it (kernel/xnet.cpp), and tells the service, with the key: that key opens what this
    // player sends this game on this connection and nothing else, and with it the service sees
    // for itself that the bytes it relayed from that player are these (docs/online-protocol.md,
    // "Reports"). A person reviews the report; nothing happens to anyone on its own. Once a player
    // a connection. The caller holds g_pairLock.
    void reportDatagram(uint32_t peer, Pair& pair, const uint8_t* sealed, size_t size)
    {
        pair.reported = true;
        std::vector<uint8_t> body;
        put8(body, kReportFraming);
        put32(body, peer);
        body.insert(body.end(), pair.keys.receive, pair.keys.receive + 32);
        body.insert(body.end(), sealed, sealed + size);
        warn("[online] a datagram from %u.%u.%u.%u opened with the key the two games share and is not in the game's framing: "
             "it is dropped, and reported to the session service for its moderators to review",
             peer >> 24, (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF);
        request(kReport, std::move(body), [](uint8_t status, const uint8_t* p, size_t n) {
            if (status != kOk || n < 2)
                warn("[online] the session service did not take the report (status %u)", status);
            else
                info("[online] the session service %s the report, and %s", p[0] == 0 ? "kept" : p[0] == 2 ? "already had" : "keeps no",
                     p[1] == 1 ? "its check confirmed it" : p[1] == 2 ? "its check did not confirm it" : "did not check it");
        });
    }

    // A player's datagram: handed to the game when it opens. The caller holds g_pairLock.
    void takeFromPair(uint32_t peer, Pair& pair, const uint8_t* sealed, size_t size)
    {
        uint8_t plain[kMaxPayload];
        if (size > kMaxPayload || !noise::openDatagram(plain, pair.keys.receive, pair.window, sealed, size))
        {
            // Changed on the way, sent a second time, or sealed with another key
            if (++g_pairRefused == g_pairToldAt)
            {
                g_pairToldAt *= 10;
                warn("[online] %llu datagram(s) of match traffic did not open with the players' key (changed on the way, sent twice, or "
                     "not from that player): dropped before the game saw them", (unsigned long long)g_pairRefused);
            }
            if (++pair.bad >= kPairBad && !pair.toldBad)
            {
                pair.toldBad = true;
                warn("[online] nothing from %u.%u.%u.%u opens with the key this game shares with that player: asking the service for the key again",
                     peer >> 24, (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF);
            }
            return;
        }
        pair.bad = 0;
        if (!pair.reported && !checkDatagram(plain, size - noise::kDatagramOverhead))
            reportDatagram(peer, pair, sealed, size); // before g_lock: request() takes it
        std::lock_guard guard(g_lock);
        if (g_incoming.size() >= kQueueLimit)
        {
            g_incoming.pop_front(); // the game isn't reading: keep the newest
            if (g_dropped++ == 0) warn("[online] the game isn't reading its socket: the oldest waiting datagrams are dropped");
        }
        if (g_cut.count(peer)) return; // what stopped the game's update came from them (peer_guards.cpp)
        g_incoming.push_back({ peer, std::vector<uint8_t>(plain, plain + size - noise::kDatagramOverhead) });
        g_peers.insert(peer); // only that player could have sealed it
    }

    // The service's answer: the public half of the match key the player gave it in its handshake
    void pairAnswer(uint32_t peer, uint32_t generation, uint8_t status, const uint8_t* body, size_t size)
    {
        std::lock_guard guard(g_pairLock);
        const auto it = g_pairs.find(peer);
        if (generation != g_pairGeneration || it == g_pairs.end()) return; // an answer for an earlier connection
        Pair& pair = it->second;
        pair.asking = false;
        if (status == kOk && size == 32 && !(pair.ready && crypto::equal(pair.theirs, body, 32)))
        {
            noise::PairKeys keys;
            if (noise::pairKeys(keys, g_matchSecret, body))
            {
                // A first key, or another one: another game now has this address
                pair.keys = keys;
                std::memcpy(pair.theirs, body, 32);
                pair.window = noise::ReplayWindow();
                pair.ready = true;
                pair.toldBad = false;
                pair.reported = false; // another player, when the key is another one
                info("[online] match traffic with %u.%u.%u.%u is sealed between the two games (that player's key is %02x%02x%02x%02x...)",
                     peer >> 24, (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF, body[0], body[1], body[2], body[3]);
            }
            else
                warn("[online] the session service gave a key for %u.%u.%u.%u that is no key: no match traffic with that player",
                     peer >> 24, (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF);
            crypto::wipe(&keys, sizeof keys);
        }
        pair.bad = 0;
        if (pair.ready)
        {
            for (const auto& d : pair.out) sendToPair(peer, pair, d.data(), d.size());
            for (const auto& d : pair.in) takeFromPair(peer, pair, d.data(), d.size());
        }
        // Without a key (the player is no member of this game's session, or the service did
        // not answer) the entry stays as the note of when it was asked: not again within a second
        pair.out.clear();
        pair.in.clear();
    }

    // Finds the player's entry, or makes one; null when there is no room. Says whether the service
    // has to be asked for the key now. The caller holds g_pairLock and asks after letting go of it.
    Pair* pairFor(uint32_t peer, Clock::time_point now, bool& ask)
    {
        auto it = g_pairs.find(peer);
        if (it == g_pairs.end())
        {
            size_t asking = 0;
            for (const auto& [other, pair] : g_pairs) asking += pair.asking;
            if (asking >= kPairsAsking) return nullptr;
            if (g_pairs.size() >= kPairLimit) // room from the entries that hold no key
                std::erase_if(g_pairs, [](const auto& entry) { return !entry.second.ready && !entry.second.asking; });
            if (g_pairs.size() >= kPairLimit) return nullptr;
            it = g_pairs.emplace(peer, Pair{}).first;
        }
        Pair& pair = it->second;
        if (!pair.asking && (!pair.ready || pair.bad >= kPairBad) && now - pair.askedAt >= kPairAskEvery)
        {
            pair.asking = true;
            pair.askedAt = now;
            ask = true;
        }
        return &pair;
    }

    void askForPair(uint32_t peer, uint32_t generation)
    {
        std::vector<uint8_t> body;
        put32(body, peer);
        request(kPeerKey, std::move(body), [peer, generation](uint8_t status, const uint8_t* p, size_t n) { pairAnswer(peer, generation, status, p, n); });
    }

    // What a packet carried, after its tag and its number were checked
    void deliver(uint8_t kind, const uint8_t* p, size_t n)
    {
        switch (kind)
        {
        case kReply: // u32 sequence, u8 status, body
            if (n >= 5)
            {
                Pending done;
                {
                    std::lock_guard guard(g_lock);
                    if (g_requests.empty() || g_requests.front().seq != get32(p)) break; // an old one's
                    done = std::move(g_requests.front());
                    g_requests.pop_front();
                }
                if (done.done) done.done(p[4], p + 5, n - 5);
            }
            break;
        case kDataIn: // u32 from, then the datagram as that player sealed it
            if (n >= 4 + noise::kDatagramOverhead && n - 4 <= kMaxPayload)
            {
                const uint32_t peer = get32(p);
                bool ask = false;
                uint32_t generation = 0;
                {
                    std::lock_guard guard(g_pairLock);
                    generation = g_pairGeneration;
                    Pair* pair = pairFor(peer, Clock::now(), ask);
                    if (!pair) break;
                    if (pair->ready) takeFromPair(peer, *pair, p + 4, n - 4);
                    else if (pair->asking && pair->in.size() < kPairWait) pair->in.emplace_back(p + 4, p + n);
                }
                if (ask) askForPair(peer, generation);
            }
            break;
        case kPong:
            // Its token goes straight back: the service takes the time, and that is the round
            // trip to this game that a search shows other players (kernel/xnet.cpp, XNetQosLookup)
            if (n == 4) sendSealed(kEcho, p, 4);
            break;
        default:
            break; // anything unknown: being heard from is all that counts
        }
    }

    void beginAgain(Link link)
    {
        g_link = link;
        g_handshake.reset();
        g_init.clear();
    }

    // A change of name (rename()) ends here: `status` 0 when the service took it. Network thread.
    // Anything else puts the old name back, and the game connects again under it.
    void endRename(uint8_t status)
    {
        std::function<void(uint8_t)> done;
        std::string name;
        {
            std::lock_guard guard(g_nameLock);
            if (status != 0) g_name = g_rename.previous;
            else
            {
                g_nameChosen = true;
                g_refusedName.clear();
            }
            name = g_rename.name;
            done = std::move(g_rename.done);
            g_rename = {};
        }
        if (status == 0) info("[online] the name other players see is \"%s\" now", name.c_str());
        else if (status == kRefusedName) warn("[online] the session service does not take the name \"%s\": the name stays \"%s\"", name.c_str(), g_name.c_str());
        else warn("[online] the name did not change to \"%s\" (%s): it stays \"%s\"", name.c_str(),
                  status == kNoAnswer ? "the session service did not answer" : "the session service refused the game", g_name.c_str());
        if (done) done(status);
    }

    void refuse(uint8_t reason, uint16_t detail = 0)
    {
        std::lock_guard guard(g_lock);
        g_refused = reason;
        g_refusedDetail = detail;
        g_changed.notify_all();
    }

    // ---- a new installation's puzzle (docs/online-protocol.md, "New installations") ----
    // An identity costs nothing to make, so the service lets one it doesn't know play friends at
    // once and strangers (Quick Match, the hosting list) once it has solved a puzzle: tries of
    // Argon2id over its key and a number, until a hash starts with enough zero bits. About a
    // minute of one core, once, on a thread of its own at a low priority, while the player is in
    // the menus. Memory-hard, so that a graphics card makes new identities little faster.
    std::atomic<bool> g_working{false}; // the puzzle's thread runs
    // The last answer, and the puzzle it solves: sent again if a service that forgot this
    // installation (started again without its file) asks the same puzzle (puzzle's thread only)
    uint8_t g_solvedFor[6] = {};
    uint64_t g_answer = 0;
    bool g_haveAnswer = false;

    // Until the service is connected; false when the game is ending
    bool waitConnected()
    {
        while (!g_stop.load(std::memory_order_relaxed))
        {
            if (connected()) return true;
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        return false;
    }

    // Tries numbers from a random one on: true with the one that solves it, false when the game is ending
    bool solve(unsigned bits, uint32_t memoryKiB, unsigned passes, uint64_t& nonce, uint64_t& tries)
    {
        std::unique_ptr<uint64_t[]> work(new (std::nothrow) uint64_t[size_t(memoryKiB) * 128]);
        if (!work || !crypto::randomBytes((uint8_t*)&nonce, sizeof nonce))
        {
            warn("[online] no memory or no random number for this installation's puzzle: matches with strangers wait for the next start");
            return false;
        }
        for (tries = 1; !g_stop.load(std::memory_order_relaxed); tries++, nonce++)
        {
            uint8_t hash[32];
            noise::workHash(hash, work.get(), memoryKiB, passes, g_staticPublic, nonce, g_serviceKey);
            if (noise::solves(hash, bits)) return true;
        }
        return false;
    }

    void solvePuzzle()
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#else
        setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 10); // this thread's alone (Linux keeps one for each)
#endif
        // Asked again if the answer is not taken: the service may have been started again with another puzzle
        for (int round = 0; round < 3 && waitConnected(); round++)
        {
            std::vector<uint8_t> reply;
            uint8_t status = call(kWork, {}, &reply);
            if (status == kNoAnswer)
            {
                round--;
                continue;
            }
            if (status == kOk && reply.empty()) break; // known already
            if (status != kOk || reply.size() != 6 || reply[0] > 24 || get32(&reply[1]) < 8 || get32(&reply[1]) > 262144 ||
                reply[5] < 1 || reply[5] > 4)
            {
                warn("[online] the session service asks for a puzzle this game won't solve (status %u, %zu bytes): matches with "
                     "strangers wait", status, reply.size());
                break;
            }
            const unsigned bits = reply[0], passes = reply[5];
            const uint32_t memory = get32(&reply[1]);
            const auto began = Clock::now();
            uint64_t nonce = g_answer, tries = 0;
            if (!(g_haveAnswer && !std::memcmp(g_solvedFor, reply.data(), 6)) && !solve(bits, memory, passes, nonce, tries)) break;
            const double seconds = std::chrono::duration<double>(Clock::now() - began).count();
            std::memcpy(g_solvedFor, reply.data(), 6);
            g_answer = nonce;
            g_haveAnswer = true;
            // Again while the service is busy with others' answers, or after the connection came back
            for (int sends = 0; sends < 60 && waitConnected(); sends++)
            {
                std::vector<uint8_t> body;
                put64(body, nonce);
                status = call(kWork, std::move(body), &reply);
                if (status != kFull && status != kNoAnswer) break;
                std::this_thread::sleep_for(std::chrono::seconds(5));
            }
            if (status == kOk)
            {
                if (tries)
                    info("[online] this installation's puzzle is solved (%llu tries, %.0f s): Quick Match and the hosting list are open to it",
                         (unsigned long long)tries, seconds);
                else
                    info("[online] the session service took this installation's answer again: Quick Match and the hosting list are open to it");
                break;
            }
            if (status == kLimit && reply.size() >= 2)
            {
                const unsigned days = get16(reply.data());
                warn("[online] the session service lets in only so many new installations from one network a week: matches with "
                     "strangers open to this one in %u day(s) (friend codes work now)", days);
                kernel::postNotice({ "NEW TO ONLINE PLAY",
                                     "Only a few new players can start from one network each week. Friend codes work now; Quick Match "
                                     "and the hosting list open for you in " + std::to_string(days) + (days == 1 ? " day." : " days."), {} });
                break;
            }
            warn("[online] the session service did not take this installation's answer (status %u): asking what the puzzle is again", status);
        }
        g_working = false;
    }

    std::string banLength(uint16_t days)
    {
        return days == kForGood ? "for good" : "for " + std::to_string(days) + (days == 1 ? " more day" : " more days");
    }

    void handle(const uint8_t* p, size_t n, Clock::time_point now)
    {
        switch (p[0])
        {
        case kCookie: // 16 bytes to send back: the service now knows this address is reachable
            if (g_link == Link::Hello && n == 1 + kCookieSize)
            {
                // u16 revision, 16 bytes game, 32 bytes match key, u8 name length, name
                std::vector<uint8_t> payload, prologue(kPrologue, kPrologue + sizeof kPrologue - 1), message;
                if (!crypto::randomBytes(g_matchSecret, 32))
                {
                    refuse(kRefusedIdentity);
                    break;
                }
                crypto::x25519Public(g_matchPublic, g_matchSecret);
                put16(prologue, kProtocol);
                put16(payload, kRevision);
                putBytes(payload, g_game.data(), g_game.size());
                putBytes(payload, g_matchPublic, 32);
                put8(payload, uint8_t(g_name.size()));
                putBytes(payload, g_name.data(), g_name.size());
                g_handshake = std::make_unique<noise::Initiator>(g_staticSecret, g_serviceKey, prologue.data(), prologue.size());
                if (!g_handshake->write(payload.data(), payload.size(), message))
                {
                    beginAgain(Link::Hello);
                    refuse(kRefusedIdentity); // no random bytes, or a service key that is no key
                    break;
                }
                g_init = { kInit };
                put16(g_init, kProtocol);
                putBytes(g_init, p + 1, kCookieSize);
                putBytes(g_init, message.data(), message.size());
                g_link = Link::Init;
                g_initSince = now;
                sendPacket(g_init.data(), g_init.size());
            }
            break;
        case kAnswer: // the handshake's second message
            if (g_link == Link::Init && g_handshake)
            {
                std::vector<uint8_t> payload;
                noise::Keys keys;
                if (!g_handshake->read(p + 1, n - 1, payload, keys)) break; // not from the holder of the service's key
                if (payload.size() == 20 && payload[0] == kWelcome) // u32 index, u32 address, u64 XUID, u8 limits, u16 days
                {
                    if (get64(payload.data() + 9) != g_xuid)
                    {
                        // The service made another XUID from our key than we did: one of the two
                        // computes BLAKE2b wrongly, and nothing built on that can be trusted
                        beginAgain(Link::Hello);
                        refuse(kRefusedIdentity);
                        break;
                    }
                    {
                        std::lock_guard guard(g_sendLock);
                        std::memcpy(g_sendKey, keys.send, 32);
                        g_index = get32(payload.data() + 1);
                        g_sent = 0;
                        g_canSend = true;
                    }
                    std::memcpy(g_receiveKey, keys.receive, 32);
                    forgetPairs();
                    g_window = noise::ReplayWindow();
                    g_address = get32(payload.data() + 5);
                    if (const uint8_t limits = payload[17]; limits != g_limits)
                    {
                        // Said when it changes: at the first connection, or when a ban began or ended
                        const std::string days = banLength(get16(payload.data() + 18));
                        if ((limits ^ g_limits) & kLimitStrangers)
                        {
                            if (limits & kLimitStrangers)
                                warn("[online] the session service keeps this game out of matches with strangers (Quick Match, the hosting list) %s, "
                                     "by its moderators' decision; friend codes still work", days.c_str());
                            else
                                info("[online] the session service no longer keeps this game out of matches with strangers");
                        }
                        if ((limits ^ g_limits) & kLimitName)
                        {
                            g_nameHidden = (limits & kLimitName) != 0;
                            if (limits & kLimitName)
                            {
                                warn("[online] the session service hides the name \"%s\" %s, by its moderators' decision: other players see %s",
                                     g_name.c_str(), days.c_str(), g_hiddenName.c_str());
                                kernel::postNotice({ "YOUR NAME IS HIDDEN",
                                                     "Other players see you as " + g_hiddenName + " " + days + ", by the moderators' decision.", {} });
                            }
                            else
                                info("[online] the session service no longer hides the name \"%s\"", g_name.c_str());
                        }
                        g_limits = limits;
                    }
                    if ((payload[17] & kLimitNew) && !g_working.exchange(true))
                    {
                        info("[online] this installation is new to the session service: it plays friends by friend code now, and "
                             "strangers once it has solved its puzzle (about a minute of one core, once, in the background)");
                        std::thread(solvePuzzle).detach();
                    }
                    beginAgain(Link::Up);
                    g_toldRefusal = false;
                    if (g_rename.applied) endRename(0);
                    g_lastHeard = now;
                    sendSealed(kPing); // the first packet under the new keys: it tells the service the handshake was ours
                    std::lock_guard guard(g_lock);
                    g_refused = 0;
                    g_changed.notify_all();
                }
                else if (!payload.empty() && payload[0] != kWelcome)
                {
                    beginAgain(Link::Hello);
                    const bool renaming = g_rename.applied;
                    if (renaming) endRename(payload[0]); // the old name again
                    if (payload[0] == kRefusedName && (renaming || g_nameChosen))
                    {
                        // Not that name: connected again at once, under the old one or (at the start)
                        // the one made from the XUID, and the player is asked for another
                        // (kernel/online_name.cpp)
                        if (!renaming)
                        {
                            warn("[online] the session service does not take the name \"%s\": playing as %s until another is chosen",
                                 g_name.c_str(), g_hiddenName.c_str());
                            std::lock_guard guard(g_nameLock);
                            g_refusedName = g_name;
                            g_name = g_hiddenName;
                            g_nameChosen = false;
                        }
                        g_knockNow = true;
                    }
                    else refuse(payload[0], payload.size() >= 3 ? get16(payload.data() + 1) : 0);
                }
                crypto::wipe(&keys, sizeof keys);
            }
            break;
        case kRefused: // u8 reason, u16 the service's protocol. Not authenticated: there is no handshake across versions
            if (g_link != Link::Up && n >= 2 && p[1] == kRefusedProtocol) refuse(kRefusedProtocol);
            break;
        case kPacketOut: // u64 counter, then the sealed kind and body
            if (g_link == Link::Up && n >= kHeaderIn + 1 + crypto::kTagSize && n <= kHeaderIn + kMaxPlain + crypto::kTagSize)
            {
                const uint64_t counter = get64(p + 1);
                if (!g_window.fresh(counter)) break; // a recorded packet sent again, or one too old to tell
                uint8_t plain[kMaxPlain];
                if (!crypto::open(plain, g_receiveKey, counter, p, kHeaderIn, p + kHeaderIn, n - kHeaderIn)) break;
                g_window.take(counter);
                g_lastHeard = now;
                deliver(plain[0], plain + 1, n - kHeaderIn - crypto::kTagSize - 1);
            }
            break;
        default:
            break;
        }
    }

    void run()
    {
        uint8_t buf[2048];
        uint8_t hello[kHelloSize] = { kHello, uint8_t(kProtocol >> 8), uint8_t(kProtocol) }; // padded: no answer is larger than what asked for it
        auto lastPing = Clock::now(), lastKnock = Clock::time_point{};
        g_lastHeard = Clock::now();
        while (!g_stop.load(std::memory_order_relaxed))
        {
            const int n = receivePacket(buf, sizeof buf, 20);
            const auto now = Clock::now();
            if (n > 0) handle(buf, size_t(n), now);

            if (g_link == Link::Up)
            {
                if (now - g_lastHeard > kSilence)
                {
                    // Nothing that the service's key sealed for ten seconds: it is gone, or it
                    // forgot us (it was started again). The keys are done with; begin again.
                    {
                        std::lock_guard guard(g_sendLock);
                        g_canSend = false;
                        crypto::wipe(g_sendKey, sizeof g_sendKey);
                    }
                    beginAgain(Link::Hello);
                    forgetPairs();
                    setConnected(false);
                }
                else
                {
                    if (g_wasUp) setConnected(true);
                    g_wasUp = true;
                    if (now - lastPing >= kPingEvery)
                    {
                        lastPing = now;
                        sendSealed(kPing);
                    }
                }
            }
            if (g_link == Link::Up)
            {
                // A change of name asked for: a new handshake under it. The service ends the old
                // connection once the new one is made; until then nothing is lost but a ping.
                std::lock_guard guard(g_nameLock);
                if (g_rename.active && !g_rename.applied)
                {
                    g_rename.applied = true;
                    g_name = g_rename.name;
                    g_renameSince = now;
                    beginAgain(Link::Hello);
                    g_knockNow = true;
                }
            }
            else if (g_rename.applied && now - g_renameSince > kSilence)
            {
                // No answer to the new name: the old one, and the connection is lost, as after
                // any silence that long
                endRename(kNoAnswer);
                beginAgain(Link::Hello);
                forgetPairs();
                setConnected(false);
            }
            if (g_link != Link::Up)
            {
                uint8_t reason;
                uint16_t detail;
                {
                    std::lock_guard guard(g_lock);
                    reason = g_refused;
                    detail = g_refusedDetail;
                }
                const bool refused = reason != 0;
                // A refusal after the first connection (the service now wants a newer game, or is
                // full): say it once, and ask again only now and then
                if (refused && g_wasUp && !g_toldRefusal)
                {
                    g_toldRefusal = true;
                    if (reason == kRefusedBanned)
                        warn("[online] the session service has banned this game %s, by its moderators' decision: not connected",
                             banLength(detail).c_str());
                    else
                        warn("[online] the session service does not take this game back (reason %u): not connected", unsigned(reason));
                }
                if (g_knockNow || now - lastKnock >= (refused ? kSilence : kHelloEvery))
                {
                    g_knockNow = false;
                    lastKnock = now;
                    if (g_link == Link::Init && now - g_initSince > kHandshakeFor) beginAgain(Link::Hello);
                    if (g_link == Link::Hello) sendPacket(hello, sizeof hello);
                    else sendPacket(g_init.data(), g_init.size());
                }
            }

            // The request on the wire: send it, send it again, or give up on it
            Pending failed;
            bool giveUp = false;
            {
                std::lock_guard guard(g_lock);
                if (!g_requests.empty())
                {
                    Pending& r = g_requests.front();
                    if (r.tries == 0 || now - r.sentAt >= kResendEvery)
                    {
                        if (r.tries >= kTries)
                        {
                            failed = std::move(r);
                            g_requests.pop_front();
                            giveUp = true;
                        }
                        else
                        {
                            r.tries++;
                            r.sentAt = now;
                            sendSealed(kRequest, r.packet.data(), r.packet.size());
                        }
                    }
                }
            }
            if (giveUp)
            {
                warn("[online] request %u got no answer from the session service", failed.seq);
                if (failed.done) failed.done(kNoAnswer, nullptr, 0);
            }
        }
    }
}

bool start(const Config& config)
{
    if (!built()) return false; // main() has said why; no socket is opened in such a build
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        warn("[online] Winsock did not start: no online play");
        return false;
    }
#endif
    std::string host = config.server, port = std::to_string(kDefaultPort);
    if (const size_t close = host.find(']'); !host.empty() && host[0] == '[' && close != std::string::npos) // [IPv6 address] or [IPv6 address]:port
    {
        if (close + 2 < host.size() && host[close + 1] == ':') port = host.substr(close + 2);
        host = host.substr(1, close - 1);
    }
    else if (const size_t colon = host.rfind(':'); colon != std::string::npos && host.find(':') == colon) // host:port, not a bare IPv6 address
    {
        port = host.substr(colon + 1);
        host.resize(colon);
    }
    addrinfo hints{}, *found = nullptr;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &found) != 0 || !found)
    {
        warn("[online] the session service's address \"%s\" could not be looked up: no online play", config.server.c_str());
        return false;
    }
    for (addrinfo* a = found; a && g_socket == kNoSocket; a = a->ai_next)
    {
        g_socket = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (g_socket == kNoSocket) continue;
        // Connected: the socket sends to the service and takes packets from the service, and from
        // no one else
        if (::connect(g_socket, a->ai_addr, int(a->ai_addrlen)) != 0) closeSocket();
    }
    freeaddrinfo(found);
    if (g_socket == kNoSocket)
    {
        warn("[online] no socket to the session service at \"%s\": no online play", config.server.c_str());
        return false;
    }

    g_game = config.game;
    g_server = config.server;

    // The service's public key: without it there is nobody to check the answer against, and a
    // game that connected anyway would talk to whoever answers at that address
    bool haveKey = config.serviceKey.size() == 64;
    for (size_t i = 0; i < 32 && haveKey; i++)
    {
        unsigned v = 0;
        if (!isxdigit((unsigned char)config.serviceKey[i * 2]) || !isxdigit((unsigned char)config.serviceKey[i * 2 + 1]) ||
            std::sscanf(config.serviceKey.c_str() + i * 2, "%2x", &v) != 1)
            haveKey = false;
        g_serviceKey[i] = uint8_t(v);
    }
    if (!haveKey)
    {
        warn("[online] no online play: the session service's public key is missing or not 64 hexadecimal characters "
             "(--online-key, or online_server_key in the settings; the service prints it when it starts)");
        closeSocket();
        return false;
    }
    uint8_t (&staticPublic)[32] = g_staticPublic;
    if (!loadIdentity(config.identityFile, g_staticSecret))
    {
        warn("[online] no online play: the system gave no random bytes for a key");
        closeSocket();
        return false;
    }
    crypto::x25519Public(staticPublic, g_staticSecret);
    g_xuid = xuidOf(staticPublic);
    {
        char shown[16];
        std::snprintf(shown, sizeof shown, "Player %04u", unsigned((g_xuid & 0xFFFFFFFFFFFFull) % 10000));
        g_hiddenName = shown;
    }
    {
        // No name chosen yet: the one made from the XUID, which the service shows for a hidden
        // name too, until the player chooses one (kernel/online_name.cpp)
        std::lock_guard guard(g_nameLock);
        g_name.clear();
        for (char c : config.name)
            if (c >= 0x20 && c < 0x7F && g_name.size() < kMaxName) g_name += c;
        g_nameChosen = !g_name.empty();
        if (g_name.empty()) g_name = g_hiddenName;
        g_refusedName.clear();
        g_rename = {};
    }

    if (config.beforeFirstPacket) config.beforeFirstPacket();
    g_stop = false;
    g_thread = std::thread(run);

    const auto deadline = Clock::now() + kHelloFor;
    std::unique_lock lock(g_lock);
    g_changed.wait_until(lock, deadline, [] { return g_address.load() != 0 || g_refused != 0; });
    const uint8_t refused = g_refused;
    const uint16_t detail = g_refusedDetail;
    lock.unlock();
    if (const uint32_t a = g_address.load(); a && !refused)
    {
        g_connected = true;
        std::atexit([] { goodbye(); }); // exit(); the paths that end in _exit call it themselves (main.cpp)
        info("[online] connected to the session service at %s as \"%s\"%s (XUID %016llX, address %u.%u.%u.%u); encrypted, the service's key is %.8s...",
             config.server.c_str(), name().c_str(), nameChosen() ? "" : " (no name chosen yet)", (unsigned long long)g_xuid, a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF,
             config.serviceKey.c_str());
        return true;
    }
    if (refused == kRefusedProtocol)
        warn("[online] the session service at %s speaks another version of the protocol than this build (%u): no online play. "
             "Update the game.", config.server.c_str(), kProtocol);
    else if (refused == kRefusedUpdate)
        warn("[online] the session service at %s takes only a newer game than this one (its online code is revision %u, the service wants %u): "
             "no online play. Update the game.", config.server.c_str(), kRevision, detail);
    else if (refused == kRefusedBanned)
        warn("[online] the session service at %s has banned this game %s, by its moderators' decision: no online play", config.server.c_str(),
             banLength(detail).c_str());
    else if (refused == kRefusedIdentity)
        warn("[online] no online play: the handshake with the session service at %s could not be made (the service's key, or this game's identity)",
             config.server.c_str());
    else if (refused)
        warn("[online] the session service at %s refused this game (%s): no online play", config.server.c_str(),
             refused == kRefusedFull ? "it is full" : refused == kRefusedName ? "it does not take the name"
             : refused == kRefusedAddress ? "too many games are connected from this address" : "no reason given");
    else
        warn("[online] the session service at %s did not answer, or is not the holder of the key %.8s...: no online play", config.server.c_str(),
             config.serviceKey.c_str());
    // A game the service is too old for says so on the screen too: the log is not where a player
    // looks, and the service raises its minimum when a release fixes a hole (--min-revision)
    if (refused == kRefusedProtocol || refused == kRefusedUpdate)
        kernel::postNotice({ "UPDATE THE GAME",
                             "The online server needs a newer version of this game: update it to play online. Everything else works as "
                             "before.", {} });
    stop();
    return false;
}

bool built()
{
#ifdef BB_ONLINE
    return true;
#else
    return false;
#endif
}

void goodbye()
{
    // Arithmetic, one send and a lock that is only tried: this also runs from the handler of a
    // fatal signal, which may have interrupted a thread in the middle of sending. Then there is
    // no goodbye, and the service notices the silence instead.
    if (g_socket == kNoSocket || !g_connected.load() || g_saidGoodbye.exchange(true)) return;
    std::unique_lock lock(g_sendLock, std::try_to_lock);
    if (lock) sealAndSend(kBye, nullptr, 0);
}

void stop()
{
    if (g_socket == kNoSocket) return;
    goodbye();
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
    g_connected = false;
    {
        std::lock_guard guard(g_sendLock);
        g_canSend = false;
        crypto::wipe(g_sendKey, sizeof g_sendKey);
    }
    crypto::wipe(g_receiveKey, sizeof g_receiveKey);
    crypto::wipe(g_matchSecret, sizeof g_matchSecret);
    forgetPairs();
    closeSocket();
}

bool connected() { return g_connected.load(std::memory_order_relaxed); }
int64_t socketHandle() { return g_socket == kNoSocket ? -1 : int64_t(g_socket); }
uint32_t address() { return g_address.load(std::memory_order_relaxed); }
uint64_t xuid() { return g_xuid; }
std::string name()
{
    std::lock_guard guard(g_nameLock);
    return g_nameHidden ? g_hiddenName : g_name;
}

bool nameChosen()
{
    std::lock_guard guard(g_nameLock);
    return g_nameChosen;
}

std::string refusedName()
{
    std::lock_guard guard(g_nameLock);
    return g_refusedName;
}

bool rename(const std::string& name, std::function<void(uint8_t status)> done)
{
    if (!connected() || name.empty() || name.size() > kMaxName) return false;
    for (char c : name)
        if (c < 0x20 || c >= 0x7F) return false;
    std::lock_guard guard(g_nameLock);
    if (g_rename.active) return false;
    g_rename.active = true;
    g_rename.name = name;
    g_rename.previous = g_name;
    g_rename.done = std::move(done);
    info("[online] changing the name other players see from \"%s\" to \"%s\": connecting again under it", g_name.c_str(), name.c_str());
    return true;
}
const uint8_t* game() { return g_game.data(); }

void onConnectionChange(std::function<void(bool)> callback)
{
    std::lock_guard guard(g_lock);
    g_onChange = std::move(callback);
}

void request(Op op, std::vector<uint8_t> body, Reply done)
{
    if (!connected())
    {
        if (done) done(kNoAnswer, nullptr, 0);
        return;
    }
    std::lock_guard guard(g_lock);
    Pending r;
    r.seq = g_nextSeq++;
    put32(r.packet, r.seq);
    put8(r.packet, op);
    r.packet.insert(r.packet.end(), body.begin(), body.end());
    r.done = std::move(done);
    g_requests.push_back(std::move(r));
}

uint8_t call(Op op, std::vector<uint8_t> body, std::vector<uint8_t>* reply)
{
    std::mutex m;
    std::condition_variable cv;
    bool finished = false;
    uint8_t result = kNoAnswer;
    request(op, std::move(body), [&](uint8_t status, const uint8_t* p, size_t n) {
        std::lock_guard guard(m);
        result = status;
        if (reply) reply->assign(p, p + n);
        finished = true;
        cv.notify_all();
    });
    std::unique_lock lock(m);
    cv.wait(lock, [&] { return finished; });
    return result;
}

bool sendTo(uint32_t peer, const uint8_t* data, size_t size)
{
    if (!connected() || size > kMaxDatagram) return false;
    {
        std::lock_guard guard(g_lock);
        if (g_cut.count(peer)) return false;
    }
    bool ask = false, sent = false;
    uint32_t generation = 0;
    {
        std::lock_guard guard(g_pairLock);
        generation = g_pairGeneration;
        Pair* pair = pairFor(peer, Clock::now(), ask);
        if (!pair) return false;
        if (pair->ready) sent = sendToPair(peer, *pair, data, size);
        else if (pair->asking)
        {
            // Until the service has said which key that player has; the game's first datagrams
            // to a player are sent again by the game anyway when they get no answer
            if (pair->out.size() >= kPairWait) pair->out.pop_front();
            pair->out.emplace_back(data, data + size);
            sent = true;
        }
    }
    if (ask) askForPair(peer, generation);
    return sent;
}

bool receive(uint32_t& peer, uint8_t* out, size_t capacity, size_t& size)
{
    std::lock_guard guard(g_lock);
    if (g_incoming.empty()) return false;
    Datagram& d = g_incoming.front();
    peer = d.peer;
    size = d.data.size();
    std::memcpy(out, d.data.data(), std::min(size, capacity));
    g_incoming.pop_front();
    return true;
}

bool pending()
{
    std::lock_guard guard(g_lock);
    return !g_incoming.empty();
}

void addPeer(uint32_t peer)
{
    std::lock_guard guard(g_lock);
    if (!g_cut.count(peer)) g_peers.insert(peer);
}

bool isPeer(uint32_t peer)
{
    std::lock_guard guard(g_lock);
    return g_peers.count(peer) != 0;
}

size_t cutPeers()
{
    std::lock_guard guard(g_lock);
    const size_t n = g_peers.size();
    g_cut.insert(g_peers.begin(), g_peers.end());
    g_peers.clear();
    std::erase_if(g_incoming, [](const Datagram& d) { return g_cut.count(d.peer) != 0; });
    return n;
}

void uncutPeers()
{
    std::lock_guard guard(g_lock);
    g_cut.clear();
}

std::vector<uint32_t> peers()
{
    std::lock_guard guard(g_lock);
    return { g_peers.begin(), g_peers.end() };
}

#if BB_FUZZ
void setIdentity(uint32_t address, const std::vector<uint32_t>& peers)
{
    {
        std::lock_guard guard(g_lock);
        g_peers = { peers.begin(), peers.end() };
    }
    g_address = address;
    g_connected = true;
}
#endif
}
