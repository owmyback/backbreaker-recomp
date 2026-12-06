// Networking (NetDll_*). Offline, which is how the game runs unless the player turned online play
// on: startup succeeds, there is no Ethernet link, DNS lookups fail and sockets exist but never
// connect or carry data, so the game's online code gives up cleanly instead of crashing on
// unimplemented imports. Signatures, structure layouts and behaviour follow Xenia's xam_net.cc and
// xsocket.h (BSD; docs/licenses/xenia-LICENSE.txt), except wherever a host socket would need a
// network: no real socket is ever opened here.
//
// Online (roadmap phase 12, #223; runtime/online/online.h): the link is up, this machine has an
// address, and the game's one match socket (UDP with the console's VDP protocol, port 1000) carries
// data. It still is no host socket. What the game sends to a peer's address goes to the session
// service, which relays it to that member of the session, and what the service relays here is what
// the game receives. An address the game holds is a virtual one the service made up, so whatever
// the guest asks to send to, a packet can only reach the service and, through it, a member of the
// session this machine is in. Every other socket stays as it is offline.
#include "kernel.h"
#include "objects.h"
#include "import_support.h"
#include "../log.h"
#include "../online/capture.h"
#include "../online/packet_check.h"
#include "../online/guest.h"
#include "../online/qos_payload.h"
#include "../online/record.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace mem;

namespace
{
    // Last error reported to the guest, per host thread (NetDll_WSAGetLastError reads it). Every
    // guest thread is its own host thread, and the game reads the error straight after the failing
    // call on the same thread, which is what makes thread_local enough here.
    thread_local uint32_t t_lastError = 0;
}

// int XNetStartup(u32 Caller, XNetStartupParams* Params)
GUEST_IMPORT(NetDll_XNetStartup)
{
    if (online::connected()) info("[net] XNetStartup: online, through the session service");
    else info("[net] XNetStartup: offline (no network)");
    ctx.r3.u64 = 0;
}

// int XNetCleanup(u32 Caller)
GUEST_IMPORT(NetDll_XNetCleanup) { ctx.r3.u64 = 0; }

// int WSAStartup(u32 Caller, u16 Version, X_WSADATA* Data)
// X_WSADATA { u16 version; u16 version_high; char description[257]; char system_status[129];
//             u16 max_sockets (0x186); u16 max_udpdg (0x188); u32 vendor_info_ptr }
// Values as Xenia's non-Windows path: the requested version, empty strings, 100 sockets, 1024 bytes.
GUEST_IMPORT(NetDll_WSAStartup)
{
    uint32_t version = ctx.r4.u32 & 0xFFFF, data = ctx.r5.u32;
    if (data)
    {
        write16(data + 0x000, uint16_t(version));
        write8(data + 0x004, 0);   // description
        write8(data + 0x105, 0);   // system_status
        write16(data + 0x186, 100);  // max_sockets
        write16(data + 0x188, 1024); // max_udpdg
    }
    ctx.r3.u64 = 0;
}

// int WSACleanup(u32 Caller)
GUEST_IMPORT(NetDll_WSACleanup) { ctx.r3.u64 = 0; }

// int WSAGetLastError()
GUEST_IMPORT(NetDll_WSAGetLastError) { ctx.r3.u64 = t_lastError; }

// WSAEVENT WSACreateEvent(): a manual-reset event, not signaled
GUEST_IMPORT(NetDll_WSACreateEvent) { ctx.r3.u64 = kernel::registerObject(new kernel::Event(true, false)); }

// u32 XNetGetEthernetLinkStatus(u32 Caller): 0 = no link; online, active at 100 Mbit/s (1 | 2)
GUEST_IMPORT(NetDll_XNetGetEthernetLinkStatus) { ctx.r3.u64 = online::connected() ? 3 : 0; }

// u32 XNetGetTitleXnAddr(u32 Caller, XNADDR* Address)
// XNADDR { u32 ina; u32 inaOnline; u16 wPortOnline; u8 abEnet[6]; u8 abOnline[20] }. As Xenia: the
// loopback address, a 0xCC MAC (some network libraries reject an all-zero one), XNET_GET_XNADDR_STATIC.
GUEST_IMPORT(NetDll_XNetGetTitleXnAddr)
{
    uint32_t addr = ctx.r4.u32;
    if (online::connected())
    {
        // This machine's virtual address. The "online" bit is what the game's own address test
        // wants (docs/multiplayer.md, "What gates the menu")
        if (addr) online::writeXnAddr(addr, online::address());
        ctx.r3.u64 = 0x04 | 0x20 | 0x40 | 0x80; // XNET_GET_XNADDR_STATIC | GATEWAY | DNS | ONLINE
        return;
    }
    if (addr)
    {
        write32(addr + 0x00, 0x7F000001); // INADDR_LOOPBACK
        write32(addr + 0x04, 0);
        write16(addr + 0x08, 0);
        fill(addr + 0x0A, 0xCC, 6); // nothing written if the structure isn't guest memory (#113)
        fill(addr + 0x10, 0, 20);
    }
    ctx.r3.u64 = 0x04; // XNET_GET_XNADDR_STATIC
}

// int XNetDnsLookup(u32 Caller, const char* Host, WSAEVENT Event, XNDNS** Result)
// XNDNS { s32 status; u32 cina; in_addr aina[8] }: the lookup completes at once with a non-zero
// (error) status and no addresses, and the event is signaled, as in Xenia.
GUEST_IMPORT(NetDll_XNetDnsLookup)
{
    uint32_t hostName = ctx.r4.u32, event = ctx.r5.u32, result = ctx.r6.u32;
    info("[net] DNS lookup of \"%s\": no network", cstring(hostName, 256).c_str());
    if (result)
    {
        uint32_t dns = virtualAlloc(40, 16); // zeroed
        write32(dns + 0, 1);                 // status: non-zero = error
        write32(result, dns);
    }
    if (event)
    {
        if (auto* e = kernel::objectAs<kernel::Event>(kernel::objectFromHandle(event)))
            kernel::setEvent(e);
        else
            warn("[net] XNetDnsLookup: %08X is not an event", event);
    }
    ctx.r3.u64 = 0;
}

// int XNetDnsRelease(u32 Caller, XNDNS* Dns)
GUEST_IMPORT(NetDll_XNetDnsRelease)
{
    uint32_t dns = ctx.r4.u32;
    if (!dns) { ctx.r3.u64 = 0xC000000D; return; } // STATUS_INVALID_PARAMETER, as Xenia
    virtualFree(dns);
    ctx.r3.u64 = 0;
}

// ---- sockets -------------------------------------------------------------------------
//
// The game uses sockets in three places: a UDP socket it binds at startup (0x8266AFF8), a TCP
// socket that connects to "localhost" when a match loads (0x8243B148), and a TCP socket it binds
// and listens on (0x825ACB8C). Creating them has to succeed - with socket() failing the game crashes
// at startup - so they are real kernel objects whose handle means something, and everything that
// would need a network fails: connect is refused, receives would block, sends are dropped.
namespace
{
    // Winsock error codes, reported through t_lastError. Same numbers Xenia hands to
    // XThread::SetLastError, and the game compares against them (it checks for 10035 after a
    // failed receive at 0x82665B4C).
    constexpr uint32_t WSAEWOULDBLOCK = 10035, WSAECONNREFUSED = 10061, WSAENOTSOCK = 10038;
    constexpr uint32_t WSAEFAULT = 10014, WSAEINVAL = 10022, WSAEMSGSIZE = 10040;

    // ioctlsocket commands. The title uses the BSD encoding (0x8004667E); 0x8004667B is the
    // Windows value Xenia's headers define. Both set non-blocking mode.
    constexpr uint32_t FIONBIO = 0x8004667E, FIONBIO_WIN = 0x8004667B;

    // select never waits longer than this, so a polling loop sleeps instead of spinning a core.
    constexpr uint32_t kSelectCapMs = 100;

    struct Socket : kernel::Object
    {
        uint32_t family, type, protocol;    // as passed to socket()
        bool nonBlocking = false;           // ioctlsocket(FIONBIO)
        bool listening = false;             // listen()
        uint32_t boundAddr = 0, boundPort = 0; // network order, exactly as bind() got them
        Socket(uint32_t f, uint32_t t, uint32_t p)
            : Object(Type::Socket), family(f), type(t), protocol(p) {}
        // The game's match socket: UDP with the console's VDP protocol (game data, then voice).
        // The only socket that carries data, and only online.
        bool match() const { return type == 2 && protocol == 254; }
        static bool isType(Object::Type t) { return t == Object::Type::Socket; }
    };

    // Guards the socket fields and the log bookkeeping below. Separate from the dispatcher lock in
    // objects.cpp; it is never held across a kernel:: call that takes that one. It is not
    // recursive: take it in a tight scope around the field access, and call shouldLog/logAddress
    // after releasing it.
    std::mutex g_netLock;
    std::map<std::string, uint64_t> g_callCounts;

    // Some of these are called every frame: log the first call, then every 1024th with the running
    // total. countOut always gets the call number.
    bool shouldLog(const char* what, uint64_t& countOut)
    {
        std::lock_guard guard(g_netLock);
        uint64_t& n = g_callCounts[what];
        n++;
        countOut = n;
        return n == 1 || (n & 0x3FF) == 0;
    }

    // Which side of a match the game is, as its own flags say (docs/multiplayer.md). Title Update 2's
    // addresses, where online play is; the disc's game is checked as either side.
    online::Side matchSide(const uint8_t* base)
    {
#if BB_TU2
        const bool hosting = base[0x82B7FF00] != 0, joined = base[0x82B7A88B] != 0;
        return hosting == joined ? online::Side::Unknown : hosting ? online::Side::Host : online::Side::Joined;
#else
        (void)base;
        return online::Side::Unknown;
#endif
    }

    // Resolve the handle and check it is a live socket; anything else sets WSAENOTSOCK. The handle
    // stays valid until closesocket, which drops it from the kernel handle table.
    Socket* socketFromHandle(uint32_t handle)
    {
        Socket* s = kernel::objectAs<Socket>(kernel::objectFromHandle(handle));
        if (!s)
            t_lastError = WSAENOTSOCK;
        return s;
    }

    // Same question without the side effect: select checks its fd_sets for information only, and
    // must not leave WSAENOTSOCK behind for a later NetDll_WSAGetLastError.
    bool isSocket(uint32_t handle)
    {
        return kernel::objectAs<Socket>(kernel::objectFromHandle(handle)) != nullptr;
    }

    const char* sockTypeName(uint32_t t) { return t == 1 ? "STREAM" : t == 2 ? "DGRAM" : "raw"; }

    // "a.b.c.d" -> 0xAABBCCDD. The guest keeps addresses in network order (XNetGetTitleXnAddr
    // writes 0x7F000001 for loopback), so the parsed value is returned as-is.
    uint32_t parseIPv4(const char* s)
    {
        if (!s || !*s)
            return 0; // hardware inet_addr gives 0 for an empty string, not -1 (as Xenia noted)
        uint32_t value = 0, parts = 0;
        while (parts < 4)
        {
            char* end = nullptr;
            unsigned long part = std::strtoul(s, &end, 10);
            if (end == s || part > 255)
                return 0xFFFFFFFF; // INADDR_NONE
            value = (value << 8) | uint32_t(part);
            parts++;
            if (!*end)
                break;
            if (*end != '.')
                return 0xFFFFFFFF;
            s = end + 1;
        }
        return parts == 4 ? value : 0xFFFFFFFF; // strict dotted quad; no "1.2" shorthand
    }

    // Log the guest's XSOCKADDR_IN { be16 family; be16 port; be32 addr; char zero[8] }.
    void logAddress(const char* what, uint32_t name)
    {
        if (!name) { info("[net] %s: null address", what); return; }
        uint32_t addr = read32(name + 4), port = read16(name + 2);
        info("[net] %s: family %u, %u.%u.%u.%u:%u", what, read16(name),
             addr >> 24, (addr >> 16) & 0xFF, (addr >> 8) & 0xFF, addr & 0xFF, port);
    }

    // fd_set as the guest lays it out (Xenia's x_fd_set): { be32 fd_count; be32 fd_array[64] }.
    // Returns the number of entries to look at, clamped the way Xenia clamps it.
    uint32_t fdSetCount(uint32_t set)
    {
        if (!set) return 0;
        return read32(set) > 64 ? 64 : read32(set);
    }
}

// int socket(u32 Caller, u32 Af, u32 Type, u32 Protocol): a new kernel object, so every socket gets
// a distinct handle. Creation never fails offline - the title crashes if it does.
GUEST_IMPORT(NetDll_socket)
{
    uint32_t family = ctx.r4.u32, type = ctx.r5.u32, protocol = ctx.r6.u32;
    uint32_t handle = kernel::registerObject(new Socket(family, type, protocol));
    info("[net] socket(family %u, type %s, protocol %u) -> handle %08X (no network: it will never connect)",
         family, sockTypeName(type), protocol, handle);
    ctx.r3.u64 = handle;
}

// int closesocket(u32 Caller, u32 S): releases the handle; later calls with it give WSAENOTSOCK.
GUEST_IMPORT(NetDll_closesocket)
{
    uint32_t handle = ctx.r4.u32;
    if (!socketFromHandle(handle)) { ctx.r3.s64 = -1; return; }
    kernel::closeHandle(handle);
    if (uint64_t n; shouldLog("closesocket", n))
        info("[net] closesocket(%08X)", handle);
    ctx.r3.u64 = 0;
}

// int shutdown(u32 Caller, u32 S, int How)
GUEST_IMPORT(NetDll_shutdown)
{
    uint32_t handle = ctx.r4.u32;
    Socket* s = socketFromHandle(handle);
    if (!s) { ctx.r3.s64 = -1; return; }
    {
        std::lock_guard guard(g_netLock);
        s->listening = false;
    }
    ctx.r3.u64 = 0;
    if (uint64_t n; shouldLog("shutdown", n))
        info("[net] shutdown(%08X, how %d)", handle, int(ctx.r5.u32));
}

// int setsockopt(u32 Caller, u32 S, u32 Level, u32 OptName, void* OptVal, u32 OptLen):
// accepted and remembered where it matters (see ioctlsocket for non-blocking mode). The game asks
// for SOL_SOCKET/0xFFFF (SO_BROADCAST, from 0x8266B02C and 0x825ACBAC) among others; with no
// network there is nothing to apply them to.
GUEST_IMPORT(NetDll_setsockopt)
{
    Socket* s = socketFromHandle(ctx.r4.u32);
    if (!s) { ctx.r3.s64 = -1; return; }
    ctx.r3.u64 = 0;
    if (uint64_t n; shouldLog("setsockopt", n))
        info("[net] setsockopt(level %u, option %04X, %u bytes) accepted (nothing to configure: no network)",
             ctx.r5.u32, ctx.r6.u32, ctx.r8.u32);
}

// int ioctlsocket(u32 Caller, u32 S, u32 Cmd, u32* Arg): FIONBIO is the one the game uses, twice,
// right after creating a socket (from 0x8266B07C and 0x8243B1A4).
GUEST_IMPORT(NetDll_ioctlsocket)
{
    uint32_t handle = ctx.r4.u32, cmd = ctx.r5.u32, arg = ctx.r6.u32;
    Socket* s = socketFromHandle(handle);
    if (!s) { ctx.r3.s64 = -1; return; }
    if (cmd == FIONBIO || cmd == FIONBIO_WIN)
    {
        uint32_t on = arg ? read32(arg) : 0;
        {
            std::lock_guard guard(g_netLock);
            s->nonBlocking = on != 0;
        }
        ctx.r3.u64 = 0;
        if (uint64_t n; shouldLog("ioctlsocket", n))
            info("[net] ioctlsocket(%08X, FIONBIO): %s", handle, s->nonBlocking ? "non-blocking" : "blocking");
        return;
    }
    ctx.r3.u64 = 0;
    if (uint64_t n; shouldLog("ioctlsocket?", n))
        warn("[net] ioctlsocket(%08X, command %08X): not FIONBIO, ignored", handle, cmd);
}

// int bind(u32 Caller, u32 S, XSOCKADDR_IN* Name, u32 NameLen): recorded, never given to a host
// stack (XSOCKADDR_IN is Xenia's layout: be16 family, be16 port, be32 address, 8 zero bytes).
GUEST_IMPORT(NetDll_bind)
{
    uint32_t handle = ctx.r4.u32, name = ctx.r5.u32;
    Socket* s = socketFromHandle(handle);
    if (!s) { ctx.r3.s64 = -1; return; }
    if (name)
    {
        std::lock_guard guard(g_netLock);
        s->boundPort = read16(name + 2);
        s->boundAddr = read32(name + 4);
    }
    ctx.r3.u64 = 0;
    if (uint64_t n; shouldLog("bind", n)) logAddress("bind", name);
}

// int connect(u32 Caller, u32 S, XSOCKADDR* Name, u32 NameLen): refused. The game's match-load path
// (0x8243B148) connects to "localhost" and, on SOCKET_ERROR here, closes the socket and moves on.
GUEST_IMPORT(NetDll_connect)
{
    Socket* s = socketFromHandle(ctx.r4.u32);
    if (!s) { ctx.r3.s64 = -1; return; }
    if (uint64_t n; shouldLog("connect", n)) logAddress("connect (refused: no network)", ctx.r5.u32);
    t_lastError = WSAECONNREFUSED;
    ctx.r3.s64 = -1;
}

// int listen(u32 Caller, u32 S, int Backlog): succeeds; nothing will ever arrive to accept.
GUEST_IMPORT(NetDll_listen)
{
    uint32_t handle = ctx.r4.u32;
    Socket* s = socketFromHandle(handle);
    if (!s) { ctx.r3.s64 = -1; return; }
    {
        std::lock_guard guard(g_netLock);
        s->listening = true;
    }
    ctx.r3.u64 = 0;
    if (uint64_t n; shouldLog("listen", n))
        info("[net] listen(%08X, backlog %d): listening, but nothing can connect (no network)", handle, int(ctx.r5.u32));
}

// int accept(u32 Caller, u32 S, XSOCKADDR* Addr, u32* AddrLen): would block - no connection is
// pending, and none can become one. Never blocks a guest thread.
GUEST_IMPORT(NetDll_accept)
{
    Socket* s = socketFromHandle(ctx.r4.u32);
    if (!s) { ctx.r3.s64 = -1; return; }
    t_lastError = WSAEWOULDBLOCK;
    if (uint64_t n; shouldLog("accept", n))
        info("[net] accept(%08X): no connection pending -> WSAEWOULDBLOCK", ctx.r4.u32);
    ctx.r3.s64 = -1;
}

// int select(u32 Caller, int Nfds, fd_set* Read, fd_set* Write, fd_set* Except, timeval* Timeout):
// no socket is ever ready. The sets come back empty (fd_count 0) after waiting the given timeout,
// capped at 100 ms, so the game's polling loop sleeps instead of spinning a core. A handle in a set
// that is not a live socket is skipped rather than failing the whole call, so a stale fd_set cannot
// wedge the loop.
GUEST_IMPORT(NetDll_select)
{
    uint32_t sets[3] = { ctx.r5.u32, ctx.r6.u32, ctx.r7.u32 };
    uint32_t timeout = ctx.r8.u32;

    uint64_t ms = timeout ? uint64_t(read32(timeout)) * 1000 + read32(timeout + 4) / 1000 : kSelectCapMs;
    if (ms > kSelectCapMs) ms = kSelectCapMs;

    for (uint32_t set : sets)
        for (uint32_t i = 0, n = fdSetCount(set); i < n; i++)
        {
            uint32_t handle = read32(set + 4 + i * 4);
            if (!isSocket(handle))
            {
                if (uint64_t n2; shouldLog("select!", n2))
                    warn("[net] select: %08X in an fd_set is not a socket, ignored", handle);
            }
        }

    for (uint32_t set : sets)
        if (set) write32(set, 0); // fd_count = 0: nothing ready

    if (ms) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    if (uint64_t n; shouldLog("select", n))
        info("[net] select: nothing ready after %llu ms (no network)", (unsigned long long)ms);
    ctx.r3.u64 = 0; // 0 = the timeout elapsed with no socket ready
}

// int __WSAFDIsSet(u32 S, fd_set* Set): the FD_ISSET helper, called alongside select while a match
// runs. Xenia walks the guest fd_set here; offline the answer is always no, because no socket is
// ever ready - which is what the loop over a set select just emptied would give anyway (select
// writes fd_count 0). Kept as a constant so it stays right for a set the game filled itself: a
// membership answer would tell the game a socket was readable and send it spinning on
// WSAEWOULDBLOCK. The handle is still read, so the call shape is unchanged if sockets ever carry data.
GUEST_IMPORT(NetDll___WSAFDIsSet)
{
    if (uint64_t n; shouldLog("__WSAFDIsSet", n))
        info("[net] __WSAFDIsSet(%08X): never ready (no network)", ctx.r3.u32);
    ctx.r3.u64 = 0;
}

// int recv(u32 Caller, u32 S, void* Buf, u32 Len, int Flags): nothing arrives, so it would block.
GUEST_IMPORT(NetDll_recv)
{
    if (!socketFromHandle(ctx.r4.u32)) { ctx.r3.s64 = -1; return; }
    t_lastError = WSAEWOULDBLOCK;
    if (uint64_t n; shouldLog("recv", n))
        info("[net] recv(%08X, %u bytes): nothing has arrived -> WSAEWOULDBLOCK", ctx.r4.u32, ctx.r6.u32);
    ctx.r3.s64 = -1;
}

// int recvfrom(u32 Caller, u32 S, void* Buf, u32 Len, int Flags, XSOCKADDR_IN* From, u32* FromLen)
GUEST_IMPORT(NetDll_recvfrom)
{
    if (!socketFromHandle(ctx.r4.u32)) { ctx.r3.s64 = -1; return; }
    t_lastError = WSAEWOULDBLOCK;
    if (uint64_t n; shouldLog("recvfrom", n))
        info("[net] recvfrom(%08X, %u bytes): nothing has arrived -> WSAEWOULDBLOCK", ctx.r4.u32, ctx.r6.u32);
    ctx.r3.s64 = -1;
}

// int WSARecvFrom(u32 Caller, u32 S, XWSABUF* Buffers, u32 Count, u32* NumRecv, u32* Flags,
//                 XSOCKADDR_IN* From, XWSAOVERLAPPED* Overlapped, void* CompletionRoutine)
// XWSABUF { be32 len; be32 buf_ptr }. Fails at once rather than leaving the game waiting on the
// overlapped event forever, which is what Xenia does for the same reason.
GUEST_IMPORT(NetDll_WSARecvFrom)
{
    Socket* s = socketFromHandle(ctx.r4.u32);
    if (!s) { ctx.r3.s64 = -1; return; }
    if (s->match() && online::connected())
    {
        // The next datagram the service relayed from a member of this machine's session. The
        // game reads without blocking, every frame (sub_826717F8), with no overlapped.
        const uint32_t buffers = ctx.r5.u32, count = std::min<uint32_t>(ctx.r6.u32, 16), numRecv = ctx.r7.u32,
                       flags = ctx.r8.u32, from = ctx.r9.u32, fromLen = ctx.r10.u32;
        uint8_t data[online::kMaxDatagram];
        size_t size = 0;
        uint32_t peer = 0;
        if (!span(buffers, count * 8ull) || (numRecv && !span(numRecv, 4)) || (from && !span(from, 16)))
        {
            t_lastError = WSAEFAULT;
            ctx.r3.s64 = -1;
            return;
        }
        if (!online::receive(peer, data, sizeof data, size))
        {
            if (numRecv) write32(numRecv, 0);
            t_lastError = WSAEWOULDBLOCK;
            ctx.r3.s64 = -1;
            return;
        }
        size = std::min(size, sizeof data);
        // What the game is handed: the datagram with its packets unpacked, if they are what the
        // other side's game sends this one (online/packet_check.h, #214), as the game's own flags
        // say which side it is
        const online::Side side = matchSide(base);
        if (static std::atomic<uint8_t> told{ 0xFF }; told.exchange(uint8_t(side)) != uint8_t(side))
            info("[net] checking the other player's packets as %s", side == online::Side::Host     ? "the host"
                                                                    : side == online::Side::Joined ? "the game that joined"
                                                                                                   : "either side");
        uint8_t plain[online::packets::kMaxPlain];
        size_t plainSize = 0;
        const auto verdict = online::prepareDatagram(data, size, side, plain, plainSize);
        online::record::datagram(peer, data, size, bool(verdict), side); // online_record: a test match comes back as data (#214)
        if (!verdict)
        {
            // Drop it, so the game reads it as nothing arriving this frame. The first of each of
            // the eight reasons is logged, then every 1024th: whatever the other player sends, the
            // log stays short
            static const std::string kKeys[] = { "refused 0", "refused 1", "refused 2", "refused 3", "refused 4", "refused 5", "refused 6", "refused 7" };
            const size_t reason = std::min<size_t>(size_t(verdict.refusal), std::size(kKeys) - 1);
            if (uint64_t n; shouldLog(kKeys[reason].c_str(), n))
            {
                char what[160];
                if (verdict.refusal >= online::packets::Refusal::Kind)
                    std::snprintf(what, sizeof what, "%s (a %s packet of type %u, %u bytes)", online::packets::describe(verdict.refusal),
                                  verdict.comms ? "comms" : "game", verdict.type, verdict.length);
                else
                    std::snprintf(what, sizeof what, "%s", online::packets::describe(verdict.refusal));
                warn("[net] dropped a %zu-byte match datagram from the other player: %s (%llu so far for that reason)", size, what,
                     (unsigned long long)n);
            }
            if (numRecv) write32(numRecv, 0);
            t_lastError = WSAEWOULDBLOCK;
            ctx.r3.s64 = -1;
            return;
        }
        std::memcpy(data, plain, plainSize);
        size = plainSize;
        size_t copied = 0;
        for (uint32_t i = 0; i < count && copied < size; i++)
        {
            const size_t n = std::min<size_t>(read32(buffers + i * 8), size - copied);
            if (!copyIn(read32(buffers + i * 8 + 4), data + copied, n)) // the buffer isn't guest memory (#113)
            {
                badGuestBuffer("WSARecvFrom", read32(buffers + i * 8 + 4), n);
                t_lastError = WSAEFAULT;
                ctx.r3.s64 = -1;
                return;
            }
            copied += n;
        }
        if (numRecv) write32(numRecv, uint32_t(copied));
        if (flags && span(flags, 4)) write32(flags, 0);
        if (from)
        {
            fill(from, 0, 16);
            write16(from + 0, 2);                 // AF_INET
            write16(from + 2, online::kGamePort); // every machine's match socket is on this port
            write32(from + 4, peer);
        }
        if (fromLen && span(fromLen, 4)) write32(fromLen, 16);
        online::capture::received(peer, data, copied);
        if (uint64_t n; shouldLog("WSARecvFrom+", n))
            info("[net] WSARecvFrom: %zu bytes from %u.%u.%u.%u (datagram %llu from the relay)", copied, peer >> 24,
                 (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF, (unsigned long long)n);
        ctx.r3.u64 = 0;
        return;
    }
    t_lastError = WSAEWOULDBLOCK;
    if (uint64_t n; shouldLog("WSARecvFrom", n))
        info("[net] WSARecvFrom(%08X, %u buffers): nothing has arrived -> WSAEWOULDBLOCK", ctx.r4.u32, ctx.r6.u32);
    ctx.r3.s64 = -1;
}

// int send(u32 Caller, u32 S, const void* Buf, u32 Len, int Flags): succeeds and drops the data.
GUEST_IMPORT(NetDll_send)
{
    if (!socketFromHandle(ctx.r4.u32)) { ctx.r3.s64 = -1; return; }
    if (uint64_t n; shouldLog("send", n))
        info("[net] send(%08X, %u bytes): accepted and dropped (no network)", ctx.r4.u32, ctx.r6.u32);
    ctx.r3.u64 = ctx.r6.u32;
}

// int sendto(u32 Caller, u32 S, const void* Buf, u32 Len, int Flags, XSOCKADDR_IN* To, u32 ToLen)
GUEST_IMPORT(NetDll_sendto)
{
    if (!socketFromHandle(ctx.r4.u32)) { ctx.r3.s64 = -1; return; }
    if (uint64_t n; shouldLog("sendto", n))
        info("[net] sendto(%08X, %u bytes): accepted and dropped (no network)", ctx.r4.u32, ctx.r6.u32);
    ctx.r3.u64 = ctx.r6.u32;
}

// int WSASendTo(u32 Caller, u32 S, XWSABUF* Buffers, u32 Count, u32* NumSent, int Flags,
//               XSOCKADDR_IN* To, u32 ToLen, XWSAOVERLAPPED* Overlapped, void* CompletionRoutine):
// Xenia concatenates the buffers because its host socket takes one; here the total is what matters.
GUEST_IMPORT(NetDll_WSASendTo)
{
    uint32_t buffers = ctx.r5.u32, count = ctx.r6.u32, numSent = ctx.r7.u32;
    Socket* s = socketFromHandle(ctx.r4.u32);
    if (!s) { ctx.r3.s64 = -1; return; }
    if (s->match() && online::connected())
    {
        // To the session service, addressed to a member of this machine's session: the service
        // passes it on to that member and to no one else. An address that is no peer's (the guest
        // can ask for any) goes nowhere.
        const uint32_t to = ctx.r9.u32;
        count = std::min<uint32_t>(count, 16);
        uint8_t data[online::kMaxDatagram];
        size_t size = 0;
        if (!span(buffers, count * 8ull) || !span(to, 16) || (numSent && !span(numSent, 4)))
        {
            t_lastError = WSAEFAULT;
            ctx.r3.s64 = -1;
            return;
        }
        for (uint32_t i = 0; i < count; i++)
        {
            const uint32_t n = read32(buffers + i * 8);
            if (n > sizeof data - size)
            {
                t_lastError = WSAEMSGSIZE;
                ctx.r3.s64 = -1;
                return;
            }
            if (!copyOut(data + size, read32(buffers + i * 8 + 4), n))
            {
                badGuestBuffer("WSASendTo", read32(buffers + i * 8 + 4), n);
                t_lastError = WSAEFAULT;
                ctx.r3.s64 = -1;
                return;
            }
            size += n;
        }
        const uint32_t peer = read32(to + 4);
        const bool sent = online::isVirtual(peer) && online::isPeer(peer) && online::sendTo(peer, data, size);
        if (numSent) write32(numSent, uint32_t(size));
        if (uint64_t n; shouldLog(sent ? "WSASendTo+" : "WSASendTo-", n))
        {
            if (sent)
                info("[net] WSASendTo: %zu bytes to %u.%u.%u.%u (datagram %llu to the relay)", size, peer >> 24, (peer >> 16) & 0xFF,
                     (peer >> 8) & 0xFF, peer & 0xFF, (unsigned long long)n);
            else
                warn("[net] WSASendTo: %zu bytes to %u.%u.%u.%u:%u, which is no member of this session: dropped (%llu so far)", size,
                     peer >> 24, (peer >> 16) & 0xFF, (peer >> 8) & 0xFF, peer & 0xFF, read16(to + 2), (unsigned long long)n);
        }
        ctx.r3.u64 = 0;
        return;
    }
    uint32_t total = 0;
    for (uint32_t i = 0; i < count && i < 64; i++) // bounded: a bogus count must not run past the array
        total += buffers ? read32(buffers + i * 8) : 0;
    if (numSent) write32(numSent, total);
    if (uint64_t n; shouldLog("WSASendTo", n))
        info("[net] WSASendTo(%08X, %u buffers, %u bytes): accepted and dropped (no network)", ctx.r4.u32, count, total);
    ctx.r3.u64 = 0;
}

// u32 inet_addr(const char* Address): dotted IPv4 -> network-order u32 (INADDR_NONE on garbage, 0
// for an empty string, as Xenia found on hardware). No caller argument, so the string is r3: read
// from r4 it pointed at guest address 1 and segfaulted the title on the way to the online menus.
GUEST_IMPORT(NetDll_inet_addr)
{
    const std::string text = cstring(ctx.r3.u32, 64); // an address is 15 characters; never read past the window (#113)
    const char* s = ctx.r3.u32 ? text.c_str() : nullptr;
    uint32_t value = parseIPv4(s);
    if (uint64_t n; shouldLog("inet_addr", n))
        info("[net] inet_addr(\"%s\") -> %08X", s ? s : "", value);
    ctx.r3.u64 = value;
}

// ---- online: addresses and QoS (roadmap phase 12; runtime/online/guest.h) -------------------
//
// On the console an XNADDR names a machine, and the IN_ADDR that XNetXnAddrToInAddr gives for it is
// a handle of the secure association with that machine, not a real address. Here both hold the
// machine's virtual address. Signatures follow the netplay fork of Xenia Canary's xam_net.cc.

// int XNetXnAddrToInAddr(u32 Caller, const XNADDR* Address, const XNKID* Session, IN_ADDR* Out)
GUEST_IMPORT(NetDll_XNetXnAddrToInAddr)
{
    const uint32_t out = ctx.r6.u32, peer = online::xnAddrPeer(ctx.r4.u32);
    if (!span(out, 4)) { ctx.r3.u64 = WSAEFAULT; return; }
    write32(out, 0);
    if (!online::connected() || !peer) { ctx.r3.u64 = WSAEINVAL; return; }
    // Any virtual address may be asked for (a host passes on its other clients'): the service
    // decides whether a packet to it goes anywhere
    if (peer != online::address()) online::addPeer(peer);
    write32(out, peer);
    ctx.r3.u64 = 0;
}

// int XNetInAddrToXnAddr(u32 Caller, IN_ADDR Address, XNADDR* Out, XNKID* Session): asked for the
// sender of every datagram (sub_826717F8)
GUEST_IMPORT(NetDll_XNetInAddrToXnAddr)
{
    const uint32_t peer = ctx.r4.u32, out = ctx.r5.u32, session = ctx.r6.u32;
    if (out) fill(out, 0, online::kXnAddrSize);
    if (session) fill(session, 0, 8);
    if (!online::connected() || !online::isVirtual(peer) || (peer != online::address() && !online::isPeer(peer)))
    {
        ctx.r3.u64 = WSAEINVAL;
        return;
    }
    if (out) online::writeXnAddr(out, peer);
    if (session)
    {
        uint8_t id[8] = {};
        kernel::currentSessionId(id);
        copyIn(session, id, 8);
    }
    ctx.r3.u64 = 0;
}

// int XNetXnAddrToMachineId(u32 Caller, const XNADDR* Address, u64* MachineId)
GUEST_IMPORT(NetDll_XNetXnAddrToMachineId)
{
    const uint32_t out = ctx.r5.u32, peer = online::xnAddrPeer(ctx.r4.u32);
    if (!span(out, 8)) { ctx.r3.u64 = WSAEFAULT; return; }
    write64(out, peer ? online::machineId(peer) : 0);
    ctx.r3.u64 = peer ? 0 : WSAEINVAL;
}

// int XNetInAddrToString(u32 Caller, IN_ADDR Address, char* Out, int Size): for the game's own log
GUEST_IMPORT(NetDll_XNetInAddrToString)
{
    const uint32_t a = ctx.r4.u32, out = ctx.r5.u32, size = ctx.r6.u32;
    char text[20];
    const int n = std::snprintf(text, sizeof text, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
    if (!size || uint32_t(n) >= size || !copyIn(out, text, size_t(n) + 1))
    {
        ctx.r3.u64 = WSAEINVAL;
        return;
    }
    ctx.r3.u64 = 0;
}

// QoS. On the console a host answers probes with a payload the game chose (XNetQosListen), and a
// searching machine probes each result (XNetQosLookup) to measure the connection and read that
// payload: the game keeps the session's contexts and properties in it ("found [%u] contexts in QoS
// payload"). Here the payload is kept by the session service, and a lookup asks the service: no
// packet goes from one player to another before the service has let the two into one session.
// A game makes a payload only in its own format, so that is all the service keeps and all a lookup
// passes on (online/qos_payload.h, #214).
namespace
{
    constexpr uint32_t kQosListenSetData = 0x04;
    constexpr uint8_t kQosComplete = 0x01, kQosContacted = 0x02, kQosDataReceived = 0x08;
    constexpr uint32_t kQosInfoSize = 0x18; // XNQOSINFO
    constexpr uint32_t kQosMaxTargets = 16; // the game looks up 14 results at most
    constexpr uint32_t kQosMaxData = 512;
    constexpr uint16_t kQosNotMeasured = 0xFFFF; // the service's word for "no round trip yet"
    constexpr uint16_t kQosAssumedMs = 150;      // what the game is told then: neither good nor bad
    constexpr uint16_t kQosMostMs = 5000;

    // Lookups not yet released: a reply that comes after XNetQosRelease must not write into memory
    // the game got back
    std::mutex g_qosLock;
    std::map<uint32_t, uint32_t> g_qosLookups; // XNQOS address -> targets
}

// int XNetQosListen(u32 Caller, const XNKID* Session, const u8* Data, u32 Size, u32 BitsPerSec, u32 Flags)
GUEST_IMPORT(NetDll_XNetQosListen)
{
    const uint32_t session = ctx.r4.u32, data = ctx.r5.u32, size = ctx.r6.u32, flags = ctx.r8.u32;
    if (online::connected() && (flags & kQosListenSetData) && data && size)
    {
        if (size > kQosMaxData || !span(data, size) || !span(session, 8))
        {
            warn("[net] XNetQosListen: a %u-byte payload at %08X: refused", size, data);
            ctx.r3.u64 = WSAEINVAL;
            return;
        }
        if (!online::checkQosPayload(host(data), size))
        {
            // The game's own: not sent, since no lookup would pass it on
            if (uint64_t n; shouldLog("XNetQosListen format", n))
                warn("[net] XNetQosListen: the game's %u-byte payload is not in the format the runtime knows: not published", size);
            ctx.r3.u64 = 0;
            return;
        }
        std::vector<uint8_t> body(host(session), host(session) + 8);
        online::put16(body, uint16_t(size));
        online::putBytes(body, host(data), size);
        online::request(online::kQosSet, std::move(body), [size](uint8_t status, const uint8_t*, size_t) {
            if (status != online::kOk) warn("[net] the session service did not take the session's %u-byte QoS payload (status %u)", size, status);
        });
        if (uint64_t n; shouldLog("XNetQosListen", n))
            info("[net] XNetQosListen: the session's payload (%u bytes) goes to the session service", size);
    }
    ctx.r3.u64 = 0;
}

// int XNetQosLookup(u32 Caller, u32 Count, const XNADDR** Addresses, const XNKID** Sessions,
//                   const XNKEY** Keys, u32 Gateways, const IN_ADDR* GatewayList, u32* ServiceIds,
//                   u32 Probes, u32 BitsPerSec, u32 Flags, WSAEVENT Event, XNQOS** Out)
// XNQOS { u32 count; u32 pending; XNQOSINFO info[count] }, XNQOSINFO { u8 flags; u8 reserved;
// u16 probes sent; u16 probes received; u16 data size; u8* data; u16 fastest round trip (ms);
// u16 median; u32 bits per second up; u32 down }.
GUEST_IMPORT(NetDll_XNetQosLookup)
{
    const uint32_t count = ctx.r4.u32, sessions = ctx.r6.u32;
    const uint32_t probes = stackArg(ctx, 8), event = stackArg(ctx, 11), out = stackArg(ctx, 12);
    if (!span(out, 4) || count > kQosMaxTargets || (count && !span(sessions, count * 4ull)))
    {
        ctx.r3.u64 = WSAEINVAL;
        return;
    }
    const uint32_t qos = tryVirtualAlloc(8 + kQosInfoSize * std::max<uint32_t>(count, 1), 16); // zeroed
    if (!qos) { ctx.r3.u64 = 10055; return; } // WSAENOBUFS
    write32(qos + 0, count);
    write32(qos + 4, count);
    write32(out, qos);
    {
        std::lock_guard guard(g_qosLock);
        g_qosLookups[qos] = count;
    }
    info("[net] XNetQosLookup: %u session(s), asked of the session service", count);
    // `fastest` and `median`: the round trip between this game and the session's host through
    // the relay, in ms, as the service measured its two halves
    const auto finishOne = [qos, event, probes](uint32_t i, const uint8_t* data, size_t size, uint16_t fastest, uint16_t median) {
        std::lock_guard guard(g_qosLock);
        if (!g_qosLookups.count(qos)) return; // released meanwhile
        const uint32_t at = qos + 8 + i * kQosInfoSize;
        uint8_t flags = kQosComplete;
        if (data)
        {
            flags |= kQosContacted;
            if (size && (size > kQosMaxData || !online::checkQosPayload(data, size)))
            {
                warn("[net] XNetQosLookup: session %u: its %zu-byte QoS payload is not in the game's format: left out", i, size);
                size = 0;
            }
            if (const uint32_t copy = size ? tryVirtualAlloc(size, 16) : 0)
            {
                copyIn(copy, data, size);
                write16(at + 6, uint16_t(size));
                write32(at + 8, copy);
                flags |= kQosDataReceived;
            }
            if (fastest == kQosNotMeasured || median == kQosNotMeasured)
            {
                info("[net] XNetQosLookup: session %u: no round trip measured yet, the game is told %u ms", i, kQosAssumedMs);
                fastest = median = kQosAssumedMs;
            }
            else
                info("[net] XNetQosLookup: session %u: round trip to its host through the relay %u ms (median %u)", i, fastest, median);
            median = std::min(median, kQosMostMs);
            fastest = std::min(fastest, median);
            write16(at + 2, uint16_t(std::max<uint32_t>(probes, 1)));
            write16(at + 4, uint16_t(std::max<uint32_t>(probes, 1)));
            write16(at + 12, fastest);
            write16(at + 14, median);
            // Not measured: the relay takes what a match sends many times over
            write32(at + 16, 5000000);
            write32(at + 20, 5000000);
        }
        write8(at + 0, flags);
        const uint32_t pending = read32(qos + 4);
        if (pending) write32(qos + 4, pending - 1);
        if (pending <= 1 && event)
            if (auto* e = kernel::objectAs<kernel::Event>(kernel::objectFromHandle(event)))
                kernel::setEvent(e);
    };
    if (!count && event)
        if (auto* e = kernel::objectAs<kernel::Event>(kernel::objectFromHandle(event)))
            kernel::setEvent(e);
    for (uint32_t i = 0; i < count; i++)
    {
        const uint32_t id = read32(sessions + i * 4);
        if (!online::connected() || !span(id, 8))
        {
            finishOne(i, nullptr, 0, kQosNotMeasured, kQosNotMeasured);
            continue;
        }
        online::request(online::kQosGet, std::vector<uint8_t>(host(id), host(id) + 8),
                        [finishOne, i](uint8_t status, const uint8_t* r, size_t n) {
                            // u16 length, the payload, then u16 fastest and u16 median round trip
                            if (status == online::kOk && n >= 2 && size_t(online::get16(r)) + 2 <= n)
                            {
                                const size_t size = online::get16(r);
                                const bool timed = size + 6 <= n;
                                finishOne(i, r + 2, size, timed ? online::get16(r + 2 + size) : kQosNotMeasured,
                                          timed ? online::get16(r + 4 + size) : kQosNotMeasured);
                            }
                            else
                                finishOne(i, nullptr, 0, kQosNotMeasured, kQosNotMeasured);
                        });
    }
    ctx.r3.u64 = 0;
}

// int XNetQosRelease(u32 Caller, XNQOS* Qos)
GUEST_IMPORT(NetDll_XNetQosRelease)
{
    const uint32_t qos = ctx.r4.u32;
    uint32_t count = 0;
    {
        std::lock_guard guard(g_qosLock);
        auto it = g_qosLookups.find(qos);
        if (it == g_qosLookups.end()) { ctx.r3.u64 = 0; return; } // not one of ours, or released already
        count = it->second;
        g_qosLookups.erase(it);
    }
    for (uint32_t i = 0; i < count; i++)
        if (const uint32_t data = read32(qos + 8 + i * kQosInfoSize + 8))
            virtualFree(data);
    virtualFree(qos);
    ctx.r3.u64 = 0;
}
