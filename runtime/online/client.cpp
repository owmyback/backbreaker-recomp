// The connection to the session service (online.h): one connected UDP socket and one thread that
// reads it. No guest state is touched here; the kernel's side is kernel/xsession.cpp and xnet.cpp.
#include "online.h"
#include "../log.h"

#ifdef _WIN32
#include <cstdlib>
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
constexpr socket_t kNoSocket = INVALID_SOCKET;
#else
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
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
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <thread>

namespace online
{
namespace
{
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;

    // Packet types: client -> service, service -> client
    enum : uint8_t { kHello = 1, kRequest = 2, kData = 3, kPing = 4, kBye = 5 };
    enum : uint8_t { kWelcome = 0x81, kReply = 0x82, kDataIn = 0x83, kPong = 0x84, kRefused = 0x85 };

    constexpr auto kHelloEvery = milliseconds(250);
    constexpr auto kHelloFor = milliseconds(3000);     // start() gives up after this
    constexpr auto kPingEvery = milliseconds(2000);
    constexpr auto kSilence = milliseconds(10000);     // nothing from the service for this long: not connected
    constexpr auto kResendEvery = milliseconds(400);
    constexpr int kTries = 8;                          // then the request has no answer
    constexpr size_t kQueueLimit = 256;                // datagrams waiting for the game; older ones go first

    // Which executable this game is: two that differ can't read each other's packets, so the
    // service never shows one the other's sessions. For now a name; the compatibility check
    // (docs/multiplayer.md) replaces it with the hash of the executable and the update.
#if BB_TU2
    constexpr char kGame[16] = "BB-TU2";
#else
    constexpr char kGame[16] = "BB-DISC";
#endif

    struct Pending
    {
        uint32_t seq;
        std::vector<uint8_t> packet;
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
    std::string g_name;
    std::vector<uint8_t> g_hello;

    std::mutex g_lock; // everything below
    std::condition_variable g_changed;
    std::deque<Pending> g_requests; // the front one is on the wire
    std::deque<Datagram> g_incoming;
    std::set<uint32_t> g_peers;
    uint32_t g_nextSeq = 1;
    uint8_t g_refused = 0;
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

    // This installation's identity: 32 random bytes, made once and kept in the player's folder.
    // The XUID other players see comes from it, so it stays the same from run to run.
    uint64_t loadIdentity(const std::string& path)
    {
        uint8_t id[32] = {};
        bool have = false;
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
                    if (std::sscanf(hex.c_str() + i * 2, "%2x", &v) != 1) have = false;
                    id[i] = uint8_t(v);
                }
            }
        }
        if (!have)
        {
            std::random_device rd;
            for (auto& b : id) b = uint8_t(rd());
            char hex[65];
            for (size_t i = 0; i < 32; i++) std::snprintf(hex + i * 2, 3, "%02x", id[i]);
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << hex << '\n';
            if (!out)
                warn("[online] could not write %s: this game gets a new identity at every start", path.c_str());
        }
        uint64_t h = 0xCBF29CE484222325ull; // FNV-1a, until the identity is a key pair and this its hash
        for (uint8_t b : id) h = (h ^ b) * 0x100000001B3ull;
        return 0x0009000000000000ull | (h & 0x0000FFFFFFFFFFFFull); // an online XUID's form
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

    void handle(const uint8_t* p, size_t n)
    {
        switch (p[0])
        {
        case kWelcome: // u16 protocol, u32 address
            if (n >= 7)
            {
                g_address = get32(p + 3);
                std::lock_guard guard(g_lock);
                g_changed.notify_all();
            }
            break;
        case kRefused: // u8 reason, u16 the service's protocol
            if (n >= 2)
            {
                std::lock_guard guard(g_lock);
                g_refused = p[1];
                g_changed.notify_all();
            }
            break;
        case kReply: // u32 sequence, u8 status, body
            if (n >= 6)
            {
                Pending done;
                {
                    std::lock_guard guard(g_lock);
                    if (g_requests.empty() || g_requests.front().seq != get32(p + 1)) break; // an old one's
                    done = std::move(g_requests.front());
                    g_requests.pop_front();
                }
                if (done.done) done.done(p[5], p + 6, n - 6);
            }
            break;
        case kDataIn: // u32 from, payload
            if (n >= 5 && n - 5 <= kMaxPayload)
            {
                std::lock_guard guard(g_lock);
                if (g_incoming.size() >= kQueueLimit)
                {
                    g_incoming.pop_front(); // the game isn't reading: keep the newest
                    if (g_dropped++ == 0) warn("[online] the game isn't reading its socket: the oldest waiting datagrams are dropped");
                }
                g_incoming.push_back({ get32(p + 1), std::vector<uint8_t>(p + 5, p + n) });
                g_peers.insert(get32(p + 1)); // the service only passes on a member's packets
            }
            break;
        default:
            break; // kPong and anything unknown: being heard from is all that counts
        }
    }

    void run()
    {
        uint8_t buf[2048];
        auto lastHeard = Clock::now(), lastPing = Clock::now();
        while (!g_stop.load(std::memory_order_relaxed))
        {
            const int n = receivePacket(buf, sizeof buf, 20);
            const auto now = Clock::now();
            if (n > 0)
            {
                lastHeard = now;
                if (g_address.load()) setConnected(true);
                handle(buf, size_t(n));
            }
            else if (now - lastHeard > kSilence)
                setConnected(false);

            if (now - lastPing >= kPingEvery)
            {
                lastPing = now;
                // While not connected the hello is the ping: the service may have forgotten us
                // (it restarted), and a hello from an address it knows changes nothing
                if (g_connected.load()) { const uint8_t ping = kPing; sendPacket(&ping, 1); }
                else sendPacket(g_hello.data(), g_hello.size());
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
                            sendPacket(r.packet.data(), r.packet.size());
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

    g_name.clear();
    for (char c : config.name)
        if (c >= 0x20 && c < 0x7F && g_name.size() < kMaxName) g_name += c;
    if (g_name.empty()) g_name = "Player";
    g_xuid = loadIdentity(config.identityFile);

    // u8 type, u16 protocol, 16 bytes game, u64 xuid, u8 name length, name
    g_hello = { kHello };
    put16(g_hello, kProtocol);
    putBytes(g_hello, kGame, sizeof kGame);
    put64(g_hello, g_xuid);
    put8(g_hello, uint8_t(g_name.size()));
    putBytes(g_hello, g_name.data(), g_name.size());

    g_stop = false;
    g_thread = std::thread(run);

    const auto deadline = Clock::now() + kHelloFor;
    std::unique_lock lock(g_lock);
    while (!g_address.load() && !g_refused && Clock::now() < deadline)
    {
        sendPacket(g_hello.data(), g_hello.size());
        g_changed.wait_for(lock, kHelloEvery);
    }
    const uint8_t refused = g_refused;
    lock.unlock();
    if (const uint32_t a = g_address.load())
    {
        g_connected = true;
        std::atexit([] { goodbye(); }); // exit(); the paths that end in _exit call it themselves (main.cpp)
        info("[online] connected to the session service at %s as \"%s\" (XUID %016llX, address %u.%u.%u.%u)",
             config.server.c_str(), g_name.c_str(), (unsigned long long)g_xuid, a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
        return true;
    }
    if (refused == 1)
        warn("[online] the session service at %s speaks another version of the protocol than this build (%u): no online play. "
             "Update the game.", config.server.c_str(), kProtocol);
    else if (refused)
        warn("[online] the session service at %s refused this game (%s): no online play", config.server.c_str(),
             refused == 2 ? "it is full" : refused == 3 ? "it does not take the name" : "no reason given");
    else
        warn("[online] the session service at %s did not answer: no online play", config.server.c_str());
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
    // One send and two atomics: this also runs from the handler of a fatal signal
    if (g_socket == kNoSocket || !g_connected.load() || g_saidGoodbye.exchange(true)) return;
    const uint8_t bye = kBye;
    sendPacket(&bye, 1);
}

void stop()
{
    if (g_socket == kNoSocket) return;
    goodbye();
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
    g_connected = false;
    closeSocket();
}

bool connected() { return g_connected.load(std::memory_order_relaxed); }
uint32_t address() { return g_address.load(std::memory_order_relaxed); }
uint64_t xuid() { return g_xuid; }
const std::string& name() { return g_name; }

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
    r.packet = { kRequest };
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
    if (!connected() || size > kMaxPayload) return false;
    uint8_t packet[5 + kMaxPayload];
    packet[0] = kData;
    packet[1] = uint8_t(peer >> 24); packet[2] = uint8_t(peer >> 16); packet[3] = uint8_t(peer >> 8); packet[4] = uint8_t(peer);
    std::memcpy(packet + 5, data, size);
    sendPacket(packet, 5 + size);
    return true;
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
    g_peers.insert(peer);
}

bool isPeer(uint32_t peer)
{
    std::lock_guard guard(g_lock);
    return g_peers.count(peer) != 0;
}
}
