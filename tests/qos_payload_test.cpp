// Checks runtime/online/qos_payload.h: which QoS payloads the runtime passes on to the game (#214).
// The payloads are built here with a bit writer in the game's format; none comes from the game. No
// game files. Build:
//   clang++ -std=c++20 -Wall -Wextra -O2 tests/qos_payload_test.cpp -o build/qos_payload_test
#include "../runtime/online/qos_payload.h"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

using online::checkQosPayload;
using online::QosPayload;

static int failures = 0, checks = 0;

static void expect(bool ok, const std::string& what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL %s\n", what.c_str());
    }
}

namespace
{
    // Most significant bit first, as the game writes
    struct BitWriter
    {
        std::vector<uint8_t> bytes;
        size_t bits = 0;

        void write(uint64_t value, unsigned n)
        {
            for (unsigned i = n; i-- > 0; bits++)
            {
                if ((bits & 7) == 0) bytes.push_back(0);
                if ((value >> i) & 1) bytes.back() |= uint8_t(0x80 >> (bits & 7));
            }
        }
    };

    // One user, six contexts and no properties unless told otherwise, as a game publishes
    struct Shape
    {
        unsigned users = 1;           // before the groups
        std::vector<unsigned> groups; // users in each group
        unsigned contexts = 6;
        std::vector<unsigned> propertyTypes;

        Shape& withUsers(unsigned n, std::vector<unsigned> inGroups = {})
        {
            users = n;
            groups = std::move(inGroups);
            return *this;
        }
        Shape& withContexts(unsigned n)
        {
            contexts = n;
            return *this;
        }
        Shape& withProperties(std::vector<unsigned> types)
        {
            propertyTypes = std::move(types);
            return *this;
        }
    };

    // A payload of that shape, the other fields as the game writes them in a player match
    std::vector<uint8_t> payload(const Shape& s)
    {
        BitWriter w;
        w.write(s.users, 3);
        for (unsigned i = 0; i < s.users; i++) w.write(0x0009000012345678ull + i, 64);
        w.write(s.groups.size(), 3);
        for (unsigned g : s.groups)
        {
            w.write(g, 3);
            for (unsigned i = 0; i < g; i++) w.write(0x0009000087654321ull + i, 64);
        }
        w.write(0x42F, 32);
        w.write(0, 1);
        w.write(2, 3);
        w.write(s.contexts, 5);
        for (unsigned i = 0; i < s.contexts; i++)
        {
            w.write(i + 1, 32);
            w.write(i * 3, 32);
        }
        w.write(s.propertyTypes.size(), 5);
        for (size_t i = 0; i < s.propertyTypes.size(); i++)
        {
            w.write(uint64_t(s.propertyTypes[i]) << 28 | (0x1000 + i), 32);
            w.write(7, 32);
        }
        return w.bytes;
    }

    bool passes(const std::vector<uint8_t>& p, QosPayload* out = nullptr) { return checkQosPayload(p.data(), p.size(), out); }
}

int main()
{
    // What a game publishes: one user, six or seven contexts, no properties (63 and 71 bytes)
    {
        QosPayload q;
        const std::vector<uint8_t> six = payload(Shape()), seven = payload(Shape().withContexts(7));
        expect(six.size() == 63 && seven.size() == 71, "a game's payload is 63 bytes with six contexts and 71 with seven");
        expect(passes(six, &q) && q.users == 1 && q.contexts == 6 && q.properties == 0 && q.bits == 500,
               "a game's payload passes, read as one user and six contexts in 500 bits");
        expect(passes(seven), "and with seven contexts");
        expect(passes(payload(Shape().withContexts(0))) && passes(payload(Shape().withContexts(31))), "no contexts, and the most the count takes");
    }

    // Users: as many as a console signs in, and not one more, however they are split
    {
        QosPayload q;
        expect(passes(payload(Shape().withUsers(0))), "no users");
        expect(passes(payload(Shape().withUsers(4)), &q) && q.users == 4, "four users");
        expect(passes(payload(Shape().withUsers(2, { 2 }))), "four users: two, and two in a group");
        expect(passes(payload(Shape().withUsers(0, { 1, 1, 1, 1 }))), "four users in four groups");
        expect(passes(payload(Shape().withUsers(0, { 0, 0, 0, 0, 0, 0, 0 }))), "seven empty groups");
        expect(!passes(payload(Shape().withUsers(5)), &q) && q.users == 5, "five users are refused");
        expect(!passes(payload(Shape().withUsers(4, { 1 }))), "five: four, and one in a group");
        expect(!passes(payload(Shape().withUsers(0, { 1, 1, 1, 1, 1 }))), "five over five groups");
        expect(!passes(payload(Shape().withUsers(7, { 7, 7, 7, 7, 7, 7, 7 })), &q) && q.users == 56,
               "the most the format can name (56) is refused");
    }

    // Properties: only the types whose value fits the format's 32 bits
    {
        expect(passes(payload(Shape().withProperties({ 1, 5 }))), "an int32 and a float property pass");
        for (unsigned type : { 0u, 2u, 3u, 4u, 6u, 7u, 8u, 15u })
            expect(!passes(payload(Shape().withProperties({ 1, type }))), "a property of type " + std::to_string(type) + " is refused");
        std::vector<unsigned> many(31, 1);
        expect(passes(payload(Shape().withProperties(many))), "31 int32 properties pass");
    }

    // Every field inside the payload, and nothing after the last one but the rest of its byte
    {
        const std::vector<uint8_t> good = payload(Shape());
        for (size_t n = 0; n < good.size(); n++)
        {
            std::vector<uint8_t> cut(good.begin(), good.begin() + n);
            expect(!passes(cut), "the payload cut to " + std::to_string(n) + " bytes is refused");
        }
        std::vector<uint8_t> longer = good;
        longer.push_back(0);
        expect(!passes(longer), "a whole byte after the last field is refused");
        std::vector<uint8_t> padded = good;
        padded.back() |= 0x0F; // the four bits after the last field
        expect(passes(padded), "whatever is in the rest of the last byte");
        expect(!checkQosPayload(nullptr, 10) && !checkQosPayload(good.data(), 0), "no payload, and an empty one, are refused");
        const uint8_t zero[1] = { 0 };
        expect(!checkQosPayload(zero, 1), "a single byte is refused (the fields take 52 bits at least)");
    }

    // Counts that point past the end are refused without reading past it
    {
        std::vector<uint8_t> p = payload(Shape().withContexts(0));
        p[0] = 0xFF; // seven users, seven groups...: far more than the bytes hold
        expect(!passes(p), "counts naming more than the payload holds are refused");
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
