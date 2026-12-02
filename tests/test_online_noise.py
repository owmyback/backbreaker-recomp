#!/usr/bin/env python3
"""tools/online_noise.py, the service's side of the online protocol's cryptography: against the
published test vector of two other Noise implementations, against a third one where it is
installed (the `noiseprotocol` package), and against the game's side (build/noise_test, where it
was built: tests/noise_test.cpp). Also that the vendored Monocypher is the released file.

Needs the `cryptography` package, as the service does."""
import hashlib
import json
import os
import random
import subprocess
import unittest

import sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'tools'))
try:
    import online_noise as noise
except ImportError as e:  # no `cryptography`
    noise = None
    WHY = str(e)

DATA = os.path.join(HERE, 'data', 'online')
GAME_SIDE = os.path.join(HERE, '..', 'build', 'noise_test')


@unittest.skipIf(noise is None, 'the cryptography package is not installed')
class NoiseTest(unittest.TestCase):
    def vectors(self):
        with open(os.path.join(DATA, 'noise_ik_vectors.json')) as f:
            v = json.load(f)['vectors']
        self.assertEqual(len(v), 2)
        return v

    def test_the_published_vectors_from_both_sides(self):
        for v in self.vectors():
            with self.subTest(v['source']):
                prologue = bytes.fromhex(v['init_prologue'])
                rs = noise.secret_key(bytes.fromhex(v['resp_static']))
                init = noise.Initiator(noise.secret_key(bytes.fromhex(v['init_static'])), noise.public_bytes(rs), prologue,
                                       noise.secret_key(bytes.fromhex(v['init_ephemeral'])))
                resp = noise.Responder(rs, prologue, noise.secret_key(bytes.fromhex(v['resp_ephemeral'])))
                m = [(bytes.fromhex(x['payload']), bytes.fromhex(x['ciphertext'])) for x in v['messages']]
                first = init.write(m[0][0])
                self.assertEqual(first, m[0][1])
                self.assertEqual(resp.read(first), m[0][0])
                self.assertEqual(resp.remote_static, noise.public_bytes(noise.secret_key(bytes.fromhex(v['init_static']))))
                answer, r_in, r_out = resp.write(m[1][0])
                self.assertEqual(answer, m[1][1])
                payload, i_out, i_in = init.read(answer)
                self.assertEqual(payload, m[1][0])
                self.assertEqual((i_out, i_in), (r_in, r_out))
                self.assertEqual(init.handshake_hash, resp.handshake_hash)
                if 'handshake_hash' in v:
                    self.assertEqual(resp.handshake_hash.hex(), v['handshake_hash'])
                counters = [0, 0]
                for i, (plain, sealed) in enumerate(m[2:]):
                    key = (i_out, i_in)[i % 2]
                    self.assertEqual(noise.seal(key, counters[i % 2], b'', plain), sealed)
                    self.assertEqual(noise.open_(key, counters[i % 2], b'', sealed), plain)
                    counters[i % 2] += 1

    def pair(self, prologue=b'p'):
        service, game = noise.secret_key(), noise.secret_key()
        return service, game, noise.Initiator(game, noise.public_bytes(service), prologue), noise.Responder(service, prologue)

    def test_a_changed_first_message_is_refused_at_every_byte(self):
        service, game, init, _ = self.pair()
        first = init.write(b'hello')
        for i in range(len(first)):
            damaged = bytearray(first)
            damaged[i] ^= 0x04
            with self.assertRaises(noise.Refused, msg=f'byte {i}'):
                noise.Responder(service, b'p').read(bytes(damaged))
        for n in (0, 31, 95, len(first) - 1):
            with self.assertRaises(noise.Refused, msg=f'{n} bytes'):
                noise.Responder(service, b'p').read(first[:n])
        self.assertEqual(noise.Responder(service, b'p').read(first), b'hello')

    def test_a_first_message_for_another_key_or_prologue_is_refused(self):
        service, game, init, _ = self.pair()
        first = init.write(b'')
        with self.assertRaises(noise.Refused):
            noise.Responder(noise.secret_key(), b'p').read(first)
        with self.assertRaises(noise.Refused):
            noise.Responder(service, b'another version').read(first)

    def test_a_changed_answer_is_refused_and_the_real_one_still_taken(self):
        service, game, init, resp = self.pair()
        resp.read(init.write(b'q'))
        answer, r_in, r_out = resp.write(b'welcome')
        for i in range(len(answer)):
            damaged = bytearray(answer)
            damaged[i] ^= 0x80
            with self.assertRaises(noise.Refused, msg=f'byte {i}'):
                init.read(bytes(damaged))
        payload, i_out, i_in = init.read(answer)
        self.assertEqual((payload, i_out, i_in), (b'welcome', r_in, r_out))

    def test_low_order_keys_are_refused(self):
        service, game, _, _ = self.pair()
        low = [bytes(32), b'\1' + bytes(31),
               bytes.fromhex('e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800'),
               bytes.fromhex('5f9c95bca3508c24b1d0b1559c83ef5b04445cc4581c8e86d8224eddd09f1157'),
               bytes.fromhex('ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f')]
        for point in low:
            with self.assertRaises(noise.Refused):
                noise.Initiator(game, point, b'p').write(b'')
            with self.assertRaises(noise.Refused):
                # as the ephemeral key of a first message
                noise.Responder(service, b'p').read(point + bytes(64 + 16))

    def test_the_initiator_cannot_claim_a_key_it_does_not_hold(self):
        """ss ties the first message to the static key inside it: someone who knows a player's
        public key and not the secret cannot make a first message that names it."""
        service, victim = noise.secret_key(), noise.secret_key()
        liar = noise.secret_key()
        init = noise.Initiator(liar, noise.public_bytes(service), b'p')
        st = init.state
        message = noise.public_bytes(init.e)
        st.mix_hash(message)
        st.mix_key(noise.dh(init.e, init.rs))
        message += st.encrypt_and_hash(noise.public_bytes(victim))  # the victim's key in the liar's message
        st.mix_key(noise.dh(liar, init.rs))                          # but only the liar's secret for ss
        message += st.encrypt_and_hash(b'')
        with self.assertRaises(noise.Refused):
            noise.Responder(service, b'p').read(message)

    def test_replay_window_against_a_model(self):
        rng = random.Random(7)
        for _ in range(100):
            w, taken, highest, at = noise.ReplayWindow(), set(), 0, rng.randrange(1000)
            for _ in range(1500):
                r = rng.randrange(100)
                c = (at + rng.randrange(8) if r < 60 else max(0, at - rng.randrange(300)) if r < 85
                     else at + rng.randrange(400) if r < 95 else rng.randrange(at + 1))
                fresh = not taken or c > highest or (highest - c < noise.WINDOW and c not in taken)
                self.assertEqual(w.fresh(c), fresh)
                if fresh:
                    w.take(c)
                    taken.add(c)
                    highest, at = max(highest, c), max(at, c)
                    self.assertFalse(w.fresh(c))
        w = noise.ReplayWindow()
        w.take(0)
        w.take(300)
        self.assertEqual((w.fresh(44), w.fresh(45)), (False, True))
        w.take(2 ** 64 - 1)
        self.assertEqual((w.fresh(300), w.fresh(2 ** 64 - 1), w.fresh(2 ** 64 - 2)), (False, False, True))

    def test_against_a_third_implementation(self):
        """The `noiseprotocol` package, where installed: its initiator with our responder and the
        other way round."""
        try:
            from noise.connection import Keypair, NoiseConnection
        except ImportError:
            self.skipTest('the noiseprotocol package is not installed')
        service, game = noise.secret_key(), noise.secret_key()
        # theirs initiates
        theirs = NoiseConnection.from_name(noise.NAME)
        theirs.set_as_initiator()
        theirs.set_prologue(b'bb')
        theirs.set_keypair_from_private_bytes(Keypair.STATIC, noise.secret_bytes(game))
        theirs.set_keypair_from_public_bytes(Keypair.REMOTE_STATIC, noise.public_bytes(service))
        theirs.start_handshake()
        ours = noise.Responder(service, b'bb')
        self.assertEqual(ours.read(bytes(theirs.write_message(b'from them'))), b'from them')
        self.assertEqual(ours.remote_static, noise.public_bytes(game))
        answer, from_initiator, from_responder = ours.write(b'from us')
        self.assertEqual(bytes(theirs.read_message(answer)), b'from us')
        self.assertTrue(theirs.handshake_finished)
        self.assertEqual(noise.open_(from_initiator, 0, b'', bytes(theirs.encrypt(b'first packet'))), b'first packet')
        self.assertEqual(bytes(theirs.decrypt(noise.seal(from_responder, 0, b'', b'its answer'))), b'its answer')
        # ours initiates
        theirs = NoiseConnection.from_name(noise.NAME)
        theirs.set_as_responder()
        theirs.set_prologue(b'bb')
        theirs.set_keypair_from_private_bytes(Keypair.STATIC, noise.secret_bytes(service))
        theirs.start_handshake()
        ours = noise.Initiator(game, noise.public_bytes(service), b'bb')
        self.assertEqual(bytes(theirs.read_message(ours.write(b'from us'))), b'from us')
        payload, from_initiator, from_responder = ours.read(bytes(theirs.write_message(b'from them')))
        self.assertEqual(payload, b'from them')
        self.assertEqual(bytes(theirs.decrypt(noise.seal(from_initiator, 0, b'', b'a packet'))), b'a packet')
        self.assertEqual(noise.open_(from_responder, 0, b'', bytes(theirs.encrypt(b'back'))), b'back')

    def test_against_the_games_side(self):
        """The runtime's handshake (Monocypher) with this responder (OpenSSL), fifty times with new
        keys: the payloads arrive, both hold the same keys and hash, and a forged answer first
        doesn't stop the real one."""
        if not os.path.exists(GAME_SIDE):
            self.skipTest('build/noise_test is not built (tests/noise_test.cpp)')
        rng = random.Random(11)
        for i in range(50):
            service, game = noise.secret_key(), noise.secret_key()
            prologue = rng.randbytes(rng.randrange(0, 40))
            payload = rng.randbytes(rng.randrange(0, 200))
            p = subprocess.Popen([GAME_SIDE, '--initiate', noise.secret_bytes(game).hex(), noise.public_bytes(service).hex(),
                                  prologue.hex() or '-', payload.hex() or '-'], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
            first = bytes.fromhex(p.stdout.readline().strip())
            resp = noise.Responder(service, prologue)
            self.assertEqual(resp.read(first), payload)
            self.assertEqual(resp.remote_static, noise.public_bytes(game))
            welcome = rng.randbytes(rng.randrange(0, 60))
            answer, from_initiator, from_responder = resp.write(welcome)
            forged = bytearray(answer)
            forged[rng.randrange(len(forged))] ^= 1 << rng.randrange(8)
            p.stdin.write(forged.hex() + '\n')
            p.stdin.flush()
            self.assertEqual(p.stdout.readline().strip(), 'refused')
            p.stdin.write(answer.hex() + '\n')
            p.stdin.flush()
            got = p.stdout.readline().split()
            p.stdin.close()
            p.stdout.close()
            p.wait()
            self.assertEqual(got, [welcome.hex() or '-', from_initiator.hex(), from_responder.hex(), resp.handshake_hash.hex()], f'round {i}')

    def test_the_players_keys_against_the_games_side(self):
        """Two players' keys as the game computes them (Monocypher) and as OpenSSL does: the same,
        crossed, and a datagram the game sealed opens here, once."""
        if not os.path.exists(GAME_SIDE):
            self.skipTest('build/noise_test is not built (tests/noise_test.cpp)')
        rng = random.Random(5)
        for i in range(30):
            a, b = noise.secret_key(), noise.secret_key()
            data, number = rng.randbytes(rng.randrange(0, 300)), rng.randrange(2 ** 64)
            out = subprocess.run([GAME_SIDE, '--pair', noise.secret_bytes(a).hex(), noise.public_bytes(b).hex(), str(number), data.hex() or '-'],
                                 capture_output=True, text=True, check=True).stdout.split()
            send, receive = noise.pair_keys(b, noise.public_bytes(a))
            self.assertEqual(out[:2], [receive.hex(), send.hex()], f'round {i}')
            sealed = bytes.fromhex(out[2])
            self.assertEqual(sealed, noise.seal_datagram(receive, number, data))
            window = noise.ReplayWindow()
            self.assertEqual(noise.open_datagram(receive, window, sealed), data)
            with self.assertRaises(noise.Refused):
                noise.open_datagram(receive, window, sealed)
            with self.assertRaises(noise.Refused):
                noise.open_datagram(send, noise.ReplayWindow(), sealed)
        low = b'\1' + bytes(31)
        self.assertEqual(subprocess.run([GAME_SIDE, '--pair', noise.secret_bytes(a).hex(), low.hex(), '0', '-'], capture_output=True, text=True).stdout.strip(), 'refused')
        with self.assertRaises(noise.Refused):
            noise.pair_keys(a, low)
        with self.assertRaises(noise.Refused):
            noise.pair_keys(a, noise.public_bytes(a))

    def test_the_vendored_monocypher_is_the_released_file(self):
        folder = os.path.join(HERE, '..', 'runtime', 'online', 'monocypher')
        want = {'monocypher.c': 'afe2b098c8569577a84488e0b98d276d1fba6506adea68bb9241a52111734c59',
                'monocypher.h': 'f78bb31255cfb7beba66afd2137f5194c8a025cf40488b6cc1e295234d43f374'}
        for name, digest in want.items():
            with open(os.path.join(folder, name), 'rb') as f:
                self.assertEqual(hashlib.sha256(f.read()).hexdigest(), digest, name)


class MonocypherFileTest(unittest.TestCase):
    """Runs without the cryptography package too."""
    test = NoiseTest.test_the_vendored_monocypher_is_the_released_file


if __name__ == '__main__':
    unittest.main()
