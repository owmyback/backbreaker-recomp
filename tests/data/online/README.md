# Test vectors for the online protocol's cryptography

Read by `tests/noise_test.cpp` (the runtime's side) and `tests/test_online_noise.py` (the
service's side). None of it is game data.

- `noise_ik_vectors.json`, and the same as lines in `noise_ik_vectors.txt`: the test vector for
  `Noise_IK_25519_ChaChaPoly_BLAKE2b` from two Noise implementations that have nothing to do with
  this project or with each other: cacophony (Haskell; `vectors/cacophony.txt` at commit 8ee9d41e,
  public domain) and snow (Rust; `tests/vectors/snow.txt` at commit 09d3baf3, Apache-2.0 or MIT).
- `wycheproof_x25519.txt`, `wycheproof_chacha20_poly1305.txt`: Project Wycheproof's vectors
  (https://github.com/C2SP/wycheproof, `testvectors_v1/x25519_test.json` and
  `chacha20_poly1305_test.json` at commit c0cfeee0; Apache License 2.0, Copyright the Wycheproof
  authors), one test a line with the fields the tests use. All 518 X25519 tests; of the 325
  ChaCha20-Poly1305 tests the 316 with a 96-bit nonce, the only size the runtime's interface has.
  These are the edge cases an implementation gets wrong: low-order and non-canonical public keys,
  points on the twist, carries in Poly1305, changed tags.
