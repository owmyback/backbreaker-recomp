// Tests the cryptography of the online protocol (roadmap phase 12, #223): runtime/online/crypto.cpp
// (the three primitives, computed by the vendored Monocypher) and runtime/online/noise.cpp (the
// handshake's initiator and the replay window). No game files, no network.
//
// What is checked:
//   - X25519, ChaCha20-Poly1305 and BLAKE2b against the RFCs' own examples (7748, 8439, 7693)
//   - all 518 X25519 and 316 ChaCha20-Poly1305 tests of Project Wycheproof (tests/data/online/):
//     the right answer where there is one, and every forged or damaged message refused
//   - a low-order public key gives no shared secret
//   - HMAC-BLAKE2b and Noise's HKDF against values from Python's standard library
//   - the handshake against the test vector of two other Noise implementations (cacophony,
//     snow): our first message is theirs byte for byte, their answer is accepted, the handshake
//     hash and the keys are theirs (the transport messages that follow decrypt and match)
//   - a damaged or forged answer is refused and leaves the handshake able to take the real one;
//     an answer from another key's holder is refused; a low-order service key is refused
//   - the replay window against a plain model of it, over random and adversarial orders
//   - the game's tag (game_tag.cpp) against the same hashes from Python's hashlib
//   - Argon2id and a new installation's puzzle against tools/session_service.py's (Python's
//     `cryptography`), and what solves it
//   - the players' own keys: both sides get the same two, crossed; a datagram opens once, on the
//     other side only, and not when a bit of it or its number is changed; low-order and own keys
//     are refused
//
// Build and run (docs/testing.md / .github/workflows/ci.yml), from the repository's folder:
//   clang -c -O2 runtime/online/monocypher/monocypher.c -o build/monocypher.o
//   clang++ -std=c++20 -Wall -Wextra -O2 -I runtime tests/noise_test.cpp runtime/online/noise.cpp \
//       runtime/online/crypto.cpp runtime/online/game_tag.cpp build/monocypher.o -o build/noise_test && build/noise_test
//
// `noise_test --initiate STATIC SERVICE_KEY PROLOGUE PAYLOAD` (hexadecimal) is the handshake as a
// filter for tests/test_online_noise.py: it prints the first message, reads the answer from its
// input, and prints the answer's payload, the two keys and the handshake hash, or "refused".
// `noise_test --pair SECRET THEIR_PUBLIC NUMBER DATAGRAM` prints the two keys and the sealed datagram.
#include "online/crypto.h"
#include "online/game_tag.h"
#include "online/noise.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;
using namespace online;

static int failures = 0, checks = 0;

static void ok(bool good, const std::string& what)
{
    checks++;
    if (!good) failures++, printf("FAIL %s\n", what.c_str());
}

static Bytes unhex(const std::string& text)
{
    Bytes out;
    if (text == "-") return out;
    for (size_t i = 0; i + 1 < text.size(); i += 2) out.push_back(uint8_t(std::stoul(text.substr(i, 2), nullptr, 16)));
    return out;
}

static std::string hex(const uint8_t* p, size_t n)
{
    std::string out;
    char b[3];
    for (size_t i = 0; i < n; i++) snprintf(b, sizeof b, "%02x", p[i]), out += b;
    return out;
}
static std::string hex(const Bytes& b) { return hex(b.data(), b.size()); }

static std::vector<std::vector<std::string>> lines(const std::string& path)
{
    std::vector<std::vector<std::string>> out;
    std::ifstream in(path);
    if (!in) { printf("FAIL cannot read %s (run from the repository's folder, or give the data folder)\n", path.c_str()); failures++; return out; }
    for (std::string line; std::getline(in, line);)
    {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream words(line);
        out.emplace_back();
        for (std::string w; words >> w;) out.back().push_back(w);
    }
    return out;
}

static void rfcExamples()
{
    // RFC 7748, 6.1
    const Bytes a = unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    const Bytes b = unhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    uint8_t aPub[32], bPub[32], k1[32], k2[32];
    crypto::x25519Public(aPub, a.data());
    crypto::x25519Public(bPub, b.data());
    ok(hex(aPub, 32) == "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", "RFC 7748: Alice's public key");
    ok(hex(bPub, 32) == "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", "RFC 7748: Bob's public key");
    ok(crypto::x25519(k1, a.data(), bPub) && crypto::x25519(k2, b.data(), aPub) && !memcmp(k1, k2, 32) &&
           hex(k1, 32) == "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", "RFC 7748: the shared secret, from both sides");

    // RFC 8439, 2.8.2
    const Bytes key = unhex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    const Bytes nonce = unhex("070000004041424344454647"), ad = unhex("50515253c0c1c2c3c4c5c6c7");
    const std::string text = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    Bytes sealed(text.size() + 16), opened(text.size());
    crypto::sealWithNonce(sealed.data(), key.data(), nonce.data(), ad.data(), ad.size(), (const uint8_t*)text.data(), text.size());
    ok(hex(sealed) == "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b1a71de0a9e06"
                      "0b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d2"
                      "6586cec64b61161ae10b594f09e26a7e902ecbd0600691", "RFC 8439: the sealed text and its tag");
    ok(crypto::openWithNonce(opened.data(), key.data(), nonce.data(), ad.data(), ad.size(), sealed.data(), sealed.size()) &&
           std::string(opened.begin(), opened.end()) == text, "RFC 8439: opens again");
    // The counter form: four zero bytes, then the counter, little-endian (Noise's layout)
    const Bytes counterNonce = unhex("000000000807060504030201");
    Bytes x(4 + 16), y(4 + 16);
    crypto::sealWithNonce(x.data(), key.data(), counterNonce.data(), nullptr, 0, (const uint8_t*)"abcd", 4);
    crypto::seal(y.data(), key.data(), 0x0102030405060708ull, nullptr, 0, (const uint8_t*)"abcd", 4);
    ok(x == y, "a counter becomes the nonce's last eight bytes, little-endian");
    uint8_t out[4];
    ok(!crypto::open(out, key.data(), 0x0102030405060709ull, nullptr, 0, y.data(), y.size()), "another counter does not open it");
    ok(!crypto::open(out, key.data(), 1, nullptr, 0, y.data(), 15), "fewer bytes than a tag are refused, not read");

    // RFC 7693, appendix A
    uint8_t h[64];
    crypto::hash(h, (const uint8_t*)"abc", 3);
    ok(hex(h, 64) == "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d17d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923",
       "RFC 7693: BLAKE2b of abc");
    uint8_t h2[64];
    crypto::hash(h2, (const uint8_t*)"a", 1, (const uint8_t*)"bc", 2);
    ok(!memcmp(h, h2, 64), "a hash over two pieces is the hash of both together");

    // HMAC-BLAKE2b and the HKDF, from Python: hmac.new(key, msg, hashlib.blake2b)
    uint8_t m[64];
    crypto::hmac(m, (const uint8_t*)"key", 3, (const uint8_t*)"The quick brown fox jumps over the lazy dog", 43);
    ok(hex(m, 64) == "92294f92c0dfb9b00ec9ae8bd94d7e7d8a036b885a499f149dfe2fd2199394aaaf6b8894a1730cccb2cd050f9bcf5062a38b51b0dab33207f8ef35ae2c9df51b",
       "HMAC-BLAKE2b with a short key");
    Bytes longKey(200, 0xAA);
    crypto::hmac(m, longKey.data(), longKey.size(), (const uint8_t*)"x", 1, (const uint8_t*)"yz", 2);
    ok(hex(m, 64) == "bac43143e3f1a0a4d64dcba4858bb2e79f0d9fba73fba47aa3cabf53cd908a8bdb368951314ce34f72697683d1c59125afb550e1569cd179df861e0648ad4ad8", "HMAC-BLAKE2b with a key longer than a block, over two pieces");
    uint8_t ck[64], o1[64], o2[64];
    for (int i = 0; i < 64; i++) ck[i] = uint8_t(i);
    crypto::hkdf2(o1, o2, ck, (const uint8_t*)"input key material", 18);
    ok(hex(o1, 64) == "a94ec1ceaa5ac0280eafc97980003e4019176e4bf7c914c45fb0bbda0b22a9954d01f3697bbf32817ed0fccbf6dd1ebd24c0b05611051e63dc56e131af4f7c10" && hex(o2, 64) == "f9d83f6c5d34695529eb8e35c8a2ed78658092e7c3b38fdf0cea2a2096b6f6e542af644e298508f37da08860db285a8ad4b604c1f160f23356df6b28c183508d", "Noise's HKDF, two outputs");
    crypto::hkdf2(ck, o2, ck, (const uint8_t*)"input key material", 18);
    ok(!memcmp(ck, o1, 64), "the HKDF's first output may replace the chaining key it came from");
    ok(crypto::equal(o1, ck, 64) && !crypto::equal(o1, o2, 64), "comparison");

    // Argon2id, and a try at a new installation's puzzle, from Python (session_service.argon2id, work_hash)
    std::vector<uint64_t> work(32768 * 128);
    uint8_t argon[32], password[54] = {}, salt[32] = { 1 };
    crypto::argon2id(argon, work.data(), 32768, 1, password, sizeof password, salt, sizeof salt);
    ok(hex(argon, 32) == "2e0b650c7f888fcc85dff689efe4236ccf9681602db50d761ddd70b45134e8ed", "Argon2id, 32 MiB, one pass, one lane");
    uint8_t gameKey[32], serviceKey[32];
    for (int i = 0; i < 32; i++) gameKey[i] = uint8_t(i), serviceKey[i] = uint8_t(32 + i);
    noise::workHash(argon, work.data(), 64, 1, gameKey, 0x0102030405060708ull, serviceKey);
    ok(hex(argon, 32) == "2887c62cf86fd40bf430c79e131d4e284b6b2c3407caaaa869a45098d9b82378", "a try at the puzzle, as the service makes it");
    const uint8_t zeros[32] = { 0x00, 0x1F, 0xFF };
    ok(noise::solves(zeros, 0) && noise::solves(zeros, 8) && noise::solves(zeros, 11) && !noise::solves(zeros, 12),
       "a hash solves a puzzle of as many zero bits as it starts with, and no more");
}

static void wycheproof(const std::string& dir)
{
    int valid = 0, acceptable = 0, zero = 0;
    for (const auto& t : lines(dir + "/wycheproof_x25519.txt"))
    {
        if (t.size() != 5) { ok(false, "x25519 line " + t[0]); continue; }
        const Bytes pub = unhex(t[2]), priv = unhex(t[3]), want = unhex(t[4]);
        uint8_t got[32];
        const bool usable = crypto::x25519(got, priv.data(), pub.data());
        // Valid or acceptable, the number is the same: Wycheproof's "acceptable" are public keys
        // a library may refuse (low order, not canonical, on the twist), not other answers
        ok(!memcmp(got, want.data(), 32), "Wycheproof X25519 " + t[0]);
        const bool allZero = want == Bytes(32, 0);
        ok(usable == !allZero, "Wycheproof X25519 " + t[0] + ": only an all-zero secret is refused");
        (t[1] == "valid" ? valid : acceptable)++;
        zero += allZero;
    }
    ok(valid == 264 && acceptable == 254, "all 518 X25519 tests were there");
    ok(zero > 0, "some of them are low-order points");

    int good = 0, bad = 0;
    for (const auto& t : lines(dir + "/wycheproof_chacha20_poly1305.txt"))
    {
        if (t.size() != 8) { ok(false, "chacha line " + t[0]); continue; }
        const Bytes key = unhex(t[2]), nonce = unhex(t[3]), ad = unhex(t[4]), msg = unhex(t[5]), ct = unhex(t[6]), tag = unhex(t[7]);
        Bytes sealed = ct;
        sealed.insert(sealed.end(), tag.begin(), tag.end());
        Bytes opened(ct.size() + 1, 0xEE), ours(msg.size() + 16); // 0xEE: what a refused message must not leave there
        const bool opens = crypto::openWithNonce(opened.data(), key.data(), nonce.data(), ad.data(), ad.size(), sealed.data(), sealed.size());
        opened.resize(ct.size());
        if (t[1] == "valid")
        {
            crypto::sealWithNonce(ours.data(), key.data(), nonce.data(), ad.data(), ad.size(), msg.data(), msg.size());
            ok(ours == sealed, "Wycheproof ChaCha20-Poly1305 " + t[0] + ": seals to the same bytes");
            ok(opens && opened == msg, "Wycheproof ChaCha20-Poly1305 " + t[0] + ": opens");
            good++;
        }
        else
        {
            ok(!opens, "Wycheproof ChaCha20-Poly1305 " + t[0] + ": refused");
            ok(opened == Bytes(ct.size(), 0), "Wycheproof ChaCha20-Poly1305 " + t[0] + ": nothing of a refused message is handed out");
            bad++;
        }
    }
    ok(good == 256 && bad == 60, "all 316 ChaCha20-Poly1305 tests were there");
}

static void handshakeVectors(const std::string& dir)
{
    const auto all = lines(dir + "/noise_ik_vectors.txt");
    int vectors = 0;
    for (size_t i = 0; i < all.size(); i++)
    {
        if (all[i][0] != "vector") continue;
        vectors++;
        const std::string name = "Noise vector " + std::to_string(vectors);
        const Bytes prologue = unhex(all[i][1]), s = unhex(all[i][2]), e = unhex(all[i][3]), rs = unhex(all[i][4]);
        std::vector<std::pair<Bytes, Bytes>> messages;
        for (size_t j = i + 1; j < all.size() && all[j][0] == "message"; j++) messages.push_back({ unhex(all[j][1]), unhex(all[j][2]) });
        if (messages.size() < 4) { ok(false, name + ": four messages"); continue; }
        uint8_t servicePublic[32];
        crypto::x25519Public(servicePublic, rs.data());

        noise::Initiator hs(s.data(), servicePublic, prologue.data(), prologue.size(), e.data());
        Bytes first, payload;
        noise::Keys keys;
        ok(hs.write(messages[0].first.data(), messages[0].first.size(), first) && first == messages[0].second, name + ": our first message is theirs");
        ok(!hs.write(messages[0].first.data(), messages[0].first.size(), first), name + ": a handshake writes once");

        // A damaged answer, then one made by someone without the service's key, then the real one
        Bytes damaged = messages[1].second;
        damaged[damaged.size() / 2] ^= 0x10;
        ok(!hs.read(damaged.data(), damaged.size(), payload, keys), name + ": a damaged answer is refused");
        damaged = messages[1].second;
        damaged[3] ^= 1; // in the ephemeral key
        ok(!hs.read(damaged.data(), damaged.size(), payload, keys), name + ": an answer with another ephemeral key is refused");
        ok(!hs.read(messages[1].second.data(), 47, payload, keys), name + ": an answer too short for a key and a tag is refused");
        ok(hs.read(messages[1].second.data(), messages[1].second.size(), payload, keys) && payload == messages[1].first,
           name + ": the real answer is still accepted, with its payload");
        ok(!hs.read(messages[1].second.data(), messages[1].second.size(), payload, keys), name + ": a handshake finishes once");
        if (all[i][6] != "-") ok(hex(hs.handshakeHash(), 64) == all[i][6], name + ": the handshake hash");

        // The transport messages: no associated data, each direction counting from 0
        uint64_t sent = 0, received = 0;
        for (size_t m = 2; m < messages.size(); m++)
        {
            const bool ours = m % 2 == 0;
            Bytes out(messages[m].first.size() + 16), in(messages[m].first.size());
            if (ours)
            {
                crypto::seal(out.data(), keys.send, sent++, nullptr, 0, messages[m].first.data(), messages[m].first.size());
                ok(out == messages[m].second, name + ": transport message " + std::to_string(m) + " (ours)");
            }
            else
                ok(crypto::open(in.data(), keys.receive, received++, nullptr, 0, messages[m].second.data(), messages[m].second.size()) &&
                       in == messages[m].first, name + ": transport message " + std::to_string(m) + " (theirs)");
        }

        // Someone else's key in the service's place: the same answer proves nothing
        Bytes other = rs;
        other[0] ^= 1;
        uint8_t otherPublic[32];
        crypto::x25519Public(otherPublic, other.data());
        noise::Initiator wrong(s.data(), otherPublic, prologue.data(), prologue.size(), e.data());
        ok(wrong.write(nullptr, 0, first) && !wrong.read(messages[1].second.data(), messages[1].second.size(), payload, keys),
           name + ": the answer is refused by a game that expects another service key");
        // Another prologue (another protocol version): refused
        noise::Initiator versioned(s.data(), servicePublic, (const uint8_t*)"other", 5, e.data());
        ok(versioned.write(messages[0].first.data(), messages[0].first.size(), first) && first != messages[0].second &&
               !versioned.read(messages[1].second.data(), messages[1].second.size(), payload, keys), name + ": another prologue, another handshake");
    }
    ok(vectors == 2, "two Noise vectors (cacophony's and snow's)");

    // A service key of low order: no handshake
    const uint8_t lowOrder[32] = { 1 };
    uint8_t s[32] = { 7 };
    Bytes first;
    noise::Initiator hs(s, lowOrder, nullptr, 0);
    ok(hs.good() && !hs.write(nullptr, 0, first) && !hs.good(), "a low-order service key is refused");
    // Two handshakes with the system's random bytes differ
    uint8_t rs[32];
    const uint8_t rsSecret[32] = { 9 };
    crypto::x25519Public(rs, rsSecret);
    noise::Initiator a(s, rs, nullptr, 0), b(s, rs, nullptr, 0);
    Bytes ma, mb;
    ok(a.write(nullptr, 0, ma) && b.write(nullptr, 0, mb) && ma.size() == 96 && ma != mb, "each handshake has its own ephemeral key");
    uint8_t r1[32] = {}, r2[32] = {};
    ok(crypto::randomBytes(r1, 32) && crypto::randomBytes(r2, 32) && memcmp(r1, r2, 32) != 0, "the system's random bytes");
}

static void replayWindow()
{
    {
        noise::ReplayWindow w;
        ok(w.fresh(0), "an empty window takes packet 0");
        w.take(0);
        ok(!w.fresh(0) && w.fresh(1), "a packet is taken once");
        w.take(5);
        ok(w.fresh(3) && !w.fresh(5), "an earlier packet that was not seen is still taken");
        w.take(3);
        ok(!w.fresh(3), "but once");
        w.take(300);
        ok(!w.fresh(44) && w.fresh(45) && !w.fresh(300), "one 256 or more behind the newest is too old");
        w.take(300 + (uint64_t(1) << 40));
        ok(!w.fresh(300) && w.fresh(300 + (uint64_t(1) << 40) - 255), "a jump far ahead forgets everything before it");
        noise::ReplayWindow top;
        top.take(~uint64_t(0));
        ok(!top.fresh(~uint64_t(0)) && top.fresh(~uint64_t(0) - 1), "the highest counter there is");
    }
    // Against a model: a set of what was taken and the highest
    std::mt19937_64 rng(12345);
    for (int round = 0; round < 200; round++)
    {
        noise::ReplayWindow w;
        std::set<uint64_t> taken;
        uint64_t highest = 0, at = rng() % 1000;
        bool same = true;
        for (int i = 0; i < 2000 && same; i++)
        {
            // Mostly near the newest, sometimes far behind or ahead, often a repeat
            const uint64_t r = rng() % 100;
            uint64_t c = r < 60 ? at + rng() % 8 : r < 85 ? at - std::min<uint64_t>(at, rng() % 300) : r < 95 ? at + rng() % 400 : rng() % (at + 1);
            const bool modelFresh = taken.empty() || c > highest || (highest - c < noise::ReplayWindow::kSize && !taken.count(c));
            same = w.fresh(c) == modelFresh;
            if (modelFresh)
            {
                w.take(c);
                taken.insert(c);
                highest = std::max(highest, c);
                at = std::max(at, c);
                same = same && !w.fresh(c);
            }
        }
        ok(same, "replay window agrees with its model, round " + std::to_string(round));
    }
}

// The game's tag against the same hashes made with Python's hashlib (the constants), from files
// written here: the executable's half and the archive's half change apart, a byte moved from one
// archive file to the next changes the tag, and a missing file gives none.
static void gameTags(const std::string& folder)
{
    const auto write = [&](const char* name, const Bytes& data) {
        const std::string path = folder + "/" + name;
        FILE* f = fopen(path.c_str(), "wb");
        if (f) { fwrite(data.data(), 1, data.size(), f); fclose(f); }
        return path;
    };
    Bytes big;
    for (int i = 0; i < 768; i++) big.push_back(uint8_t(i));
    const std::string text = "an executable\n";
    const std::string exe = write("tag_exe", Bytes(text.begin(), text.end())), a1 = write("tag_a1", { 'i', 'n', 'd', 'e', 'x' }), a2 = write("tag_a2", big);
    uint8_t tag[16], other[16];
    ok(online::gameTag(tag, exe, { a1, a2 }) && hex(tag, 16) == "50ec13b662f890d97e1a3c0c0f05b584", "game tag: as Python's hashlib makes it");
    ok(online::gameTagDifference(tag, tag) == nullptr, "game tag: the same game");
    Bytes moved = { 'i', 'n', 'd', 'e', 'x', 0 }, rest(big.begin() + 1, big.end());
    ok(online::gameTag(other, exe, { write("tag_b1", moved), write("tag_b2", rest) }) && hex(other + 8, 8) == "1dbd52db47c98ac2" && !memcmp(tag, other, 8),
       "game tag: a byte moved between the archive's files changes the archive's half only");
    ok(std::string(online::gameTagDifference(tag, other)) == "the update's archive", "game tag: says the archive differs");
    ok(online::gameTag(other, a1, { a1, a2 }) && memcmp(tag, other, 8) != 0 && !memcmp(tag + 8, other + 8, 8) &&
       std::string(online::gameTagDifference(tag, other)) == "the game's executable", "game tag: another executable changes the executable's half only");
    ok(!online::gameTag(other, folder + "/tag_missing", { a1, a2 }) && !online::gameTag(other, exe, { a1, folder + "/tag_missing" }), "game tag: none without its files");
    for (const char* name : { "tag_exe", "tag_a1", "tag_a2", "tag_b1", "tag_b2" }) remove((folder + "/" + name).c_str());
}

static void players()
{
    uint8_t a[32], b[32], c[32], aPub[32], bPub[32], cPub[32];
    for (int round = 0; round < 20; round++)
    {
        crypto::randomBytes(a, 32);
        crypto::randomBytes(b, 32);
        crypto::randomBytes(c, 32);
        crypto::x25519Public(aPub, a);
        crypto::x25519Public(bPub, b);
        crypto::x25519Public(cPub, c);
        noise::PairKeys ab, ba, ac;
        const std::string name = "players, round " + std::to_string(round);
        ok(noise::pairKeys(ab, a, bPub) && noise::pairKeys(ba, b, aPub) && noise::pairKeys(ac, a, cPub), name + ": keys");
        ok(!memcmp(ab.send, ba.receive, 32) && !memcmp(ab.receive, ba.send, 32), name + ": one side's sending key is the other's receiving key");
        ok(memcmp(ab.send, ab.receive, 32) != 0, name + ": the two directions have different keys");
        ok(memcmp(ab.send, ac.send, 32) != 0 && memcmp(ab.receive, ac.receive, 32) != 0 && memcmp(ab.send, ac.receive, 32) != 0,
           name + ": another player, other keys");

        const std::string text = "third and long " + std::to_string(round);
        Bytes sealed(text.size() + noise::kDatagramOverhead), opened(text.size(), 0xEE);
        noise::sealDatagram(sealed.data(), ab.send, 41, (const uint8_t*)text.data(), text.size());
        noise::ReplayWindow window, own, third;
        // Sent back to its sender, it meets the sender's receiving key, which is the other one
        ok(!noise::openDatagram(opened.data(), ab.receive, own, sealed.data(), sealed.size()), name + ": sent back to its sender it does not open (no reflection)");
        ok(!noise::openDatagram(opened.data(), ac.receive, third, sealed.data(), sealed.size()), name + ": nor does another player's");
        for (size_t i = 0; i < sealed.size(); i++)
        {
            Bytes changed = sealed;
            changed[i] ^= 0x20;
            if (noise::openDatagram(opened.data(), ba.receive, window, changed.data(), changed.size())) ok(false, name + ": a changed byte " + std::to_string(i));
        }
        ok(window.fresh(41), name + ": a refused datagram does not use up its number");
        ok(noise::openDatagram(opened.data(), ba.receive, window, sealed.data(), sealed.size()) && std::string(opened.begin(), opened.end()) == text,
           name + ": the other side opens it");
        ok(!noise::openDatagram(opened.data(), ba.receive, window, sealed.data(), sealed.size()), name + ": once");
        ok(!noise::openDatagram(opened.data(), ba.receive, window, sealed.data(), noise::kDatagramOverhead - 1), name + ": too short is refused");
        Bytes empty(noise::kDatagramOverhead);
        noise::sealDatagram(empty.data(), ab.send, 42, nullptr, 0);
        ok(noise::openDatagram(opened.data(), ba.receive, window, empty.data(), empty.size()), name + ": an empty datagram");
    }
    noise::PairKeys keys;
    const uint8_t lowOrder[32] = { 1 };
    ok(!noise::pairKeys(keys, a, lowOrder), "players: a low-order key is refused");
    ok(!noise::pairKeys(keys, a, aPub), "players: this game's own key is refused");
}

static int pair(char** argv)
{
    const Bytes secret = unhex(argv[0]), theirs = unhex(argv[1]), data = unhex(argv[3]);
    noise::PairKeys keys;
    if (secret.size() != 32 || theirs.size() != 32 || !noise::pairKeys(keys, secret.data(), theirs.data())) { printf("refused\n"); return 0; }
    Bytes sealed(data.size() + noise::kDatagramOverhead);
    noise::sealDatagram(sealed.data(), keys.send, std::stoull(argv[2]), data.data(), data.size());
    printf("%s %s %s\n", hex(keys.send, 32).c_str(), hex(keys.receive, 32).c_str(), hex(sealed).c_str());
    return 0;
}

static int initiate(char** argv)
{
    const Bytes s = unhex(argv[0]), rs = unhex(argv[1]), prologue = unhex(argv[2]), payload = unhex(argv[3]);
    if (s.size() != 32 || rs.size() != 32) return 2;
    noise::Initiator hs(s.data(), rs.data(), prologue.data(), prologue.size());
    Bytes first, answerPayload;
    if (!hs.write(payload.data(), payload.size(), first)) { printf("refused\n"); return 0; }
    printf("%s\n", hex(first).c_str());
    fflush(stdout);
    // Every line is a candidate answer: the first that is accepted ends the handshake
    for (std::string line; std::getline(std::cin, line);)
    {
        const Bytes answer = unhex(line);
        noise::Keys keys;
        if (hs.read(answer.data(), answer.size(), answerPayload, keys))
        {
            printf("%s %s %s %s\n", answerPayload.empty() ? "-" : hex(answerPayload).c_str(), hex(keys.send, 32).c_str(),
                   hex(keys.receive, 32).c_str(), hex(hs.handshakeHash(), 64).c_str());
            return 0;
        }
        printf("refused\n");
        fflush(stdout);
    }
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 6 && std::string(argv[1]) == "--initiate") return initiate(argv + 2);
    if (argc == 6 && std::string(argv[1]) == "--pair") return pair(argv + 2);
    const std::string dir = argc > 1 ? argv[1] : "tests/data/online";
    rfcExamples();
    wycheproof(dir);
    handshakeVectors(dir);
    replayWindow();
    players();
    {
        const auto folder = std::filesystem::temp_directory_path() / ("bb_noise_test_" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(folder);
        gameTags(folder.string());
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
