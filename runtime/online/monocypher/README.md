# Monocypher 4.0.2, unchanged

`monocypher.c`, `monocypher.h` and `LICENCE.md` from the release archive of Monocypher 4.0.2
(https://monocypher.org, 2-clause BSD or CC0). Nothing in them is changed.

    sha512  monocypher-4.0.2.tar.gz
    bf275d4c53ff94af6cdc723a4e002e9f080f4d1436c86c76bb37870b34807f1d7b32331d8ff8a1aeb369e946f3769021e03e63efac25b82efc5abf54dc084714
    sha256  monocypher.c  afe2b098c8569577a84488e0b98d276d1fba6506adea68bb9241a52111734c59
    sha256  monocypher.h  f78bb31255cfb7beba66afd2137f5194c8a025cf40488b6cc1e295234d43f374

The archive's checksum is the one monocypher.org publishes next to it, and the copy on the
project's GitHub releases page is the same file. `tests/test_online_noise.py` checks the two sums
above, so a changed file fails the tests.

Only `runtime/online/crypto.cpp` includes it, and uses three things from it: X25519,
ChaCha20-Poly1305 as RFC 8439 has it, and BLAKE2b. The library's last outside audit (Cure53,
2020) was of version 3.1.1, so this copy is not taken on trust: `tests/noise_test.cpp` runs it
against the RFCs' own vectors and Project Wycheproof's edge cases (`tests/data/online/`), and
the session service computes the same handshake with other implementations (OpenSSL through
Python's `cryptography`, and the standard library's BLAKE2b), so every connection between a game
and the service is a comparison of the two.

To update: replace the three files from a release archive whose checksum you have compared with
the published one, change the sums here and in the test, and run the tests.
