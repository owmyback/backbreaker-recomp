#pragma once
// The three primitives the online protocol is made of, and nothing else of a cryptography
// library: X25519, ChaCha20-Poly1305 (RFC 8439) and BLAKE2b, with HMAC and Noise's HKDF on top
// of the last; and Argon2id (RFC 9106), for a new installation's puzzle. crypto.cpp is the only file that knows which library computes them (Monocypher
// 4.0.2, runtime/online/monocypher/), so changing the library changes one file, and
// tests/noise_test.cpp holds whichever it is to the RFCs' vectors and Project Wycheproof's.
#include <cstddef>
#include <cstdint>

namespace online::crypto
{
    constexpr size_t kKeySize = 32, kTagSize = 16, kHashSize = 64;

    // From the operating system's generator. False when it gave nothing: the caller must stop.
    bool randomBytes(uint8_t* out, size_t size);

    void x25519Public(uint8_t publicKey[32], const uint8_t secretKey[32]);
    // False when the result is all zeros (the other side sent a point of low order): such a
    // "shared" secret is known to everyone, and no key may be made from it.
    bool x25519(uint8_t shared[32], const uint8_t secretKey[32], const uint8_t theirPublicKey[32]);

    // ChaCha20-Poly1305 with a 64-bit nonce counter, laid out as Noise lays it out: four zero
    // bytes, then the counter, little-endian. `out` gets size + 16 bytes (the tag last).
    void seal(uint8_t* out, const uint8_t key[32], uint64_t nonce, const uint8_t* ad, size_t adSize, const uint8_t* plain, size_t size);
    // `size` counts the tag; `out` gets size - 16 bytes. False (and `out` zeroed) when the tag is
    // wrong or there is no room for one.
    bool open(uint8_t* out, const uint8_t key[32], uint64_t nonce, const uint8_t* ad, size_t adSize, const uint8_t* cipher, size_t size);
    // The same with all twelve nonce bytes given, for the tests' vectors
    void sealWithNonce(uint8_t* out, const uint8_t key[32], const uint8_t nonce[12], const uint8_t* ad, size_t adSize, const uint8_t* plain, size_t size);
    bool openWithNonce(uint8_t* out, const uint8_t key[32], const uint8_t nonce[12], const uint8_t* ad, size_t adSize, const uint8_t* cipher, size_t size);

    // BLAKE2b with 64 bytes of output, over one or two pieces
    void hash(uint8_t out[64], const uint8_t* a, size_t aSize, const uint8_t* b = nullptr, size_t bSize = 0);
    // BLAKE2b with a shorter output (the game's XUID from its public key)
    void hashShort(uint8_t* out, size_t outSize, const uint8_t* data, size_t size);
    // HMAC-BLAKE2b (RFC 2104 over the 128-byte block), over one or two pieces
    void hmac(uint8_t out[64], const uint8_t* key, size_t keySize, const uint8_t* a, size_t aSize, const uint8_t* b = nullptr, size_t bSize = 0);
    // Noise's HKDF with two outputs: (out1, out2) from a chaining key and input key material
    void hkdf2(uint8_t out1[64], uint8_t out2[64], const uint8_t chainingKey[64], const uint8_t* input, size_t inputSize);

    bool equal(const uint8_t* a, const uint8_t* b, size_t size); // in constant time
    // Argon2id, version 0x13, one lane, 32 bytes of output. `work` is memoryKiB KiB, 8-byte aligned.
    void argon2id(uint8_t out[32], void* work, uint32_t memoryKiB, uint32_t passes, const uint8_t* password, size_t passwordSize,
                  const uint8_t* salt, size_t saltSize);
    void wipe(void* secret, size_t size);
}
