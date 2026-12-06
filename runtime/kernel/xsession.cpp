// Sessions (roadmap phase 12, #223): the Xbox LIVE side of the game's XSession calls, answered by
// the project's session service (runtime/online/online.h).
//
// The XDK's XSession functions are in the game's executable. Each makes a session handle or looks
// one up (XamSessionCreateHandle, XamSessionRefObjByHandle) and sends a message to the XGI app
// through XMsgStartIORequest (xam_achievements.cpp passes them on to sessionMessage here). The
// message numbers, the structures and what each call is expected to do follow the netplay fork of
// Xenia Canary (src/xenia/kernel/xam/apps/xgi_app.cc, xsession.cc, xnet.h; BSD 3-clause,
// docs/licenses/xenia-LICENSE.txt). Which calls the game makes, and in what order, is in
// docs/multiplayer.md, "What the menus ask the system for".
//
// A request to the service is answered later, on the network thread: the call returns
// ERROR_IO_PENDING and the game's XOVERLAPPED is completed when the reply is there, as on the
// console. Offline (no service) every message here fails with "not logged on".
#include "kernel.h"
#include "objects.h"
#include "import_support.h"
#include "spa.h"
#include "../frame_rate.h"
#include "../log.h"
#include "../online/crash_note.h"
#include "../online/game_tag.h"
#include "../online/guest.h"
#include "../online/peer_guards.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace mem;

namespace
{
    constexpr uint32_t ERROR_SUCCESS = 0, ERROR_INVALID_HANDLE = 6, ERROR_INVALID_PARAMETER = 87;
    constexpr uint32_t ERROR_IO_PENDING = 997, ERROR_FUNCTION_FAILED = 1627;
    constexpr uint32_t X_ONLINE_E_SESSION_NOT_FOUND = 0x80155200;
    constexpr uint32_t X_ONLINE_E_SESSION_FULL = 0x80155202;
    constexpr uint32_t X_ONLINE_E_SESSION_WRONG_STATE = 0x80155206;
    constexpr uint32_t X_ONLINE_E_SESSION_NOT_LOGGED_ON = 0x80155209;

    constexpr uint32_t kFlagHost = 0x01, kFlagArbitration = 0x10;
    constexpr uint32_t kContextGameType = 0x800A, kContextGameMode = 0x800B;
    constexpr uint32_t kSessionInfoSize = 60;   // XSESSION_INFO { XNKID id; XNADDR host; XNKEY key }
    constexpr uint32_t kSearchResultSize = 0x5C; // XSESSION_SEARCHRESULT
    constexpr size_t kServiceResultSize = 45;   // a session as the service describes it, before its contexts and its host's name
    constexpr uint32_t kPropertySize = 24;       // XUSER_PROPERTY { u32 id; XUSER_DATA { u8 type; union at +8 } }
    constexpr uint32_t kPropertyHostName = 0x40008109; // X_PROPERTY_GAMER_HOSTNAME: the host's gamertag, a wide string
    constexpr uint8_t kDataTypeUnicode = 4;
    constexpr size_t kMaxContexts = 32;

    enum class State : uint32_t { Lobby, Registration, InGame, Reporting, Deleted };

    struct Member { uint64_t xuid; uint32_t userIndex; bool privateSlot; bool local; };

    struct Session : kernel::Object
    {
        bool created = false, host = false;
        uint8_t id[8] = {};
        uint8_t key[16] = {};
        uint32_t flags = 0, publicSlots = 0, privateSlots = 0, userIndex = 0;
        uint32_t hostAddress = 0;
        uint64_t nonce = 0;
        State state = State::Lobby;
        bool told = false; // the notice that says how to report the other player was given, for this match
        std::vector<Member> members;
        Session() : Object(Type::Session) {}
        // A session the game lets go of without deleting it: the frame rate is its own again
        ~Session() override
        {
            if (created)
            {
                frame_rate::onlineSession(false);
                online::crash_note::disarm(0);
            }
        }
        static bool isType(Object::Type t) { return t == Object::Type::Session; }
    };

    std::mutex g_lock; // the sessions' fields, the contexts and the current session's ID
    uint8_t g_currentId[8] = {};
    bool g_haveCurrent = false;
    std::map<uint32_t, uint32_t> g_contexts; // what the game set with XUserSetContext, user 0
    std::set<uint32_t> g_pending;            // the XOVERLAPPEDs of requests on their way to the service

    // Friend codes. A session with only private slots gets a code from the service once it is
    // made; a code the player gave becomes an invitation the player accepted, which the game takes
    // as on the console (XN_LIVE_INVITE_ACCEPTED, XInviteGetAcceptedInfo, search by ID, join).
    std::string g_friendCode;                 // of the session this game hosts
    // The other player this game was last in a session with (a remote member that joined), whom
    // View + B or F4 reports (kernel::askReport): the console's Recent Players, one deep. 0 until
    // there is one. The service takes a report only about a player of a session on this connection.
    uint64_t g_lastPlayer = 0;
    bool g_haveInvite = false, g_inviteTold = false;
    uint8_t g_invite[kServiceResultSize] = {}; // the session, as the service described it
    constexpr uint32_t XN_LIVE_INVITE_ACCEPTED = 0x02000002;
    constexpr uint32_t kInviteInfoSize = 0x54; // XINVITE_INFO

    uint32_t context(uint32_t id)
    {
        std::lock_guard guard(g_lock);
        auto it = g_contexts.find(id);
        return it == g_contexts.end() ? 0 : it->second;
    }

    // The session a message names: its first word is what XamSessionRefObjByHandle gave the game
    Session* sessionOf(uint32_t buf)
    {
        return kernel::objectAs<Session>(kernel::objectFromGuest(read32(buf)));
    }

    uint32_t errorOf(uint8_t status)
    {
        switch (status)
        {
        case online::kOk: return ERROR_SUCCESS;
        case online::kNoSession: return X_ONLINE_E_SESSION_NOT_FOUND;
        case online::kFull: return X_ONLINE_E_SESSION_FULL;
        case online::kNoAnswer: return X_ONLINE_E_SESSION_NOT_LOGGED_ON;
        default: return ERROR_FUNCTION_FAILED;
        }
    }

    // Sends a request for a call with an XOVERLAPPED (or none: then the calling thread waits).
    // `finish` gets the reply and returns the call's result; it runs on the network thread when
    // there is an overlapped, so it must only touch guest memory the call was given and state
    // under g_lock.
    using Finish = std::function<uint32_t(uint8_t status, const uint8_t* body, size_t size)>;
    uint32_t ask(uint32_t overlapped, online::Op op, std::vector<uint8_t> body, Finish finish)
    {
        if (!overlapped)
        {
            std::vector<uint8_t> reply;
            const uint8_t status = online::call(op, std::move(body), &reply);
            return finish(status, reply.data(), reply.size());
        }
        write32(overlapped + 0x00, ERROR_IO_PENDING);
        {
            std::lock_guard guard(g_lock);
            g_pending.insert(overlapped);
        }
        online::request(op, std::move(body), [overlapped, op, finish = std::move(finish)](uint8_t status, const uint8_t* p, size_t n) {
            bool cancelled;
            {
                std::lock_guard guard(g_lock);
                cancelled = g_pending.erase(overlapped) == 0;
            }
            if (!cancelled)
            {
                kernel::completeOverlapped(overlapped, finish(status, p, n));
                return;
            }
            // The game cancelled the call (XCancelOverlapped) and may have freed what it passed:
            // nothing of the reply is written. A session the service made or let this game into
            // meanwhile is one the game doesn't know it has, so it is left again.
            if ((op == online::kCreate || op == online::kJoin) && status == online::kOk && n >= 8)
                online::request(online::kLeave, std::vector<uint8_t>(p, p + 8), nullptr);
        });
        return ERROR_IO_PENDING;
    }

    // The length of the session at `r` in a reply (its fixed part, a count and that many
    // contexts of 8 bytes, then a length and the host's name), or 0 when the reply ends before
    // it does
    size_t resultLength(const uint8_t* r, size_t left)
    {
        if (left < kServiceResultSize || r[44] > kMaxContexts) return 0;
        const size_t contexts = kServiceResultSize + size_t(r[44]) * 8;
        if (contexts + 1 > left || r[contexts] > online::kMaxName) return 0;
        const size_t n = contexts + 1 + r[contexts];
        return n <= left ? n : 0;
    }

    // One search result into the game's XSESSION_SEARCHRESULT. Its contexts (XUSER_CONTEXT
    // { u32 id; u32 value }, the same bytes as the service sends) go to `contexts`, space for them
    // permitting: the game takes the game mode and type of a session it found by a search from there.
    void writeResult(uint32_t at, const uint8_t* r, uint32_t contexts, uint32_t contextCount)
    {
        const uint32_t hostAddress = online::get32(r + 24);
        online::addPeer(hostAddress);
        copyIn(at + 0, r, 8);                    // the session's ID
        online::writeXnAddr(at + 8, hostAddress); // its host
        copyIn(at + 44, r + 8, 16);              // its key
        write32(at + 0x3C, r[36]); // open public slots
        write32(at + 0x40, r[37]); // open private slots
        write32(at + 0x44, r[38]); // filled public slots
        write32(at + 0x48, r[39]); // filled private slots
        if (contextCount && copyIn(contexts, r + kServiceResultSize, contextCount * 8ull))
        {
            write32(at + 0x50, contextCount); // after the properties' count at 0x4C; their pointer is 0x54
            write32(at + 0x58, contexts);
        }
    }

    // The host's name as the one property of a result: the game's Hosted Games table (Custom
    // Match) looks for X_PROPERTY_GAMER_HOSTNAME among a result's properties (sub_826783E8) and
    // shows nothing under HOST without it. The rest of what the table shows comes from the
    // host's QoS payload. `at` is 8-aligned space of propertySpace(length) bytes.
    uint32_t propertySpace(size_t nameLength) { return kPropertySize + uint32_t((nameLength + 1) * 2 + 7) / 8 * 8; }
    void writeHostName(uint32_t result, uint32_t at, const uint8_t* name, size_t length)
    {
        const uint32_t text = at + kPropertySize;
        write32(at + 0, kPropertyHostName);
        write8(at + 8, kDataTypeUnicode);
        write32(at + 16, uint32_t((length + 1) * 2)); // bytes, with the terminator
        write32(at + 20, text);
        for (size_t i = 0; i < length; i++) write16(text + uint32_t(i) * 2, name[i] >= 0x20 && name[i] < 0x7F ? name[i] : '?');
        write16(text + uint32_t(length) * 2, 0);
        write32(result + 0x4C, 1);
        write32(result + 0x54, at);
    }

    // XSESSION_SEARCHRESULT_HEADER { u32 count; XSESSION_SEARCHRESULT* results }, then the results,
    // then (`extras`) for each its contexts and its one property, as far as the game's buffer has
    // room. `results` is `count` sessions as the service sent them, `left` bytes.
    //
    // A search by ID gets no extras, and must not: there the game reads the session's contexts
    // and properties out of the host's QoS payload into arrays of its own (sub_82678000), puts
    // those into the result, and when it is done frees whatever the result points to
    // (sub_8266D9B8: the contexts, each property's data, the properties). A pointer of ours left
    // in the result, as happens when the payload names no contexts or no properties, would be
    // freed as a block of the game's heap, which it is not. Seen as a crash of the joining game
    // the day a result first carried a property.
    uint32_t writeResults(uint32_t buffer, uint32_t size, const uint8_t* results, size_t left, size_t count, bool extras)
    {
        if (!buffer || size < 8 || !fill(buffer, 0, size)) return ERROR_INVALID_PARAMETER;
        count = std::min<size_t>(count, (size - 8) / kSearchResultSize);
        uint32_t written = 0, contexts = buffer + 8 + uint32_t(count) * kSearchResultSize;
        for (size_t i = 0; i < count; i++)
        {
            const size_t n = resultLength(results, left);
            if (!n) break; // the reply is shorter than it says
            uint32_t contextCount = extras ? results[44] : 0;
            if (uint64_t(contexts) + contextCount * 8 > uint64_t(buffer) + size) contextCount = 0;
            writeResult(buffer + 8 + written * kSearchResultSize, results, contexts, contextCount);
            contexts += contextCount * 8;
            const uint8_t* name = results + kServiceResultSize + size_t(results[44]) * 8;
            const uint32_t property = (contexts + 7) & ~7u;
            if (extras && name[0] && uint64_t(property) + propertySpace(name[0]) <= uint64_t(buffer) + size)
            {
                writeHostName(buffer + 8 + written * kSearchResultSize, property, name + 1, name[0]);
                contexts = property + propertySpace(name[0]);
            }
            results += n;
            left -= n;
            written++;
        }
        write32(buffer + 0, written);
        write32(buffer + 4, buffer + 8);
        return ERROR_SUCCESS;
    }

    std::string hex(const uint8_t* p, size_t n)
    {
        std::string s;
        char two[3];
        for (size_t i = 0; i < n; i++) { std::snprintf(two, sizeof two, "%02X", p[i]); s += two; }
        return s;
    }

    // ---- the messages ----

    // XSessionCreate { obj; u32 flags; u32 public; u32 private; u32 user; XSESSION_INFO* info; u64* nonce }.
    // With the host flag this machine hosts: the service makes the session and its ID and key.
    // Without it the game is joining the session whose XSESSION_INFO it passes (a search result).
    uint32_t create(uint32_t overlapped, uint32_t buf)
    {
        Session* s = sessionOf(buf);
        if (!s) return ERROR_INVALID_HANDLE;
        const uint32_t flags = read32(buf + 4), publicSlots = read32(buf + 8), privateSlots = read32(buf + 12);
        const uint32_t infoPtr = read32(buf + 20), noncePtr = read32(buf + 24);
        if (!span(infoPtr, kSessionInfoSize) || !span(noncePtr, 8)) return ERROR_INVALID_PARAMETER;
        if (flags & kFlagArbitration)
        {
            // Ranked matches are left out (docs/multiplayer.md, "Identity, cheating and rankings")
            warn("[session] a ranked session was asked for: ranked matches are not offered");
            return ERROR_FUNCTION_FAILED;
        }
        {
            std::lock_guard guard(g_lock);
            if (s->created) return X_ONLINE_E_SESSION_WRONG_STATE;
            s->flags = flags;
            s->publicSlots = publicSlots;
            s->privateSlots = privateSlots;
            s->userIndex = read32(buf + 16);
            s->host = (flags & kFlagHost) != 0;
        }
        std::vector<uint8_t> body;
        if (flags & kFlagHost)
        {
            online::put32(body, flags);
            online::put8(body, uint8_t(std::min<uint32_t>(publicSlots, 255)));
            online::put8(body, uint8_t(std::min<uint32_t>(privateSlots, 255)));
            {
                // The contexts the game has set, the game mode and type among them: what a search
                // matches on and what a joining game is told
                std::lock_guard guard(g_lock);
                const size_t n = std::min(g_contexts.size(), kMaxContexts);
                online::put8(body, uint8_t(n));
                size_t i = 0;
                for (auto& [id, value] : g_contexts)
                {
                    if (i++ == n) break;
                    online::put32(body, id);
                    online::put32(body, value);
                }
            }
            return ask(overlapped, online::kCreate, std::move(body), [s, infoPtr, noncePtr](uint8_t status, const uint8_t* r, size_t n) {
                if (status != online::kOk || n < 24)
                {
                    warn("[session] the service did not make the session (status %u)", status);
                    return status == online::kOk ? ERROR_FUNCTION_FAILED : errorOf(status);
                }
                std::random_device rd;
                const uint64_t nonce = uint64_t(rd()) << 32 | rd();
                bool was;
                {
                    std::lock_guard guard(g_lock);
                    was = s->created;
                    memcpy(s->id, r, 8);
                    memcpy(s->key, r + 8, 16);
                    s->hostAddress = online::address();
                    s->nonce = nonce;
                    s->created = true;
                    s->state = State::Lobby;
                    memcpy(g_currentId, r, 8);
                    g_haveCurrent = true;
                }
                if (!was) frame_rate::onlineSession(true); // 30 fps from here: the lobby, then the match
                copyIn(infoPtr, r, 8);
                online::writeXnAddr(infoPtr + 8, online::address());
                copyIn(infoPtr + 44, r + 8, 16);
                write64(noncePtr, nonce);
                info("[session] hosting session %s (flags %X, %u public and %u private slots)", hex(r, 8).c_str(), s->flags,
                     s->publicSlots, s->privateSlots);
                // Every hosted session gets a friend code: no search returns a private one, and a
                // friend should be able to join a public one without hoping Quick Match picks it
                online::request(online::kCode, std::vector<uint8_t>(r, r + 8), [](uint8_t status, const uint8_t* code, size_t n) {
                    if (status != online::kOk || n == 0 || n > 16)
                    {
                        warn("[session] the service gave this session no friend code (status %u)", status);
                        return;
                    }
                    std::string text((const char*)code, n);
                    info("[session] this session's friend code: %s", text.c_str());
                    std::lock_guard guard(g_lock);
                    g_friendCode = std::move(text);
                });
                return ERROR_SUCCESS;
            });
        }
        uint8_t id[8];
        copyOut(id, infoPtr, 8);
        online::putBytes(body, id, 8);
        return ask(overlapped, online::kJoin, std::move(body), [s](uint8_t status, const uint8_t* r, size_t n) {
            if (status != online::kOk || n < kServiceResultSize)
            {
                warn("[session] could not join the session (status %u%s)", status,
                     status == online::kFull ? ": it is full" : status == online::kNoSession ? ": it is gone" : "");
                return status == online::kOk ? ERROR_FUNCTION_FAILED : errorOf(status);
            }
            const uint32_t hostAddress = online::get32(r + 24);
            online::addPeer(hostAddress);
            bool was;
            {
                std::lock_guard guard(g_lock);
                was = s->created;
                memcpy(s->id, r, 8);
                memcpy(s->key, r + 8, 16);
                s->hostAddress = hostAddress;
                s->created = true;
                s->state = State::Lobby;
                memcpy(g_currentId, r, 8);
                g_haveCurrent = true;
            }
            info("[session] joined session %s", hex(r, 8).c_str());
            if (!was) frame_rate::onlineSession(true); // the host's rate, which is 30 in a session
            return ERROR_SUCCESS;
        });
    }

    // The game's own Player Review is on the results screen of a whole match, and a match the
    // other player left goes back to the menus without it: this says how to report them, once a
    // match, when it ends (XSessionEnd: the other player quit to their menus, or the match is
    // played out) or when the other player is gone from it first (the connection to the host was
    // lost). Not when this game leaves the session: the other player is still in it until then.
    void tellHowToReport(const char* why)
    {
        info("[session] %s: View + B or F4 reports the other player", why);
        // A match ended because of what the other player sent: the question at the session's end
        // (offerCrashReport) says it all
        if (online::peer_guard::endedMatchPending()) return;
        kernel::postNotice({ "MATCH OVER", "To report the other player, hold View and press B at the menus (F4 on a keyboard).", {} });
    }

    // The messages that carry { obj; u32 flags; u64 nonce }: delete, start, end
    uint32_t stateChange(uint32_t overlapped, uint32_t buf, uint32_t msg)
    {
        Session* s = sessionOf(buf);
        if (!s) return ERROR_INVALID_HANDLE;
        std::vector<uint8_t> body;
        online::Op op;
        const char* what;
        bool over = false; // a match that was being played has ended
        {
            std::lock_guard guard(g_lock);
            if (!s->created) return X_ONLINE_E_SESSION_WRONG_STATE;
            online::putBytes(body, s->id, 8);
            if (msg == 0x000B0011)
            {
                op = online::kLeave;
                what = "left";
                s->created = false;
                s->state = State::Deleted;
                s->members.clear();
                online::crash_note::disarm(0); // no match with anyone now
                online::uncutPeers();          // a match ended by what they sent (peer_guards.cpp) is over
                if (s->host) g_friendCode.clear();
                if (!memcmp(g_currentId, s->id, 8)) g_haveCurrent = false;
            }
            else
            {
                op = online::kState;
                what = msg == 0x000B0014 ? "started" : "ended";
                online::put8(body, msg == 0x000B0014 ? 1 : 0);
                if (msg == 0x000B0014) s->told = false;
                else if (s->state == State::InGame && !s->told) over = s->told = true;
                s->state = msg == 0x000B0014 ? State::InGame : State::Reporting;
            }
        }
        info("[session] session %s %s", hex(body.data(), 8).c_str(), what);
        if (over) tellHowToReport("the match is over");
        if (op == online::kLeave) frame_rate::onlineSession(false);
        if (op == online::kLeave && online::peer_guard::takeEndedMatch()) kernel::offerCrashReport(); // asks now, not at the next start
        // The game's side of these is done whatever the service says: a session that is gone
        // there is deleted here all the same
        return ask(overlapped, op, std::move(body), [](uint8_t, const uint8_t*, size_t) { return ERROR_SUCCESS; });
    }

    // XSessionJoinLocal/Remote and XSessionLeaveLocal/Remote
    // { obj; u32 count; u64* xuids; u32* user indices; BOOL* private slots }: the session's member
    // list as the game keeps it. The service counts members by itself (who joined it), so nothing
    // is sent.
    uint32_t members(uint32_t buf, bool join)
    {
        Session* s = sessionOf(buf);
        if (!s) return ERROR_INVALID_HANDLE;
        const uint32_t count = read32(buf + 4), xuids = read32(buf + 8), indices = read32(buf + 12), slots = read32(buf + 16);
        if (count > 16 || (xuids && !span(xuids, count * 8ull)) || (indices && !span(indices, count * 4ull)) ||
            (slots && !span(slots, count * 4ull)) || (!xuids && !indices))
            return ERROR_INVALID_PARAMETER;
        bool overEarly = false; // the other player is gone from a match being played, with this game still in it
        {
            std::lock_guard guard(g_lock);
            if (!s->created) return X_ONLINE_E_SESSION_WRONG_STATE;
            for (uint32_t i = 0; i < count; i++)
            {
                Member m{};
                m.local = xuids == 0;
                m.userIndex = m.local ? read32(indices + i * 4) : 0xFE; // XUSER_INDEX_NONE for a remote one
                m.xuid = m.local ? online::xuid() : read64(xuids + i * 8);
                m.privateSlot = slots && read32(slots + i * 4) != 0;
                auto it = std::find_if(s->members.begin(), s->members.end(), [&](const Member& o) { return o.xuid == m.xuid; });
                if (!m.local && !join && it != s->members.end() && s->state == State::InGame && !s->told &&
                    std::any_of(s->members.begin(), s->members.end(), [](const Member& o) { return o.local; }))
                    overEarly = s->told = true;
                if (join && it == s->members.end()) s->members.push_back(m);
                else if (!join && it != s->members.end()) s->members.erase(it);
                if (!m.local && join) g_lastPlayer = m.xuid;
                // A crash from here until the other player leaves is one the next start asks about
                if (!m.local && join) online::crash_note::arm(s->id, m.xuid);
                else if (!m.local) online::crash_note::disarm(m.xuid);
                info("[session] %s %s: XUID %016llX (%zu in the session)", m.local ? "local player" : "remote player",
                     join ? "joined" : "left", (unsigned long long)m.xuid, s->members.size());
            }
        }
        if (overEarly) tellHowToReport("the other player is gone from a match that was being played");
        return ERROR_SUCCESS;
    }

    // XSessionModify { obj; u32 flags; u32 max public; u32 max private }
    uint32_t modify(uint32_t overlapped, uint32_t buf)
    {
        Session* s = sessionOf(buf);
        if (!s) return ERROR_INVALID_HANDLE;
        std::vector<uint8_t> body;
        {
            std::lock_guard guard(g_lock);
            if (!s->created) return X_ONLINE_E_SESSION_WRONG_STATE;
            // The host bit and the session's kind can't be changed
            s->flags = (s->flags & 0xFF) | (read32(buf + 4) & ~0xFFu);
            s->publicSlots = read32(buf + 8);
            s->privateSlots = read32(buf + 12);
            // A machine that joined modifies its own picture of the session (the game does after
            // joining by invitation); the session itself is its host's to change
            if (!s->host) return ERROR_SUCCESS;
            online::putBytes(body, s->id, 8);
            online::put32(body, s->flags);
            online::put8(body, uint8_t(std::min<uint32_t>(s->publicSlots, 255)));
            online::put8(body, uint8_t(std::min<uint32_t>(s->privateSlots, 255)));
        }
        return ask(overlapped, online::kModify, std::move(body), [](uint8_t status, const uint8_t*, size_t) { return errorOf(status); });
    }

    // XSessionGetDetails { obj; u32* buffer size; XSESSION_LOCAL_DETAILS* details; 3 reserved }
    // XSESSION_LOCAL_DETAILS (0x80) { u32 host user, game type, game mode, flags, max public, max
    // private, available public, available private, members, members returned, state; u64 nonce;
    // XSESSION_INFO; XNKID arbitration; XSESSION_MEMBER* members }, then the members
    // { u64 xuid; u32 user index; u32 flags } (1 = in a private slot).
    uint32_t details(uint32_t buf)
    {
        Session* s = sessionOf(buf);
        if (!s) return ERROR_INVALID_HANDLE;
        const uint32_t sizePtr = read32(buf + 4), out = read32(buf + 8);
        if (!span(sizePtr, 4)) return ERROR_INVALID_PARAMETER;
        const uint32_t size = read32(sizePtr);
        if (size < 0x80 || !fill(out, 0, size)) return ERROR_INVALID_PARAMETER;
        std::lock_guard guard(g_lock);
        if (!s->created) return X_ONLINE_E_SESSION_WRONG_STATE;
        uint32_t usedPublic = 0, usedPrivate = 0;
        for (auto& m : s->members) (m.privateSlot ? usedPrivate : usedPublic)++;
        const uint32_t returned = std::min<uint32_t>(uint32_t(s->members.size()), (size - 0x80) / 16);
        write32(out + 0x00, s->host ? s->userIndex : 0xFE);
        write32(out + 0x04, g_contexts.count(kContextGameType) ? g_contexts[kContextGameType] : 0);
        write32(out + 0x08, g_contexts.count(kContextGameMode) ? g_contexts[kContextGameMode] : 0);
        write32(out + 0x0C, s->flags);
        write32(out + 0x10, s->publicSlots);
        write32(out + 0x14, s->privateSlots);
        write32(out + 0x18, s->publicSlots - std::min(usedPublic, s->publicSlots));
        write32(out + 0x1C, s->privateSlots - std::min(usedPrivate, s->privateSlots));
        write32(out + 0x20, uint32_t(s->members.size()));
        write32(out + 0x24, returned);
        write32(out + 0x28, uint32_t(s->state));
        write64(out + 0x30, s->nonce);
        copyIn(out + 0x38, s->id, 8);
        online::writeXnAddr(out + 0x40, s->hostAddress);
        copyIn(out + 0x64, s->key, 16);
        write32(out + 0x7C, out + 0x80);
        for (uint32_t i = 0; i < returned; i++)
        {
            write64(out + 0x80 + i * 16, s->members[i].xuid);
            write32(out + 0x88 + i * 16, s->members[i].userIndex);
            write32(out + 0x8C + i * 16, s->members[i].privateSlot ? 1 : 0);
        }
        return ERROR_SUCCESS;
    }

    // XSessionSearchEx { u32 query; u32 user; u32 max results; u16 properties; u16 contexts;
    // XUSER_PROPERTY*; XUSER_CONTEXT*; u32 buffer size; results*; u32 users }. The service matches
    // on the game mode and game type the game set as contexts before it searched (quick match);
    // the finer criteria of Custom Match the game applies itself, to each result's QoS payload.
    uint32_t search(uint32_t overlapped, uint32_t buf)
    {
        const uint32_t limit = read32(buf + 8), size = read32(buf + 24), results = read32(buf + 28);
        const uint32_t contexts = read16(buf + 14), contextList = read32(buf + 20);
        if (!span(results, size) || size < 8 || contexts > 64 || (contexts && !span(contextList, contexts * 8ull)))
            return ERROR_INVALID_PARAMETER;
        // The search carries the game mode and type itself, as XUSER_CONTEXT { u32 id; u32 value }:
        // the game publishes them with XUserSetContext only once it hosts
        uint32_t mode = context(kContextGameMode), type = context(kContextGameType);
        for (uint32_t i = 0; i < contexts; i++)
        {
            const uint32_t id = read32(contextList + i * 8), value = read32(contextList + i * 8 + 4);
            if (id == kContextGameMode) mode = value;
            if (id == kContextGameType) type = value;
        }
        std::vector<uint8_t> body;
        online::put32(body, mode);
        online::put32(body, type);
        online::put8(body, uint8_t(std::min<uint32_t>(limit, 255)));
        return ask(overlapped, online::kSearch, std::move(body), [results, size](uint8_t status, const uint8_t* r, size_t n) {
            const size_t count = status == online::kOk && n >= 1 ? r[0] : 0;
            if (status != online::kOk) warn("[session] the search got no answer (status %u): no sessions found", status);
            else info("[session] search: %zu session(s) found (the game's buffer is %u bytes)", count, size);
            // A search that could not be made finds nothing: the game then offers to host
            return writeResults(results, size, count ? r + 1 : nullptr, count ? n - 1 : 0, count, true);
        });
    }

    // XSessionSearchByID { u32 user; XNKID id; u32 buffer size; results* }: how an invitation
    // (here: a friend code or the list of hosted matches) becomes a session to join
    uint32_t searchById(uint32_t overlapped, uint32_t buf)
    {
        const uint32_t size = read32(buf + 12), results = read32(buf + 16);
        if (!span(results, size) || size < 8 || !span(buf + 4, 8)) return ERROR_INVALID_PARAMETER;
        std::vector<uint8_t> body(host(buf + 4), host(buf + 4) + 8);
        return ask(overlapped, online::kSearchId, std::move(body), [results, size](uint8_t status, const uint8_t* r, size_t n) {
            const size_t count = status == online::kOk && resultLength(r, n) ? 1 : 0;
            info("[session] search by ID: %s", count ? "found" : "not found");
            return writeResults(results, size, r, n, count, false);
        });
    }
}

namespace kernel
{
    bool currentSessionId(uint8_t out[8])
    {
        std::lock_guard guard(g_lock);
        if (g_haveCurrent) memcpy(out, g_currentId, 8);
        return g_haveCurrent;
    }

#if BB_FUZZ
    void setCurrentSessionId(const uint8_t id[8])
    {
        std::lock_guard guard(g_lock);
        memcpy(g_currentId, id, 8);
        g_haveCurrent = true;
    }
#endif

    bool cancelSessionRequest(uint32_t overlapped)
    {
        {
            std::lock_guard guard(g_lock);
            if (!g_pending.erase(overlapped)) return false;
        }
        kernel::completeOverlapped(overlapped, 995); // ERROR_OPERATION_ABORTED
        return true;
    }

    std::string friendCode()
    {
        std::lock_guard guard(g_lock);
        return g_friendCode;
    }

    // The report panel: Player Review's (the game's Feedback button) and View + B's. `how` names it
    // in the log. The player says in a few words what happened, and the session service keeps it
    // for a person to review (docs/online-protocol.md, "Reports").
    void reportPlayer(uint64_t player, const char* how)
    {
        TextEntryRequest request;
        request.title = u"REPORT THIS PLAYER";
        request.description = u"Say in a few words what happened (an offensive name, cheating, abuse). A moderator reads every "
                              u"report, and nothing happens on its own. Cancel to send nothing.";
        request.maxLength = online::kMaxReportWords;
        const std::string what = how;
        const bool asked = askText(std::move(request), [player, what](bool accepted, const std::u16string& text) {
            if (!accepted) return;
            std::string words;
            for (char16_t c : text)
                if (c >= 0x20 && c < 0x7F && words.size() < online::kMaxReportWords) words += char(c);
            while (!words.empty() && words.back() == ' ') words.pop_back();
            while (!words.empty() && words.front() == ' ') words.erase(words.begin());
            if (words.empty())
            {
                postNotice({ "NOTHING SENT", "A report needs a few words of what happened.", {} });
                return;
            }
            // On a thread of its own, like a friend code: this is the thread that draws the window
            std::thread([player, words, what] {
                std::vector<uint8_t> body{ online::kReportPlayer };
                for (int i = 7; i >= 0; i--) body.push_back(uint8_t(player >> (i * 8)));
                body.push_back(uint8_t(words.size()));
                body.insert(body.end(), words.begin(), words.end());
                std::vector<uint8_t> reply;
                const uint8_t status = online::call(online::kReport, std::move(body), &reply);
                info("[session] %s: a report about %016llX sent: status %u%s", what.c_str(), (unsigned long long)player, status,
                     status == online::kOk && !reply.empty() ? reply[0] == 0 ? ", kept" : reply[0] == 2 ? ", reported already" : ", not kept" : "");
                if (status == online::kOk && !reply.empty() && reply[0] != 1)
                    postNotice({ "REPORT SENT", reply[0] == 2 ? "You reported this player already. A moderator will look at it."
                                                               : "A moderator will look at it. Thank you.", {} });
                else if (status == online::kOk)
                    postNotice({ "REPORT NOT KEPT", "This session service keeps no reports.", {} });
                else if (status == online::kNotMember)
                    postNotice({ "NO REPORT", "Only a player you played since your game connected can be reported.", {} });
                else if (status == online::kLimit)
                    postNotice({ "NO REPORT", "You have sent as many reports as one connection may.", {} });
                else
                    postNotice({ "NO REPORT", "The session service did not take it. Try again later.", {} });
            }).detach();
        });
        if (asked) info("[session] %s: asking what happened, to report it", how);
        else info("[session] %s: no window to ask in", how);
    }

    namespace
    {
        // A match or a practice is being played: the game manager's current stage (the slot at +212
        // for the index at +188, as runtime/tackle_alley.cpp reads it) is past IDLE. The menus and
        // the online lobby read 1, and 0 before the game manager exists; a match reads 2 and up
        // from its intro on (on the Exhibition route, 2026-12-04: 2 intro, 35 walkout, 5 the toss,
        // 6 play selection, 4 the play, 8, 10 and 17 between plays; the pause menu leaves it as it
        // is), and quitting one goes to 3, the outro, then back to 1 at the main menu. Read from the
        // presenter's thread while the game runs, so every address is checked before it is followed.
        bool gameUnderway()
        {
            const uint32_t gm = mem::read32(BB_EXE(0x82B5B7D8, 0x82B5D598));
            if (gm < mem::kNullGuardEnd) return false;
            const uint32_t index = mem::read32(gm + 188);
            return index < 64 && mem::read32(gm + 212 + 4 * index) > 1;
        }
    }

    // Not while a match is being played: the panel would cover it, and joining another match from
    // one can't work anyway
    bool canJoinByCode() { return online::connected() && !gameUnderway(); }

    bool canReportPlayer()
    {
        if (!canJoinByCode()) return false;
        std::lock_guard guard(g_lock);
        return g_lastPlayer != 0;
    }

    void askReport()
    {
        if (!online::connected()) return;
        uint64_t player;
        {
            std::lock_guard guard(g_lock);
            player = g_lastPlayer;
        }
        if (!player)
        {
            postNotice({ "NO ONE TO REPORT", "Only a player you played since the game started can be reported.", {} });
            return;
        }
        reportPlayer(player, "Report a player");
    }

    // The code as people say it: ABC-234
    std::string spoken(const std::string& code)
    {
        return code.size() == 6 ? code.substr(0, 3) + "-" + code.substr(3) : code;
    }

    void askFriendCode()
    {
        if (!online::connected()) return;
        TextEntryRequest request;
        request.title = u"JOIN A FRIEND'S MATCH";
        request.description = u"Enter the friend code your friend's game shows in the match lobby, under Invite Friends.";
        request.maxLength = 7; // ABC-234
        const bool asked = askText(std::move(request), [](bool accepted, const std::u16string& text) {
            if (!accepted || text.empty()) return;
            std::string typed;
            for (char16_t c : text)
                if (c < 0x7F) typed += char(c);
            // The service is asked on a thread of its own: the answer can take seconds, and this
            // is the thread that draws the window
            std::thread([typed] {
                std::string why;
                if (joinByCode(typed, &why))
                    postNotice({ "JOINING YOUR FRIEND'S MATCH", "Friend code " + typed + ": found. The game takes you to the lobby.", {} });
                else
                    postNotice({ "FRIEND CODE " + typed, why, {} });
            }).detach();
        });
        if (asked) info("[session] asking for a friend code");
    }

    // A report after a crash (online/crash_note.h): the last run crashed in a match with another
    // player and left a note. The player is asked whether to report it, once the window is up and
    // the panel is free; most crashes are the game's own bugs, so it is the player's choice, and
    // the question says so. Done sends it (with any words the player adds), Cancel sends nothing;
    // either way the note is gone then, unless the service did not answer.
    void offerCrashReport()
    {
        online::crash_note::Note note;
        if (!online::crash_note::read(note)) return;
        const int64_t age = int64_t(std::time(nullptr)) - note.when;
        if (age < 0 || age > online::crash_note::kKeepSeconds)
        {
            info("[session] the last crash in an online match was more than a day ago: the session service no longer knows "
                 "of that match, so it is not offered for a report");
            online::crash_note::remove();
            return;
        }
        // A note that a match was ended, not the game (online/peer_guards.cpp)
        const bool ended = note.crash.rfind("match ended:", 0) == 0;
        info("[session] the game %s an online match %lld minute(s) ago (%s): asking whether to report it",
             ended ? "ended" : "crashed in", (long long)(age / 60), note.crash.c_str());
        std::thread([note, age, ended] {
            const std::string when = age < 120 ? "just now" : age < 7200 ? std::to_string(age / 60) + " minutes ago"
                                                                          : std::to_string(age / 3600) + " hours ago";
            // A few minutes for the window and a free panel; the note stays for the next start after that
            for (int tries = 0; tries < 300; tries++)
            {
                TextEntryRequest request;
                request.title = ended ? u"AN ONLINE MATCH WAS ENDED" : u"THE GAME CRASHED IN AN ONLINE MATCH";
                request.description = spa::toUtf16(
                    ended ? "The other player's game sent something this game could not read, so the match was ended there. "
                            "It may be a bug in either game. Done sends a report to a moderator: where this game stopped "
                            "reading, and anything you add here. Cancel sends nothing."
                          : "That was " + when + ". Most crashes are the game's own bugs. If you think the other player caused "
                            "it, Done sends a report to a moderator: where the game crashed, and anything you add here. Cancel "
                            "sends nothing.");
                request.maxLength = online::kMaxReportWords;
                if (online::connected() && askText(std::move(request), [note](bool accepted, const std::u16string& text) {
                        if (!accepted)
                        {
                            info("[session] the crash is not reported: the player chose not to");
                            online::crash_note::remove();
                            return;
                        }
                        std::string words;
                        for (char16_t c : text)
                            if (c >= 0x20 && c < 0x7F && words.size() < online::kMaxReportWords) words += char(c);
                        while (!words.empty() && words.back() == ' ') words.pop_back();
                        while (!words.empty() && words.front() == ' ') words.erase(words.begin());
                        // On a thread of its own, like a friend code: this may be the thread that draws the window
                        std::thread([note, words] {
                            std::vector<uint8_t> body{ online::kReportCrash };
                            online::put64(body, note.player);
                            online::put64(body, note.session);
                            online::put8(body, uint8_t(note.crash.size()));
                            online::putBytes(body, note.crash.data(), note.crash.size());
                            online::put8(body, uint8_t(words.size()));
                            online::putBytes(body, words.data(), words.size());
                            std::vector<uint8_t> reply;
                            const uint8_t status = online::call(online::kReport, std::move(body), &reply);
                            info("[session] a report after the crash, about %016llX: status %u%s", (unsigned long long)note.player, status,
                                 status == online::kOk && !reply.empty() ? reply[0] == 0 ? ", kept" : reply[0] == 2 ? ", reported already" : ", not kept" : "");
                            if (status == online::kNoAnswer)
                            {
                                postNotice({ "NO REPORT", "The session service did not answer. The game asks again at its next start.", {} });
                                return; // the note stays
                            }
                            online::crash_note::remove();
                            if (status == online::kOk && !reply.empty() && reply[0] != 1)
                                postNotice({ "REPORT SENT", "A moderator will look at it. Thank you.", {} });
                            else if (status == online::kOk)
                                postNotice({ "REPORT NOT KEPT", "This session service keeps no reports.", {} });
                            else if (status == online::kNotMember)
                                postNotice({ "NO REPORT", "The session service no longer knows of that match: it forgets them after a "
                                                          "day, and when it restarts.", {} });
                            else
                                postNotice({ "NO REPORT", "The session service did not take it.", {} });
                        }).detach();
                    }))
                {
                    info("[session] asking whether to report the crash");
                    return;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            info("[session] the crash was not offered for a report: no window to ask in (the next start asks)");
        }).detach();
    }

    bool joinByCode(const std::string& typed, std::string* why)
    {
        std::string unused;
        std::string& reason = why ? *why : unused;
        std::string code;
        for (char c : typed) // "abc-234" and "ABC 234" are the same code
            if (isalnum((unsigned char)c) && code.size() < 16) code += char(toupper((unsigned char)c));
        std::vector<uint8_t> reply;
        const uint8_t status = code.empty() ? uint8_t(online::kNoSession)
                                            : online::call(online::kResolve, std::vector<uint8_t>(code.begin(), code.end()), &reply);
        if (status != online::kOk || !resultLength(reply.data(), reply.size()))
        {
            if (status == online::kOtherGame && reply.size() == online::kGameTagSize + 2 &&
                !online::gameTagDifference(online::game(), reply.data()))
            {
                // The same game, and another version of the runtime's online play
                const unsigned theirs = unsigned(reply[online::kGameTagSize]) << 8 | reply[online::kGameTagSize + 1];
                reason = "That match is hosted by another version of Backbreaker Recompiled. Both players need the same one.";
                warn("[session] friend code %s: that match is hosted by a game whose online play is revision %u, and this one's is %u: "
                     "both players need the same version of Backbreaker Recompiled", code.c_str(), theirs, unsigned(online::kRevision));
                return false;
            }
            if (status == online::kOtherGame && reply.size() >= online::kGameTagSize)
            {
                const char* what = online::gameTagDifference(online::game(), reply.data());
                reason = "That match is hosted by a game that is not the same as yours.";
                warn("[session] friend code %s: that match is hosted by a game that is not the same as this one: %s differ(s). Both players need "
                     "the same version of the game and of Title Update 2", code.c_str(), what ? what : "nothing this game can name");
                return false;
            }
            reason = status == online::kNoSession ? "No match has this code. Check it with your friend."
                     : status == online::kLimit ? "Too many wrong codes. Wait a while before the next try."
                     : status == online::kNoAnswer ? "The online service did not answer." : "The online service refused.";
            warn("[session] friend code %s: %s", code.c_str(), status == online::kNoSession ? "no session has it"
                 : status == online::kLimit ? "too many wrong codes from this address: the service makes it wait before the next try"
                 : status == online::kNoAnswer ? "the service did not answer" : "refused");
            return false;
        }
        online::addPeer(online::get32(reply.data() + 24));
        {
            std::lock_guard guard(g_lock);
            memcpy(g_invite, reply.data(), sizeof g_invite);
            g_haveInvite = true;
            g_inviteTold = false;
        }
        info("[session] friend code %s is session %s: handed to the game as an accepted invitation", code.c_str(), hex(reply.data(), 8).c_str());
        tellOfInvite();
        return true;
    }

    void tellOfInvite()
    {
        {
            std::lock_guard guard(g_lock);
            if (!g_haveInvite || g_inviteTold) return;
        }
        // Whether a listener took it says whether the game has been told: before the game has
        // made its listener there is no one to tell, and the listener's creation calls this again
        if (kernel::notify(XN_LIVE_INVITE_ACCEPTED, 0))
        {
            std::lock_guard guard(g_lock);
            g_inviteTold = true;
        }
    }

    // XInviteGetAcceptedInfo: XINVITE_INFO { u64 invitee; u64 inviter; u32 title; XSESSION_INFO host; BOOL fromGameInvite }
    bool acceptedInvite(uint32_t out)
    {
        uint8_t r[kServiceResultSize];
        {
            std::lock_guard guard(g_lock);
            if (!g_haveInvite) return false;
            memcpy(r, g_invite, sizeof r);
        }
        if (!fill(out, 0, kInviteInfoSize)) return false;
        write64(out + 0, online::xuid());
        write64(out + 8, online::get64(r + 28)); // the host's
        write32(out + 16, 0x464F07DA);           // the game's title ID
        copyIn(out + 20, r, 8);
        online::writeXnAddr(out + 28, online::get32(r + 24));
        copyIn(out + 64, r + 8, 16);
        write32(out + 80, 1);
        return true;
    }

    bool sessionMessage(uint32_t msg, uint32_t overlapped, uint32_t buf, uint32_t length, uint32_t& result)
    {
        static const struct { uint32_t msg, length; const char* name; } kMessages[] = {
            { 0x000B0006, 24, "XUserSetContext" },
            { 0x000B0010, 28, "XSessionCreate" },
            { 0x000B0011, 16, "XSessionDelete" },
            { 0x000B0012, 20, "XSessionJoin" },
            { 0x000B0013, 20, "XSessionLeave" },
            { 0x000B0014, 16, "XSessionStart" },
            { 0x000B0015, 16, "XSessionEnd" },
            { 0x000B0018, 16, "XSessionModify" },
            { 0x000B001A, 32, "XSessionArbitrationRegister" },
            { 0x000B001B, 20, "XSessionSearchByID" },
            { 0x000B001C, 36, "XSessionSearchEx" },
            { 0x000B001D, 24, "XSessionGetDetails" },
            { 0x000B0025, 24, "XSessionWriteStats" },
            { 0x000B0026, 16, "XSessionFlushStats" },
        };
        const char* name = nullptr;
        for (auto& m : kMessages)
            if (m.msg == msg)
            {
                if (length < m.length || !span(buf, m.length))
                {
                    warn("[session] %s with a %u-byte message at %08X: refused", m.name, length, buf);
                    result = kernel::completeOverlapped(overlapped, ERROR_INVALID_PARAMETER);
                    return true;
                }
                name = m.name;
            }
        if (!name) return false;

        if (msg == 0x000B0006) // { u32 user; 12 bytes; XUSER_CONTEXT { u32 id; u32 value } }: kept, then handled as before
        {
            if (read32(buf) == 0)
            {
                std::lock_guard guard(g_lock);
                g_contexts[read32(buf + 16)] = read32(buf + 20);
            }
            return false;
        }
        if (!online::connected())
        {
            result = kernel::completeOverlapped(overlapped, X_ONLINE_E_SESSION_NOT_LOGGED_ON);
            return true;
        }
        uint32_t r;
        switch (msg)
        {
        case 0x000B0010: r = create(overlapped, buf); break;
        case 0x000B0011:
        case 0x000B0014:
        case 0x000B0015: r = stateChange(overlapped, buf, msg); break;
        case 0x000B0012: r = members(buf, true); break;
        case 0x000B0013: r = members(buf, false); break;
        case 0x000B0018: r = modify(overlapped, buf); break;
        case 0x000B001B: r = searchById(overlapped, buf); break;
        case 0x000B001C: r = search(overlapped, buf); break;
        case 0x000B001D: r = details(buf); break;
        case 0x000B001A: // ranked only, and a ranked session can't be made
            r = ERROR_FUNCTION_FAILED;
            break;
        default: // the statistics of a finished match: taken and dropped (no leaderboards)
            r = ERROR_SUCCESS;
            break;
        }
        // A handler that asked the service returned ERROR_IO_PENDING and completes the
        // overlapped itself; every other result is final
        result = r == ERROR_IO_PENDING ? r : kernel::completeOverlapped(overlapped, r);
        return true;
    }
}

// u32 XamSessionCreateHandle(HANDLE* Handle)
// u32 XamShowFriendsUI(u32 UserIndex): the lobby's Invite Friends. On the console the Guide's
// friends list, from which an invitation is sent. Here the host's game shows its friend code and
// puts it on the clipboard: the friend's game takes the code (kernel::askFriendCode).
GUEST_IMPORT(XamShowFriendsUI)
{
    ctx.r3.u64 = 0;
    if (!online::connected()) return;
    const std::string code = kernel::friendCode();
    if (code.empty())
    {
        info("[session] Invite Friends: this game hosts no session with a friend code");
        kernel::postNotice({ "INVITE FRIENDS", "The host of this match has its friend code.", {} });
        return;
    }
    info("[session] Invite Friends: friend code %s shown", code.c_str());
    kernel::postNotice({ "FRIEND CODE  " + kernel::spoken(code),
                         "Copied. Your friend presses F2 (or View + Y) and enters it.", kernel::spoken(code) });
}

// u32 XamShowGamerCardUIForXUID(u32 UserIndex, XUID Player): View Gamer Card in the Hosted Games
// table and the lobby. A player here is a name and nothing more, so there is no card to show.
GUEST_IMPORT(XamShowGamerCardUIForXUID)
{
    ctx.r3.u64 = 0;
    if (!online::connected()) return;
    info("[session] View Gamer Card: there are none");
    kernel::postNotice({ "NO GAMER CARD", "Players here have a name and nothing else to show.", {} });
}

// u32 XamShowPlayerReviewUI(u32 UserIndex, XUID Player): Player Review, the console's way to rate
// or report someone after a match (a Feedback button, on what looks like the online results
// screen). Here it reports, in the panel View + B opens too (kernel::reportPlayer): the player says
// in a few words what happened, and the session service keeps it for a person to review
// (docs/online-protocol.md, "Reports"). The service takes a report only about a player this game
// shared a session with on this connection, and nothing happens to anyone on its own.
GUEST_IMPORT(XamShowPlayerReviewUI)
{
    ctx.r3.u64 = 0;
    if (!online::connected()) return;
    kernel::reportPlayer(ctx.r4.u64, "Player Review");
}

// u32 XamUserCreateStatsEnumerator(u32 TitleId, u32 Kind, u64 Pivot, u32 Rows, u32 SpecCount,
// const XUSER_STATS_SPEC* Specs, u32* BufferSize, HANDLE* Enum): Xbox LIVE's Leaderboards (the
// XDK's XUserCreateStatsEnumeratorBy*, which pass their own arguments on behind Kind). There are
// none: online play here keeps no stats (a match's are accepted and dropped: XSessionWriteStats).
// It fails, and the game says so itself ("Failed to retrieve statistics", then back with B).
// Without it the success every import nobody wrote answers sent the game on with a handle and a
// size it was never given, and the game crashed soon after (a player's run, 2026-12-03).
GUEST_IMPORT(XamUserCreateStatsEnumerator)
{
    const uint32_t pSize = ctx.r9.u32, pHandle = ctx.r10.u32;
    if (span(pSize, 4)) write32(pSize, 0);
    if (span(pHandle, 4)) write32(pHandle, 0xFFFFFFFF); // INVALID_HANDLE_VALUE
    static std::atomic<uint64_t> asked{0};
    if (asked.fetch_add(1) < 3)
        info("[session] Leaderboards: there are none (online play here keeps no stats)");
    ctx.r3.u64 = ERROR_FUNCTION_FAILED;
}

GUEST_IMPORT(XamSessionCreateHandle)
{
    const uint32_t out = ctx.r3.u32;
    if (!span(out, 4)) { ctx.r3.u64 = ERROR_INVALID_PARAMETER; return; }
    write32(out, kernel::registerObject(new Session));
    ctx.r3.u64 = ERROR_SUCCESS;
}

// u32 XamSessionRefObjByHandle(HANDLE Handle, void** Object): what the XDK's calls then pass in
// their messages
GUEST_IMPORT(XamSessionRefObjByHandle)
{
    Session* s = kernel::objectAs<Session>(kernel::objectFromHandle(ctx.r3.u32));
    if (!s || !span(ctx.r4.u32, 4))
    {
        if (span(ctx.r4.u32, 4)) write32(ctx.r4.u32, 0);
        ctx.r3.u64 = ERROR_INVALID_HANDLE;
        return;
    }
    write32(ctx.r4.u32, s->guest);
    ctx.r3.u64 = ERROR_SUCCESS;
}
