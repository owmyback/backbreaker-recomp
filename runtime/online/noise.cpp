// See noise.h. The names (MixHash, MixKey, EncryptAndHash, Split) are the specification's.
#include "noise.h"
#include "crypto.h"

#include <cstring>

namespace online::noise
{
    namespace
    {
        constexpr char kName[] = "Noise_IK_25519_ChaChaPoly_BLAKE2b"; // 33 characters: shorter than a hash, so it is padded, not hashed
        constexpr size_t kDh = 32, kTag = crypto::kTagSize;
    }

    Initiator::Initiator(const uint8_t staticSecret[32], const uint8_t serviceKey[32], const uint8_t* prologue, size_t prologueSize,
                         const uint8_t* ephemeralSecret)
    {
        std::memcpy(s_, staticSecret, 32);
        std::memcpy(rs_, serviceKey, 32);
        if (ephemeralSecret) std::memcpy(e_, ephemeralSecret, 32);
        else good_ = crypto::randomBytes(e_, 32);
        std::memset(k_, 0, sizeof k_);
        // InitializeSymmetric
        std::memset(h_, 0, sizeof h_);
        std::memcpy(h_, kName, sizeof kName - 1);
        std::memcpy(ck_, h_, sizeof ck_);
        mixHash(prologue, prologueSize);
        mixHash(rs_, 32); // the pre-message: <- s
    }

    Initiator::~Initiator()
    {
        crypto::wipe(s_, sizeof s_);
        crypto::wipe(e_, sizeof e_);
        crypto::wipe(k_, sizeof k_);
        crypto::wipe(ck_, sizeof ck_);
    }

    void Initiator::mixHash(const uint8_t* data, size_t size)
    {
        uint8_t next[64];
        crypto::hash(next, h_, sizeof h_, data, size);
        std::memcpy(h_, next, sizeof h_);
    }

    bool Initiator::mixKey(const uint8_t theirPublic[32], const uint8_t mySecret[32])
    {
        uint8_t dh[32], temp[64];
        const bool usable = crypto::x25519(dh, mySecret, theirPublic);
        if (usable)
        {
            crypto::hkdf2(ck_, temp, ck_, dh, sizeof dh);
            std::memcpy(k_, temp, sizeof k_); // the hash is 64 bytes, the key its first 32
        }
        crypto::wipe(dh, sizeof dh);
        crypto::wipe(temp, sizeof temp);
        return usable;
    }

    bool Initiator::write(const uint8_t* payload, size_t size, std::vector<uint8_t>& message)
    {
        if (!good_ || wrote_) return false;
        wrote_ = true;
        uint8_t ePublic[32], sPublic[32];
        crypto::x25519Public(ePublic, e_);
        crypto::x25519Public(sPublic, s_);
        message.assign(kDh + kDh + kTag + size + kTag, 0);
        uint8_t* out = message.data();
        // e
        std::memcpy(out, ePublic, kDh);
        mixHash(ePublic, kDh);
        // es
        if (!mixKey(rs_, e_)) return good_ = false;
        // s: this key's first use, so its nonce is 0, and the hash so far is the associated data
        crypto::seal(out + kDh, k_, 0, h_, sizeof h_, sPublic, kDh);
        mixHash(out + kDh, kDh + kTag);
        // ss
        if (!mixKey(rs_, s_)) return good_ = false;
        // payload: again a new key's first use
        crypto::seal(out + kDh + kDh + kTag, k_, 0, h_, sizeof h_, payload, size);
        mixHash(out + kDh + kDh + kTag, size + kTag);
        return true;
    }

    bool Initiator::read(const uint8_t* message, size_t size, std::vector<uint8_t>& payload, Keys& keys)
    {
        if (!good_ || !wrote_ || done_ || size < kDh + kTag) return false;
        // Worked on copies: a message that fails leaves this object as it was
        uint8_t h[64], ck[64], k[32];
        std::memcpy(h, h_, sizeof h);
        std::memcpy(ck, ck_, sizeof ck);
        std::memcpy(k, k_, sizeof k);
        bool good = false;
        const size_t payloadSize = size - kDh - kTag;
        std::vector<uint8_t> plain(payloadSize);
        // e
        const uint8_t* re = message;
        mixHash(re, kDh);
        // ee, se
        if (mixKey(re, e_) && mixKey(re, s_))
        {
            // payload
            good = crypto::open(plain.data(), k_, 0, h_, sizeof h_, message + kDh, size - kDh);
            if (good) mixHash(message + kDh, size - kDh);
        }
        if (!good)
        {
            std::memcpy(h_, h, sizeof h);
            std::memcpy(ck_, ck, sizeof ck);
            std::memcpy(k_, k, sizeof k);
        }
        else
        {
            // Split: the initiator sends with the first key
            uint8_t first[64], second[64];
            crypto::hkdf2(first, second, ck_, nullptr, 0);
            std::memcpy(keys.send, first, 32);
            std::memcpy(keys.receive, second, 32);
            crypto::wipe(first, sizeof first);
            crypto::wipe(second, sizeof second);
            payload = std::move(plain);
            done_ = true;
            crypto::wipe(s_, sizeof s_);
            crypto::wipe(e_, sizeof e_);
            crypto::wipe(k_, sizeof k_);
            crypto::wipe(ck_, sizeof ck_);
        }
        crypto::wipe(ck, sizeof ck);
        crypto::wipe(k, sizeof k);
        return good;
    }

    bool pairKeys(PairKeys& keys, const uint8_t mySecret[32], const uint8_t theirPublic[32])
    {
        static constexpr char kLabel[] = "backbreaker-recomp online players";
        uint8_t mine[32], shared[32], labelled[sizeof kLabel - 1 + 64], ck[64], first[64], second[64];
        crypto::x25519Public(mine, mySecret);
        const int order = std::memcmp(mine, theirPublic, 32);
        if (order == 0 || !crypto::x25519(shared, mySecret, theirPublic))
        {
            crypto::wipe(shared, sizeof shared);
            return false;
        }
        // Both sides hash the same thing: the label, then the two public keys, the lower first.
        // The holder of the lower key sends with the first key the HKDF gives.
        std::memcpy(labelled, kLabel, sizeof kLabel - 1);
        std::memcpy(labelled + sizeof kLabel - 1, order < 0 ? mine : theirPublic, 32);
        std::memcpy(labelled + sizeof kLabel - 1 + 32, order < 0 ? theirPublic : mine, 32);
        crypto::hash(ck, labelled, sizeof labelled);
        crypto::hkdf2(first, second, ck, shared, sizeof shared);
        std::memcpy(keys.send, order < 0 ? first : second, 32);
        std::memcpy(keys.receive, order < 0 ? second : first, 32);
        crypto::wipe(shared, sizeof shared);
        crypto::wipe(ck, sizeof ck);
        crypto::wipe(first, sizeof first);
        crypto::wipe(second, sizeof second);
        return true;
    }

    void sealDatagram(uint8_t* out, const uint8_t key[32], uint64_t counter, const uint8_t* data, size_t size)
    {
        for (int i = 0; i < 8; i++) out[i] = uint8_t(counter >> (56 - i * 8));
        crypto::seal(out + 8, key, counter, out, 8, data, size); // the number is under the tag too
    }

    bool openDatagram(uint8_t* out, const uint8_t key[32], ReplayWindow& window, const uint8_t* packet, size_t size)
    {
        if (size < kDatagramOverhead) return false;
        uint64_t counter = 0;
        for (int i = 0; i < 8; i++) counter = counter << 8 | packet[i];
        if (!window.fresh(counter)) return false;
        if (!crypto::open(out, key, counter, packet, 8, packet + 8, size - 8)) return false;
        window.take(counter);
        return true;
    }

    bool ReplayWindow::fresh(uint64_t counter) const
    {
        if (!any_ || counter > highest_) return true;
        const uint64_t behind = highest_ - counter;
        if (behind >= kSize) return false;
        return !(seen_[behind / 64] >> (behind % 64) & 1);
    }

    void ReplayWindow::take(uint64_t counter)
    {
        if (!any_)
        {
            any_ = true;
            highest_ = counter;
            seen_[0] = 1;
            return;
        }
        if (counter > highest_)
        {
            // Bit i stands for highest_ - i: a newer highest moves every bit up by the difference
            const uint64_t shift = counter - highest_;
            if (shift >= kSize) std::memset(seen_, 0, sizeof seen_);
            else
            {
                const size_t words = size_t(shift / 64), bits = size_t(shift % 64);
                for (size_t i = kSize / 64; i-- > 0;)
                {
                    uint64_t v = i >= words ? seen_[i - words] << bits : 0;
                    if (bits && i > words) v |= seen_[i - words - 1] >> (64 - bits);
                    seen_[i] = v;
                }
            }
            highest_ = counter;
            seen_[0] |= 1;
            return;
        }
        const uint64_t behind = highest_ - counter;
        if (behind < kSize) seen_[behind / 64] |= uint64_t(1) << (behind % 64);
    }

    void workHash(uint8_t out[32], void* work, uint32_t memoryKiB, uint32_t passes, const uint8_t gameKey[32], uint64_t nonce,
                  const uint8_t serviceKey[32])
    {
        uint8_t password[14 + 32 + 8];
        std::memcpy(password, "bb-online work", 14);
        std::memcpy(password + 14, gameKey, 32);
        for (int i = 0; i < 8; i++) password[46 + i] = uint8_t(nonce >> (56 - 8 * i));
        crypto::argon2id(out, work, memoryKiB, passes, password, sizeof password, serviceKey, 32);
    }

    bool solves(const uint8_t hash[32], unsigned bits)
    {
        for (unsigned i = 0; i < bits / 8; i++)
            if (hash[i]) return false;
        return bits % 8 == 0 || hash[bits / 8] >> (8 - bits % 8) == 0;
    }
}
