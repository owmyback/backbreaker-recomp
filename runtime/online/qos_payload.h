#pragma once
// The QoS payload a host publishes and every game that looks at its session reads (#214). The
// runtime reads it the way the game does before the game sees it, and passes it on only when it is
// in the format the game's own writer makes (runtime/kernel/xnet.cpp, XNetQosLookup). Header-only
// and standard C++ only, so tests/qos_payload_test.cpp checks it without the game.
//
// The format, most significant bit first (Title Update 2: sub_82673E70 writes it, sub_82678000
// reads it):
//   3 bits: users, each 64 bits (a XUID)
//   3 bits: groups, each 3 bits of users, each 64 bits
//   32 bits, 1 bit, 3 bits
//   5 bits: contexts, each a 32-bit id and a 32-bit value
//   5 bits: properties, each a 32-bit id (its type in the top 4 bits) and a 32-bit value
// then the rest of the last byte.
#include <cstddef>
#include <cstdint>

namespace online
{
    struct QosPayload
    {
        unsigned users = 0, contexts = 0, properties = 0;
        uint32_t bits = 0; // how many the fields take
    };

    // Users, all told: the most a console signs in (XUSER_MAX_COUNT). A game publishes its
    // signed-in players: one, here.
    constexpr unsigned kQosMostUsers = 4;
    // The property types whose value fits the format's 32 bits (XUSER_DATA_TYPE_INT32, _FLOAT)
    constexpr unsigned kQosInt32 = 1, kQosFloat = 5;

    namespace detail
    {
        struct BitReader
        {
            const uint8_t* data;
            size_t bits, at = 0;
            bool ok = true;

            uint64_t read(unsigned n)
            {
                if (!ok || n > 64 || at + n > bits)
                {
                    ok = false;
                    return 0;
                }
                uint64_t v = 0;
                for (unsigned i = 0; i < n; i++, at++)
                    v = v << 1 | ((data[at >> 3] >> (7 - (at & 7))) & 1);
                return v;
            }
        };
    }

    // True when `data` is a payload in the game's format: every field inside it, no more users than
    // kQosMostUsers, every property one of the two 4-byte types, and nothing after the last field
    // but the rest of its byte. `out`, when given, gets the counts (also for a payload refused).
    inline bool checkQosPayload(const uint8_t* data, size_t size, QosPayload* out = nullptr)
    {
        QosPayload p;
        if (out) *out = p;
        if (!data || size == 0 || size > (SIZE_MAX >> 3))
            return false;
        detail::BitReader r{ data, size * 8 };
        bool fits = true;
        const auto users = [&](unsigned n) {
            for (unsigned i = 0; i < n && r.ok; i++)
            {
                r.read(64);
                if (++p.users > kQosMostUsers) fits = false;
            }
        };
        users(unsigned(r.read(3)));
        const unsigned groups = unsigned(r.read(3));
        for (unsigned g = 0; g < groups && r.ok; g++)
            users(unsigned(r.read(3)));
        r.read(32);
        r.read(1);
        r.read(3);
        p.contexts = unsigned(r.read(5));
        for (unsigned i = 0; i < p.contexts && r.ok; i++)
        {
            r.read(32);
            r.read(32);
        }
        p.properties = unsigned(r.read(5));
        for (unsigned i = 0; i < p.properties && r.ok; i++)
        {
            const unsigned type = unsigned(r.read(32) >> 28);
            r.read(32);
            if (type != kQosInt32 && type != kQosFloat) fits = false;
        }
        p.bits = uint32_t(r.at);
        if (out) *out = p;
        // read to its end: inside the payload, and no whole byte left over
        return r.ok && fits && size * 8 - r.at < 8;
    }
}
