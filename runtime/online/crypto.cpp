// See crypto.h. Monocypher is used for exactly what is named there.
#ifdef _WIN32
#define _CRT_RAND_S // rand_s, before anything includes stdlib.h
#endif
#include "crypto.h"

extern "C" {
#include "monocypher/monocypher.h"
}

#include <cstring>

#ifdef _WIN32
#include <cstdlib>
#else
#include <cerrno>
#include <sys/random.h>
#endif

namespace online::crypto
{
    bool randomBytes(uint8_t* out, size_t size)
    {
#ifdef _WIN32
        for (size_t i = 0; i < size;)
        {
            unsigned v = 0;
            if (rand_s(&v) != 0) return false; // the system's generator (RtlGenRandom)
            for (size_t b = 0; b < 4 && i < size; b++, i++) out[i] = uint8_t(v >> (b * 8));
        }
        return true;
#else
        for (size_t got = 0; got < size;)
        {
            const ssize_t n = getrandom(out + got, size - got, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            got += size_t(n);
        }
        return true;
#endif
    }

    void x25519Public(uint8_t publicKey[32], const uint8_t secretKey[32]) { crypto_x25519_public_key(publicKey, secretKey); }

    bool x25519(uint8_t shared[32], const uint8_t secretKey[32], const uint8_t theirPublicKey[32])
    {
        crypto_x25519(shared, secretKey, theirPublicKey);
        static const uint8_t zero[32] = {};
        return crypto_verify32(shared, zero) != 0;
    }

    void sealWithNonce(uint8_t* out, const uint8_t key[32], const uint8_t nonce[12], const uint8_t* ad, size_t adSize, const uint8_t* plain, size_t size)
    {
        // The first (here: only) message of Monocypher's stream construction with an IETF nonce
        // is RFC 8439's ChaCha20-Poly1305; the context's next key is never used
        crypto_aead_ctx ctx;
        crypto_aead_init_ietf(&ctx, key, nonce);
        crypto_aead_write(&ctx, out, out + size, ad, adSize, plain, size);
        crypto_wipe(&ctx, sizeof ctx);
    }

    bool openWithNonce(uint8_t* out, const uint8_t key[32], const uint8_t nonce[12], const uint8_t* ad, size_t adSize, const uint8_t* cipher, size_t size)
    {
        if (size < kTagSize) return false;
        crypto_aead_ctx ctx;
        crypto_aead_init_ietf(&ctx, key, nonce);
        const bool good = crypto_aead_read(&ctx, out, cipher + size - kTagSize, ad, adSize, cipher, size - kTagSize) == 0;
        crypto_wipe(&ctx, sizeof ctx);
        if (!good && size > kTagSize) std::memset(out, 0, size - kTagSize);
        return good;
    }

    namespace
    {
        void nonceOf(uint8_t nonce[12], uint64_t n)
        {
            std::memset(nonce, 0, 4);
            for (int i = 0; i < 8; i++) nonce[4 + i] = uint8_t(n >> (i * 8));
        }
    }

    void seal(uint8_t* out, const uint8_t key[32], uint64_t nonce, const uint8_t* ad, size_t adSize, const uint8_t* plain, size_t size)
    {
        uint8_t n[12];
        nonceOf(n, nonce);
        sealWithNonce(out, key, n, ad, adSize, plain, size);
    }

    bool open(uint8_t* out, const uint8_t key[32], uint64_t nonce, const uint8_t* ad, size_t adSize, const uint8_t* cipher, size_t size)
    {
        uint8_t n[12];
        nonceOf(n, nonce);
        return openWithNonce(out, key, n, ad, adSize, cipher, size);
    }

    void hash(uint8_t out[64], const uint8_t* a, size_t aSize, const uint8_t* b, size_t bSize)
    {
        crypto_blake2b_ctx ctx;
        crypto_blake2b_init(&ctx, kHashSize);
        crypto_blake2b_update(&ctx, a, aSize);
        if (bSize) crypto_blake2b_update(&ctx, b, bSize);
        crypto_blake2b_final(&ctx, out);
    }

    void hashShort(uint8_t* out, size_t outSize, const uint8_t* data, size_t size) { crypto_blake2b(out, outSize, data, size); }

    void hmac(uint8_t out[64], const uint8_t* key, size_t keySize, const uint8_t* a, size_t aSize, const uint8_t* b, size_t bSize)
    {
        constexpr size_t kBlock = 128;
        uint8_t k[kBlock] = {}, pad[kBlock], inner[kHashSize];
        if (keySize > kBlock) hash(k, key, keySize); // RFC 2104: a long key is hashed first
        else std::memcpy(k, key, keySize);
        crypto_blake2b_ctx ctx;
        for (size_t i = 0; i < kBlock; i++) pad[i] = k[i] ^ 0x36;
        crypto_blake2b_init(&ctx, kHashSize);
        crypto_blake2b_update(&ctx, pad, kBlock);
        crypto_blake2b_update(&ctx, a, aSize);
        if (bSize) crypto_blake2b_update(&ctx, b, bSize);
        crypto_blake2b_final(&ctx, inner);
        for (size_t i = 0; i < kBlock; i++) pad[i] = k[i] ^ 0x5C;
        crypto_blake2b_init(&ctx, kHashSize);
        crypto_blake2b_update(&ctx, pad, kBlock);
        crypto_blake2b_update(&ctx, inner, kHashSize);
        crypto_blake2b_final(&ctx, out);
        crypto_wipe(k, sizeof k);
        crypto_wipe(pad, sizeof pad);
        crypto_wipe(inner, sizeof inner);
    }

    void hkdf2(uint8_t out1[64], uint8_t out2[64], const uint8_t chainingKey[64], const uint8_t* input, size_t inputSize)
    {
        uint8_t temp[kHashSize], first[kHashSize];
        const uint8_t one = 1, two = 2;
        hmac(temp, chainingKey, kHashSize, input, inputSize);
        hmac(first, temp, kHashSize, &one, 1);
        hmac(out2, temp, kHashSize, first, kHashSize, &two, 1);
        std::memcpy(out1, first, kHashSize); // last, so that out1 may be the chaining key itself
        crypto_wipe(temp, sizeof temp);
        crypto_wipe(first, sizeof first);
    }

    void argon2id(uint8_t out[32], void* work, uint32_t memoryKiB, uint32_t passes, const uint8_t* password, size_t passwordSize,
                  const uint8_t* salt, size_t saltSize)
    {
        const crypto_argon2_config config{ CRYPTO_ARGON2_ID, memoryKiB, passes, 1 };
        const crypto_argon2_inputs inputs{ password, salt, uint32_t(passwordSize), uint32_t(saltSize) };
        crypto_argon2(out, 32, work, config, inputs, crypto_argon2_no_extras);
    }

    bool equal(const uint8_t* a, const uint8_t* b, size_t size)
    {
        uint8_t diff = 0;
        for (size_t i = 0; i < size; i++) diff |= a[i] ^ b[i];
        return diff == 0;
    }

    void wipe(void* secret, size_t size) { crypto_wipe(secret, size); }
}
