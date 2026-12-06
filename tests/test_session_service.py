#!/usr/bin/env python3
"""tools/session_service.py with made-up clients (no game, no network): a socket that records what
the service sends and a clock the test moves. What the relay must never do is tested here: tell
one player where another is, or pass a packet to or from someone outside the session. And what
the encryption must do: nobody without a game's keys is answered, takes its place, or has a
recorded packet of its accepted a second time.

Needs the `cryptography` package, as the service does."""
import collections
import contextlib
import io
import json
import os
import random
import socket
import struct
import sys
import tempfile
import time
import unittest
import unittest.mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
try:
    import online_noise as noise  # noqa: E402
    import session_service as ss  # noqa: E402
except ImportError:  # no `cryptography`: the tests are skipped, and CI installs it so that they are not
    noise = ss = None
if ss is None:
    raise unittest.SkipTest('the cryptography package is not installed')

GAME = b'BB-TU2'.ljust(16, b'\0')
OTHER_GAME = b'BB-OTHER'.ljust(16, b'\0')
NOT_MEASURED = struct.pack('>HH', ss.RTT_UNKNOWN, ss.RTT_UNKNOWN)
PLAYER_MATCH = [(ss.CONTEXT_GAME_MODE, 0), (ss.CONTEXT_GAME_TYPE, 1), (3, 7)]


class Wire:
    """Stands in for the service's socket: keeps what was sent, by destination."""

    def __init__(self):
        self.sent = []

    def sendto(self, packet, where):
        self.sent.append((where, bytes(packet)))

    def take(self, where):
        mine = [p for w, p in self.sent if w == where]
        self.sent = [(w, p) for w, p in self.sent if w != where]
        return mine


class Player:
    """A client as the runtime is one (runtime/online/client.cpp), reduced to its packets."""

    def __init__(self, test, where, name, game=GAME, revision=7):
        self.test, self.where, self.name, self.game, self.revision = test, where, name, game, revision
        self.key, self.match = noise.secret_key(), noise.secret_key()
        self.xuid = ss.xuid_of(noise.public_bytes(self.key))
        self.seq = 0
        self.vaddr = self.index = None
        self.sent = 0
        self.window = noise.ReplayWindow()

    def send(self, packet):
        self.test.service.handle(packet, self.where)

    def raw(self):
        """What the service sent to this address, as it was on the wire."""
        return self.test.wire.take(self.where)

    def cookie(self, protocol=ss.PROTOCOL):
        self.send(struct.pack('>BH', ss.HELLO, protocol).ljust(ss.HELLO_SIZE, b'\0'))
        return self.raw()

    def init_packet(self, cookie, name=None, protocol=ss.PROTOCOL, service_key=None):
        """A handshake's first message and the state that reads its answer."""
        name = (self.name if name is None else name).encode()
        payload = struct.pack('>H', self.revision) + self.game + noise.public_bytes(self.match) + bytes([len(name)]) + name
        init = noise.Initiator(self.key, service_key or noise.public_bytes(self.test.service.key), ss.PROLOGUE)
        return struct.pack('>BH', ss.INIT, protocol) + cookie + init.write(payload), init

    def hello(self, name=None, confirm=True):
        """The whole way in. Returns the answer's payload, or what came where an answer should have."""
        got = self.cookie()
        if len(got) != 1 or got[0][0] != ss.COOKIE:
            return got
        packet, init = self.init_packet(got[0][1:], name)
        self.send(packet)
        got = self.raw()
        if len(got) != 1 or got[0][0] != ss.ANSWER:
            return got
        payload, self.key_out, self.key_in = init.read(got[0][1:])
        self.test.plain.append(payload)
        if payload[0] == ss.A_WELCOME:
            _, self.index, self.vaddr, xuid, self.limits, self.days = struct.unpack('>BIIQBH', payload)
            self.test.assertEqual(xuid, self.xuid)
            self.sent, self.window = 0, noise.ReplayWindow()
            if confirm:
                self.ping()
        return payload

    def ping(self, ms=None, token=None):
        """A ping and its pong. With `ms`, the pong's token is sent back that much later: a round
        trip of that length. `token` sends back another one than the pong's. Returns the pong's."""
        self.packet(ss.PING)
        got = self.received()
        self.test.assertEqual([(kind, len(body)) for kind, body in got], [(ss.PONG, 4)])
        if ms is not None:
            self.test.now += ms / 1000
            self.packet(ss.ECHO, got[0][1] if token is None else token)
        return got[0][1]

    def seal(self, kind, body=b'', counter=None, index=None):
        if counter is None:
            counter = self.sent
            self.sent += 1
        header = struct.pack('>BIQ', ss.PACKET, self.index if index is None else index, counter)
        return header + noise.seal(self.key_out, counter, header, bytes([kind]) + body)

    def packet(self, kind, body=b''):
        self.send(self.seal(kind, body))

    def received(self):
        """The (kind, body) of each packet the service sent here: each must open with this game's
        key and carry a number not seen before."""
        out = []
        for raw in self.raw():
            self.test.assertEqual(raw[0], ss.PACKET_OUT)
            counter, = struct.unpack_from('>Q', raw, 1)
            self.test.assertTrue(self.window.fresh(counter), 'the service never uses a number twice')
            plain = noise.open_(self.key_in, counter, raw[:ss.HEADER_OUT], raw[ss.HEADER_OUT:])
            self.window.take(counter)
            self.test.plain.append(plain)
            out.append((plain[0], plain[1:]))
        return out

    def request(self, op, body=b'', seq=None):
        """(status, body) of the reply."""
        if seq is None:
            self.seq += 1
            seq = self.seq
        self.packet(ss.REQUEST, struct.pack('>IB', seq, op) + body)
        replies = [b for kind, b in self.received() if kind == ss.REPLY]
        self.test.assertEqual(len(replies), 1, 'one reply to a request')
        got_seq, status = struct.unpack_from('>IB', replies[0])
        self.test.assertEqual(got_seq, seq)
        return status, replies[0][5:]

    def create(self, public=2, private=0, contexts=PLAYER_MATCH, flags=0x42F):
        body = struct.pack('>IBBB', flags, public, private, len(contexts))
        body += b''.join(struct.pack('>II', i, v) for i, v in contexts)
        status, reply = self.request(ss.OP_CREATE, body)
        self.test.assertEqual(status, ss.OK)
        self.test.assertEqual(len(reply), 24)
        return reply[:8]

    def search(self, mode=0, kind=1, limit=14):
        status, reply = self.request(ss.OP_SEARCH, struct.pack('>IIB', mode, kind, limit))
        self.test.assertEqual(status, ss.OK)
        return parse_results(reply[1:], reply[0])

    def data(self, to, payload):
        self.packet(ss.DATA, struct.pack('>I', to) + payload)

    def rtt(self):
        """The round trips the service has measured to this game."""
        return self.test.service.by_index[self.index].rtt


def qos_payload(users=1, groups=(), contexts=6, property_types=()):
    """A QoS payload in the game's format (runtime/online/qos_payload.h): by default what a game
    publishes, one user and six contexts in 63 bytes."""
    fields = [(users, 3)] + [(0x0009000012345678 + i, 64) for i in range(users)] + [(len(groups), 3)]
    for n in groups:
        fields += [(n, 3)] + [(0x0009000087654321 + i, 64) for i in range(n)]
    fields += [(0x42F, 32), (0, 1), (2, 3), (contexts, 5)]
    for i in range(contexts):
        fields += [(i + 1, 32), (i * 3, 32)]
    fields += [(len(property_types), 5)]
    for i, t in enumerate(property_types):
        fields += [(t << 28 | 0x1000 + i, 32), (7, 32)]
    value, bits = 0, 0
    for v, n in fields:
        value, bits = value << n | v, bits + n
    pad = -bits % 8
    return (value << pad).to_bytes((bits + pad) // 8, 'big')


def parse_results(raw, count):
    out = []
    for _ in range(count):
        sid, key = raw[:8], raw[8:24]
        host, xuid, op, oq, fp, fq, flags, n = struct.unpack_from('>IQBBBBIB', raw, 24)
        contexts = [struct.unpack_from('>II', raw, 45 + i * 8) for i in range(n)]
        raw = raw[45 + n * 8:]
        name, raw = raw[1:1 + raw[0]].decode(), raw[1 + raw[0]:]
        out.append({'id': sid, 'key': key, 'host': host, 'xuid': xuid, 'open': (op, oq), 'filled': (fp, fq),
                    'flags': flags, 'contexts': contexts, 'name': name})
    assert raw == b'', 'nothing after the last result'
    return out


class ServiceTest(unittest.TestCase):
    def setUp(self):
        self.now = 1000.0
        self.wire = Wire()
        self.service = ss.Service(self.wire, noise.secret_key(), clock=lambda: self.now)
        self.service.log = lambda text: None
        self.count = 0
        self.plain = []  # everything the service sent to anyone, decrypted

    def player(self, name, game=GAME, hello=True, revision=7):
        self.count += 1
        p = Player(self, (f'203.0.113.{self.count}', 40000 + self.count), name, game, revision)
        if hello:
            p.hello()
            self.assertIsNotNone(p.vaddr)
        return p

    def pair(self):
        """A host and a second player in its session."""
        host, guest = self.player('Hosty'), self.player('Guesty')
        sid = host.create()
        self.assertEqual(guest.request(ss.OP_JOIN, sid)[0], ss.OK)
        return host, guest, sid

    # ---- the way in ----
    def test_a_handshake_gives_a_virtual_address(self):
        a, b = self.player('A'), self.player('B')
        for p in (a, b):
            self.assertEqual(p.vaddr >> 24, 10)
            self.assertNotEqual(p.vaddr & 0xFFFFFF, 0)
        self.assertNotEqual(a.vaddr, b.vaddr)
        self.assertNotEqual(a.index, b.index)
        self.assertEqual(len(self.service.by_index), 2)
        self.assertEqual(self.service.by_static[noise.public_bytes(a.key)].xuid, a.xuid)

    def test_another_protocol_is_refused_and_told_ours(self):
        p = self.player('Old', hello=False)
        self.assertEqual(p.cookie(protocol=ss.PROTOCOL + 1), [struct.pack('>BBH', ss.REFUSED, ss.R_PROTOCOL, ss.PROTOCOL)])
        self.assertEqual(p.cookie(protocol=1), [struct.pack('>BBH', ss.REFUSED, ss.R_PROTOCOL, ss.PROTOCOL)])
        self.assertEqual((len(self.service.by_index), len(self.service.pending)), (0, 0))

    def test_no_answer_is_larger_than_what_asked_for_it(self):
        """Before a game has proved its address, the service is not something to aim at a third
        party: a hello shorter than the cookie's packet is not answered at all."""
        p = self.player('P', hello=False)
        p.send(struct.pack('>BH', ss.HELLO, ss.PROTOCOL))
        p.send(struct.pack('>BH', ss.HELLO, ss.PROTOCOL).ljust(ss.HELLO_SIZE - 1, b'\0'))
        self.assertEqual(p.raw(), [])
        cookie = p.cookie()
        self.assertLessEqual(len(cookie[0]), ss.HELLO_SIZE)
        packet, _ = p.init_packet(cookie[0][1:])
        p.send(packet)
        self.assertLess(len(p.raw()[0]), len(packet))

    def test_a_handshake_needs_the_cookie_of_its_own_address(self):
        p, other = self.player('P', hello=False), self.player('Other', hello=False)
        cookie = p.cookie()[0][1:]
        for wrong in (bytes(16), other.cookie()[0][1:], cookie[:-1] + bytes([cookie[-1] ^ 1])):
            p.send(p.init_packet(wrong)[0])
        self.assertEqual((p.raw(), len(self.service.pending)), ([], 0))
        # The cookie of an address is good for a while, then not: a recorded handshake can't be sent again later
        self.now += ss.COOKIE_EVERY + 1
        other.cookie()  # the keys move on when someone asks
        p.send(p.init_packet(cookie)[0])
        self.assertEqual(len(p.raw()), 1, 'the key before the current one still counts')
        self.now += ss.COOKIE_EVERY + 1
        other.cookie()
        p.send(p.init_packet(cookie)[0])
        self.assertEqual(p.raw(), [])

    def test_a_handshake_for_another_key_or_a_damaged_one_gets_no_answer(self):
        p = self.player('P', hello=False)
        cookie = p.cookie()[0][1:]
        p.send(p.init_packet(cookie, service_key=noise.public_bytes(noise.secret_key()))[0])
        packet, _ = p.init_packet(cookie)
        for i in (19, 60, 100, len(packet) - 1):
            damaged = bytearray(packet)
            damaged[i] ^= 1
            p.send(bytes(damaged))
        p.send(packet[:150])
        self.assertEqual((p.raw(), len(self.service.pending)), ([], 0))

    def test_a_game_is_not_a_client_until_its_first_packet(self):
        """An answered handshake proves nothing about who asked: a recorded first message can be
        sent again by anyone at that address. Only a packet under the new keys does."""
        p = self.player('P', hello=False)
        self.assertEqual(p.hello(confirm=False)[0], ss.A_WELCOME)
        self.assertEqual((len(self.service.by_index), len(self.service.pending)), (0, 1))
        self.now += ss.PENDING_TIMEOUT + 1
        self.service.expire()
        self.assertEqual(len(self.service.pending), 0)
        p.packet(ss.PING)
        self.assertEqual((p.raw(), len(self.service.by_index)), ([], 0), 'the handshake was forgotten: its packets open nothing')
        p.hello()
        self.assertEqual(len(self.service.by_index), 1)

    def test_names_are_short_printable_ascii(self):
        for name in ('', 'x' * 16, 'bad\nname', 'café'):
            p = self.player('x', hello=False)
            self.assertEqual(p.hello(name=name), bytes([ss.A_NAME]), name)
        self.assertEqual((len(self.service.by_index), len(self.service.pending)), (0, 0))

    def test_an_old_release_is_told_to_update(self):
        self.service.min_revision = 300
        for revision in (0, 7, 299):
            self.assertEqual(self.player('Old', hello=False, revision=revision).hello(), struct.pack('>BH', ss.A_UPDATE, 300), revision)
        for revision in (300, 301, 0xFFFF):
            self.assertEqual(self.player('New', hello=False, revision=revision).hello()[0], ss.A_WELCOME, revision)

    def test_a_stranger_gets_no_answer(self):
        known = self.player('Known')
        stranger = self.player('Nobody', hello=False)
        stranger.index, stranger.key_out = known.index, bytes(32)  # it knows a client's index, not its key
        for packet in (stranger.seal(ss.PING), stranger.seal(ss.REQUEST, struct.pack('>IB', 1, ss.OP_SEARCH) + bytes(9)),
                       stranger.seal(ss.DATA, struct.pack('>I', known.vaddr) + b'x'), stranger.seal(ss.BYE),
                       stranger.seal(ss.PING, index=1), bytes([ss.PACKET]) + bytes(12), bytes([ss.PACKET]),
                       # the first version's packets
                       struct.pack('>BIB', 2, 1, ss.OP_SEARCH) + bytes(9), bytes([4]), struct.pack('>BI', 3, 0x0A000001) + b'x',
                       b'', bytes(2000), bytes([0x77]), bytes([ss.INIT]), bytes([ss.HELLO])):
            stranger.send(packet)
        self.assertEqual(self.wire.sent, [])
        self.assertIn(known.index, self.service.by_index, 'and the client it named is still there')

    def test_a_recorded_packet_is_not_taken_twice(self):
        host, guest, sid = self.pair()
        recorded = guest.seal(ss.DATA, struct.pack('>I', host.vaddr) + b'snap')
        guest.send(recorded)
        self.assertEqual(len(host.received()), 1)
        for _ in range(3):
            guest.send(recorded)
            self.service.handle(recorded, ('198.51.100.66', 6666))  # nor from somewhere else
        self.assertEqual(host.raw(), [])
        self.assertEqual(self.service.by_index[guest.index].where, guest.where, 'a recorded packet moves nobody')
        # Out of order is fine, once each
        late = [guest.seal(ss.DATA, struct.pack('>I', host.vaddr) + bytes([i])) for i in range(5)]
        for i in (4, 2, 0, 3, 1, 2, 4):
            guest.send(late[i])
        self.assertEqual([body[4:] for _, body in host.received()], [bytes([i]) for i in (4, 2, 0, 3, 1)])

    def test_a_packet_is_tied_to_its_header(self):
        """The index and the number are outside the encryption but under its tag."""
        a, b = self.player('A'), self.player('B')
        packet = bytearray(a.seal(ss.PING))
        for i in (0, 4, 12):
            changed = bytearray(packet)
            changed[i] ^= 1
            a.send(bytes(changed))
        self.assertEqual(self.wire.sent, [])
        a.send(bytes(packet))
        self.assertEqual([kind for kind, _ in a.received()], [ss.PONG])

    def test_a_game_that_moves_is_followed(self):
        """A router gave the game another port: its next packet says where it is now, because only
        the game could have made it."""
        host, guest, sid = self.pair()
        old = guest.where
        guest.where = ('203.0.113.200', 5555)
        guest.ping()
        host.data(guest.vaddr, b'still there?')
        self.assertEqual(guest.received(), [(ss.DATA_IN, struct.pack('>I', host.vaddr) + b'still there?')])
        self.assertEqual(self.wire.take(old), [])
        self.assertNotIn(old, self.service.by_where)

    def test_the_same_installation_again_replaces_the_old_connection(self):
        host, guest, sid = self.pair()
        old_vaddr, old_index = host.vaddr, host.index
        again = Player(self, ('203.0.113.99', 4000), 'Hosty')
        again.key, again.xuid = host.key, host.xuid
        again.hello()
        self.assertNotIn(old_index, self.service.by_index)
        self.assertNotIn(old_vaddr, self.service.by_vaddr)
        self.assertNotIn(sid, self.service.sessions, 'the old connection hosted it')
        self.assertEqual(len(self.service.by_index), 2)
        # A handshake someone recorded and sends again does not do that: it is never confirmed
        cookie = host.cookie()[0][1:]
        packet, _ = host.init_packet(cookie)
        host.send(packet)
        host.send(packet)
        self.assertEqual(len(host.raw()), 2)
        self.assertIn(again.index, self.service.by_index)

    def test_a_handshake_flood_from_one_address_is_limited(self):
        made = 0
        for port in range(300):
            p = Player(self, ('198.51.100.9', port), 'x')
            got = p.hello(confirm=False)
            made += isinstance(got, bytes)
        self.assertLessEqual(made, ss.HELLO_RATE * 2)
        self.assertLessEqual(len(self.service.pending), ss.HELLO_RATE * 2)

    def test_hellos_cost_the_service_no_memory(self):
        for i in range(5000):
            self.service.handle(struct.pack('>BH', ss.HELLO, ss.PROTOCOL).ljust(ss.HELLO_SIZE, b'\0'), (f'198.{i % 250}.{i // 250}.7', 1000 + i))
        self.assertEqual((len(self.service.pending), len(self.service.hellos), len(self.service.by_index)), (0, 0, 0))

    def test_the_table_has_a_limit(self):
        for i in range(ss.MAX_CLIENTS):
            self.now += 0.02  # 50 a second: under the rate for everyone together
            Player(self, (f'198.51.{i // 250}.{i % 250 + 1}', 4000), 'x').hello()
        self.assertEqual(len(self.service.by_index), ss.MAX_CLIENTS)
        self.assertEqual(Player(self, ('192.0.2.1', 4000), 'late').hello(), bytes([ss.A_FULL]))

    def test_one_address_can_not_fill_the_service(self):
        lan = '198.51.100.9'
        games = []
        for i in range(ss.MAX_PER_ADDRESS):
            self.now += 1
            games.append(Player(self, (lan, 4000 + i), f'Lan{i}'))
            games[-1].hello()
            self.assertIsNotNone(games[-1].vaddr)
        self.now += 1
        self.assertEqual(Player(self, (lan, 5000), 'Late').hello(), bytes([ss.A_ADDRESS]))
        self.assertEqual(self.service.stats['refused'], 1)
        self.assertIsNotNone(self.player('Elsewhere').vaddr, 'another address is not kept out')
        self.now += 1
        again = Player(self, (lan, 5001), 'Lan0')  # the same installation, started again: no new game
        again.key, again.xuid = games[0].key, games[0].xuid
        again.hello()
        self.assertIsNotNone(again.vaddr)
        self.assertEqual(sum(c.where[0] == lan for c in self.service.by_index.values()), ss.MAX_PER_ADDRESS)
        games[1].packet(ss.BYE)
        self.now += 1
        late = Player(self, (lan, 5002), 'Late')
        late.hello()
        self.assertIsNotNone(late.vaddr, 'one left, so one more gets in')

    def test_unfinished_handshakes_of_one_address_have_a_limit(self):
        lan = '198.51.100.9'
        for i in range(ss.MAX_PENDING_PER_ADDRESS):
            self.assertEqual(Player(self, (lan, 4000 + i), 'x').hello(confirm=False)[0], ss.A_WELCOME)
        self.assertEqual(Player(self, (lan, 4100), 'x').hello(confirm=False), [], 'no answer, and no work done for it')
        self.assertEqual((len(self.service.pending), self.service.stats['ignored']), (ss.MAX_PENDING_PER_ADDRESS, 1))
        self.assertEqual(Player(self, ('198.51.100.10', 4000), 'x').hello(confirm=False)[0], ss.A_WELCOME, 'another address')
        self.now += ss.PENDING_TIMEOUT + 1
        self.service.expire()
        self.assertEqual(Player(self, (lan, 4200), 'x').hello(confirm=False)[0], ss.A_WELCOME)

    def test_handshakes_from_everyone_together_have_a_rate_and_a_match_goes_on(self):
        host, guest, sid = self.pair()
        self.now += 10
        crowd = [Player(self, (f'198.51.{i // 250}.{i % 250 + 1}', 4000), 'x') for i in range(ss.HANDSHAKE_BURST + 80)]
        for p in crowd[:ss.HANDSHAKE_BURST + 50]:
            p.hello()
        self.assertEqual(sum(p.vaddr is not None for p in crowd), ss.HANDSHAKE_BURST)
        self.assertEqual(self.service.stats['ignored'], 50)
        host.data(guest.vaddr, b'still playing')
        self.assertEqual(guest.received(), [(ss.DATA_IN, struct.pack('>I', host.vaddr) + b'still playing')])
        self.now += 0.25
        for p in crowd[ss.HANDSHAKE_BURST + 50:]:
            p.hello()
        self.assertEqual(sum(p.vaddr is not None for p in crowd), ss.HANDSHAKE_BURST + ss.HANDSHAKE_RATE // 4)

    def test_the_log_gets_a_line_of_numbers_a_minute_and_no_names_in_it(self):
        lines = []
        self.service.log = lines.append
        host, guest, sid = self.pair()
        host.data(guest.vaddr, b'x')
        self.service.handle(bytes([ss.PACKET]) + bytes(40), ('192.0.2.77', 1))
        self.service.report()
        self.assertEqual([t for t in lines if 'last minute' in t], [], 'not before a minute is over')
        self.now += ss.REPORT_EVERY
        self.service.report()
        numbers = [t for t in lines if 'last minute' in t]
        self.assertEqual(numbers, ['2 online, 1 sessions (0 playing); in the last minute: 2 hellos, 2 welcomed, 0 refused, '
                                   '0 handshakes ignored; 1 packets relayed, 0 dropped, 1 strange, 0 requests over the rate, 0 reports'])
        self.assertFalse(any(word in numbers[0] for word in ('Hosty', 'Guesty', '203.0.113', '10.')))
        self.now += ss.REPORT_EVERY
        self.service.report()
        self.assertEqual(len([t for t in lines if 'last minute' in t]), 2, 'a quiet minute with games connected')
        host.packet(ss.BYE)
        guest.packet(ss.BYE)
        self.now += ss.REPORT_EVERY
        self.service.report()
        self.assertEqual(len([t for t in lines if 'last minute' in t]), 2, 'nothing to count and nobody there: no line')

    # ---- whatever a packet holds ----
    def check_tables(self):
        """What must hold whatever was sent."""
        sv = self.service
        self.assertLessEqual(len(sv.by_index), sv.max_games)
        self.assertLessEqual(len(sv.pending), ss.MAX_PENDING)
        self.assertEqual(len(sv.by_index), len(sv.by_static))
        self.assertEqual(len(sv.by_index), len(sv.by_vaddr))
        for c in sv.by_index.values():
            if c.session:
                self.assertIs(sv.sessions.get(c.session.sid), c.session)
                self.assertIs(c.session.members.get(c.vaddr), c)
        for s in sv.sessions.values():
            self.assertIs(sv.by_index.get(s.host.index), s.host, 'a session has a host who is connected')
            self.assertIs(s.host.session, s)
            self.assertLessEqual(len(s.qos), ss.MAX_QOS)
            self.assertTrue(not s.qos or ss.qos_payload_ok(s.qos), 'the service keeps only a payload in the game\'s format')
            self.assertLessEqual(len(s.contexts), ss.MAX_CONTEXTS)
            for m in s.members.values():
                self.assertIs(m.session, s)
        self.assertEqual({s.code for s in sv.sessions.values() if s.code}, set(sv.codes))
        for c in sv.by_index.values():
            self.assertLessEqual(len(c.last_reply), 5 + ss.MAX_REPLY)

    def test_nothing_a_stranger_sends_makes_the_service_fail_or_keep_anything(self):
        rng = random.Random(20261202)
        host, guest, sid = self.pair()
        sizes = [0, 1, 2, 3, 12, 13, 29, 30, 31, 32, 50, 145, 146, 147, 165, 166, 167, 300, 1399, 1400, 1401, 2047]
        for i in range(4000):
            first = rng.choice([ss.HELLO, ss.INIT, ss.PACKET, rng.randrange(256)])
            body = bytearray(rng.randbytes(rng.choice(sizes)))
            if rng.random() < 0.5 and len(body) >= 2:
                body[0:2] = struct.pack('>H', ss.PROTOCOL)  # past the first check
            if first == ss.PACKET and rng.random() < 0.5 and len(body) >= 4:
                body[0:4] = struct.pack('>I', rng.choice([host.index, guest.index]))  # a real game's index, and no key
            self.service.handle(bytes([first]) + bytes(body), (f'192.0.{i % 200}.{rng.randrange(1, 250)}', rng.randrange(1, 65536)))
        self.assertEqual((len(self.service.by_index), len(self.service.pending), len(self.service.hellos)), (2, 0, 2))
        self.check_tables()
        host.data(guest.vaddr, b'still playing')
        self.assertEqual(guest.received(), [(ss.DATA_IN, struct.pack('>I', host.vaddr) + b'still playing')])

    def test_nothing_in_a_handshake_makes_the_service_fail(self):
        """The cookie is real and so is the encryption; what is inside is whatever."""
        rng = random.Random(20261203)
        key = noise.public_bytes(self.service.key)
        answers = set()
        for i in range(600):
            self.now += 0.05
            p = Player(self, (f'198.51.{i // 250}.{i % 250 + 1}', 4000), 'x')
            cookie = p.cookie()[0][1:]
            payload = bytearray(rng.randbytes(rng.choice([0, 1, 49, 50, 51, 52, 60, 66, 67, 200, 1200])))
            if len(payload) > 50 and rng.random() < 0.7:
                payload[50] = rng.choice([0, 1, len(payload) - 51, 15, 16, 255]) & 0xFF  # the name's length, right or not
            if len(payload) > 51 and rng.random() < 0.5:
                payload[51:] = bytes(rng.choice(b'abcXYZ 019_-') for _ in payload[51:])
            message = noise.Initiator(p.key, key, ss.PROLOGUE).write(bytes(payload))
            if rng.random() < 0.2:
                message = message[:rng.randrange(len(message) + 1)]
            p.send(struct.pack('>BH', ss.INIT, ss.PROTOCOL) + cookie + message)
            answers.update(raw[0] for raw in p.raw())
        self.assertEqual(answers, {ss.ANSWER})
        self.assertGreater(self.service.stats['welcomed'], 0)
        self.assertGreater(self.service.stats['refused'], 0)
        self.assertEqual(len(self.service.by_index), 0)
        self.check_tables()

    def test_nothing_a_connected_game_sends_makes_the_service_fail(self):
        """A game with a real connection and anything at all in its packets: every kind, every
        request, every length. The service answers or doesn't, and its tables stay whole."""
        rng = random.Random(20261204)
        players, sids = [], []
        codes = [b'ZZZZZZ']
        made = 0
        for round_ in range(40):
            self.now += 5
            for p in players:  # some left by what they sent; whoever is still there says goodbye
                p.packet(ss.BYE)
            players = [self.player(f'Fuzz{round_}x{i}') for i in range(3)]
            sids = [players[0].create(), bytes(8)]
            for i in range(150):
                self.now += 0.02  # three games at 50 a second together: under each one's rates
                p = rng.choice(players)
                kind = rng.choice([ss.REQUEST] * 8 + [ss.DATA, ss.DATA, ss.PING, ss.ECHO, rng.randrange(256)])
                size = rng.choice([0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 12, 15, 16, 40, 300, 1290, 1300, 1301, 1350])
                body = bytearray(rng.randbytes(size))
                if kind == ss.REQUEST:
                    p.seq += 1
                    op = rng.choice(list(range(0, 14)) + [255])
                    inner = bytearray(rng.randbytes(rng.choice([0, 1, 7, 8, 9, 10, 11, 14, 15, 30, 600, 1280])))
                    lead = rng.random()
                    if op == ss.OP_CREATE and lead < 0.6:
                        # Nearly a real one: the slots and the number of contexts right or just not
                        n = rng.choice([0, 1, 7, ss.MAX_CONTEXTS, ss.MAX_CONTEXTS + 1])
                        inner = bytearray(struct.pack('>IBBB', rng.getrandbits(32), rng.randrange(0, 10), rng.randrange(0, 10), n)
                                          + rng.randbytes(max(n * 8 - rng.choice([0, 0, 0, 1]), 0)))
                    elif lead < 0.5 and len(inner) >= 8:
                        inner[0:8] = rng.choice(sids)  # a session that is there
                    elif lead < 0.6 and len(inner) >= 6:
                        inner[0:6] = rng.choice(codes)
                    elif lead < 0.7 and len(inner) >= 4:
                        inner[0:4] = struct.pack('>I', rng.choice(players).vaddr or 0)
                    body = struct.pack('>IB', p.seq if rng.random() < 0.9 else p.seq - 1, op) + bytes(inner)
                elif kind == ss.DATA and len(body) >= 4 and rng.random() < 0.7:
                    body[0:4] = struct.pack('>I', rng.choice(players).vaddr)
                p.packet(kind, bytes(body))
                for got_kind, got in p.received():
                    if got_kind == ss.REPLY and len(got) == 5 + 24 and got[4] == ss.OK:
                        sids.append(got[5:13])  # a session it made
                        made += 1
                    if got_kind == ss.REPLY and len(got) == 5 + ss.CODE_LENGTH and got[4] == ss.OK:
                        codes.append(got[5:])
                for other in players:
                    other.raw()  # what was relayed to the others
            self.check_tables()
        self.assertGreater(self.service.stats['relayed'], 0)
        self.assertGreater(made, 50, 'requests that make sessions were among them')
        self.assertGreater(len(codes), 5, 'and requests that give a session a code')

    # ---- sessions ----
    def test_quick_match_finds_the_session_and_its_contexts(self):
        host, guest = self.player('Hosty'), self.player('Guesty')
        self.assertEqual(guest.search(), [])
        sid = host.create()
        found = guest.search()
        self.assertEqual(len(found), 1)
        r = found[0]
        self.assertEqual((r['id'], r['host'], r['xuid']), (sid, host.vaddr, host.xuid))
        self.assertEqual((r['open'], r['filled']), ((1, 0), (1, 0)))
        self.assertEqual(r['contexts'], PLAYER_MATCH)
        self.assertEqual(host.search(), [], 'a host does not find its own session')

    def test_a_search_reply_fits_one_datagram(self):
        contexts = PLAYER_MATCH + [(i, i) for i in range(ss.MAX_CONTEXTS - len(PLAYER_MATCH))]
        for i in range(ss.MAX_RESULTS + 2):
            self.player(f'H{i}').create(contexts=contexts)
        looker = self.player('Looker')
        found = looker.search()
        self.assertTrue(0 < len(found) < ss.MAX_RESULTS)
        self.assertLessEqual(max(map(len, self.plain)), 1 + 5 + ss.MAX_REPLY)
        self.assertEqual([r['id'] for r in looker.search()], [r['id'] for r in found], 'the oldest that fit, each time')

    def test_search_matches_mode_type_and_game(self):
        host = self.player('Hosty')
        host.create()
        guest = self.player('Guesty')
        self.assertEqual(guest.search(mode=1), [])
        self.assertEqual(guest.search(kind=0), [])
        other = self.player('Other', game=OTHER_GAME)
        self.assertEqual(other.search(), [], 'another executable')
        self.assertEqual(len(guest.search()), 1)

    def test_a_result_names_its_host(self):
        self.player('Hosty').create()
        self.player('A name of 15 ch').create()
        found = self.player('Guesty').search()
        self.assertEqual([r['name'] for r in found], ['Hosty', 'A name of 15 ch'])

    # ---- the "who's hosting" list ----
    def test_the_list_has_open_public_matches_and_nothing_that_finds_a_player(self):
        host = self.player('Hosty')
        sid = host.create()
        code = host.request(ss.OP_CODE, sid)[1].decode()
        self.now += 125
        ranked, private = self.player('Ranky'), self.player('Shy')
        ranked.create(contexts=[(ss.CONTEXT_GAME_MODE, 0), (ss.CONTEXT_GAME_TYPE, 0)])
        secret = private.create(public=0, private=2)
        secret_code = private.request(ss.OP_CODE, secret)[1].decode()
        listed = self.service.listing(1765000000.9)
        self.assertEqual(listed, {
            'updated': 1765000000, 'protocol': ss.PROTOCOL, 'matchmaking': True, 'online': 3, 'playing': 0,
            'matches': [
                {'host': 'Hosty', 'ranked': False, 'players': 1, 'slots': 2, 'minutes': 2, 'code': code},
                {'host': 'Ranky', 'ranked': True, 'players': 1, 'slots': 2, 'minutes': 0, 'code': ''},
            ]})
        text = json.dumps(listed)
        self.assertNotIn(secret_code, text)
        for p in (host, ranked, private):
            for found in (p.where[0], f'{p.xuid:016x}', f'{p.xuid}', f'{p.vaddr}', '10.', noise.public_bytes(p.key).hex(),
                          noise.public_bytes(p.match).hex(), p.game.hex()):
                self.assertNotIn(found, text.lower())
        for s in self.service.sessions.values():
            self.assertNotIn(s.sid.hex(), text.lower())
            self.assertNotIn(s.key.hex(), text.lower())

    def test_a_full_or_started_match_leaves_the_list(self):
        host, guest, sid = self.pair()
        wide = self.player('Wide')
        wide_sid = wide.create(public=4)
        self.assertEqual([m['host'] for m in self.service.listing(0)['matches']], ['Wide'], 'the full one is not listed')
        self.assertEqual(guest.request(ss.OP_LEAVE, sid)[0], ss.OK)
        self.assertEqual([m['host'] for m in self.service.listing(0)['matches']], ['Hosty', 'Wide'])
        wide.request(ss.OP_STATE, wide_sid + b'\1')
        listed = self.service.listing(0)
        self.assertEqual(([m['host'] for m in listed['matches']], listed['playing']), (['Hosty'], 1))
        self.now += ss.CLIENT_TIMEOUT + 1
        self.service.expire()
        self.assertEqual(self.service.listing(0)['matches'], [], 'a host that went silent is not listed')

    def test_the_list_is_no_longer_than_its_limit(self):
        for i in range(ss.MAX_LISTED + 3):
            self.player(f'Host{i}').create()
        listed = self.service.listing(0)
        self.assertEqual(len(listed['matches']), ss.MAX_LISTED)
        self.assertEqual(listed['matches'][0]['host'], 'Host0', 'the oldest first')

    def test_the_list_file_is_written_whole_and_not_more_often_than_it_should_be(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, 'hosting.json')
            self.service.list_file = path
            self.service.publish(wall=50)
            with open(path, encoding='ascii') as f:
                self.assertEqual(json.load(f)['matches'], [])
            self.player('Hosty').create()
            self.now += ss.LIST_EVERY - 1
            self.service.publish(wall=51)
            with open(path, encoding='ascii') as f:
                self.assertEqual(json.load(f)['updated'], 50, 'not yet')
            self.now += 1
            self.service.publish(wall=52)
            with open(path, encoding='ascii') as f:
                listed = json.load(f)
            self.assertEqual((listed['updated'], [m['host'] for m in listed['matches']]), (52, ['Hosty']))
            self.assertEqual(os.listdir(folder), ['hosting.json'], 'no part of a list is left lying about')

    def test_without_matchmaking_nobody_is_found_or_listed_and_codes_still_work(self):
        self.service.matchmaking = False
        host = self.player('Hosty')
        sid = host.create()
        code = host.request(ss.OP_CODE, sid)[1]
        friend = self.player('Friend')
        self.assertEqual(friend.search(), [])
        listed = self.service.listing(0)
        self.assertEqual((listed['matchmaking'], listed['matches']), (False, []))
        status, reply = friend.request(ss.OP_RESOLVE, code)
        self.assertEqual((status, parse_results(reply, 1)[0]['id']), (ss.OK, sid))
        self.assertEqual(friend.request(ss.OP_JOIN, sid)[0], ss.OK)
        self.assertEqual(friend.request(ss.OP_LEAVE, sid)[0], ss.OK)
        third = self.player('Third')
        self.assertEqual(third.search(), [], 'an open match, and still not found')
        self.service.matchmaking = True
        self.assertEqual(len(third.search()), 1)

    def test_join_then_full_then_gone_from_search(self):
        host, guest, sid = self.pair()
        third = self.player('Third')
        self.assertEqual(third.search(), [], 'no open slot')
        self.assertEqual(third.request(ss.OP_JOIN, sid)[0], ss.E_FULL)
        self.assertEqual(guest.request(ss.OP_JOIN, sid)[0], ss.OK, 'joining twice is the same join')
        self.assertEqual(len(self.service.sessions[sid].members), 2)

    def test_another_executable_cannot_join_or_look(self):
        host = self.player('Hosty')
        sid = host.create()
        other = self.player('Other', game=OTHER_GAME)
        for op in (ss.OP_JOIN, ss.OP_SEARCH_ID, ss.OP_QOS_GET):
            self.assertEqual(other.request(op, sid)[0], ss.E_NO_SESSION)

    def test_games_of_another_revision_do_not_meet(self):
        """Revision 2 changed how two games play (sessions step at 60): a game of another
        revision finds none of the host's sessions, can't join or look one up, and resolving a
        code tells it the host's revision."""
        host = self.player('Hosty')
        sid = host.create(public=2)
        code = host.request(ss.OP_CODE, sid)[1]
        older = self.player('Older', revision=6)
        self.assertEqual(older.search(), [])
        for op in (ss.OP_JOIN, ss.OP_SEARCH_ID, ss.OP_QOS_GET):
            self.assertEqual(older.request(op, sid)[0], ss.E_NO_SESSION)
        self.assertEqual(older.request(ss.OP_RESOLVE, code), (ss.E_OTHER_GAME, GAME + struct.pack('>H', 7)))
        same = self.player('Same')
        self.assertEqual([r['id'] for r in same.search()], [sid])

    def test_a_started_session_is_not_found(self):
        host = self.player('Hosty')
        sid = host.create(public=4)
        guest = self.player('Guesty')
        self.assertEqual(guest.request(ss.OP_JOIN, sid)[0], ss.OK)
        self.assertEqual(guest.request(ss.OP_STATE, sid + b'\1')[0], ss.OK)
        self.assertFalse(self.service.sessions[sid].started, 'only the host starts it')
        self.assertEqual(host.request(ss.OP_STATE, sid + b'\1')[0], ss.OK)
        self.assertEqual(self.player('Late').search(), [])
        host.request(ss.OP_STATE, sid + b'\0')
        self.assertEqual(len(self.player('Later').search()), 1)

    def test_qos_payload_is_the_hosts_to_set_and_anyones_to_read(self):
        host, guest, sid = self.pair()
        payload = qos_payload()
        self.assertEqual(guest.request(ss.OP_QOS_SET, sid + struct.pack('>H', 63) + payload)[0], ss.E_NOT_HOST)
        self.assertEqual(host.request(ss.OP_QOS_SET, sid + struct.pack('>H', 63) + payload)[0], ss.OK)
        self.assertEqual(self.player('Looker').request(ss.OP_QOS_GET, sid),
                         (ss.OK, struct.pack('>H', 63) + payload + NOT_MEASURED))
        big = bytes(ss.MAX_QOS + 1)
        self.assertEqual(host.request(ss.OP_QOS_SET, sid + struct.pack('>H', len(big)) + big)[0], ss.E_BAD_REQUEST)
        self.assertEqual(host.request(ss.OP_QOS_SET, sid + struct.pack('>H', 80) + bytes(10))[0], ss.E_BAD_REQUEST)

    def test_qos_payload_only_in_the_games_format(self):
        """The service keeps only a payload the game reads safely (#214): the same check as the
        runtime's, tests/qos_payload_test.cpp."""
        host, guest, sid = self.pair()

        def qos_set(payload):
            self.now += 1  # more requests than one game's burst
            return host.request(ss.OP_QOS_SET, sid + struct.pack('>H', len(payload)) + payload)[0]

        game = qos_payload()
        self.assertEqual(len(game), 63)
        self.assertEqual(len(qos_payload(contexts=7)), 71)
        for good in (game, qos_payload(contexts=7), qos_payload(users=0), qos_payload(users=4),
                     qos_payload(users=2, groups=(2,)), qos_payload(users=0, groups=(1, 1, 1, 1)),
                     qos_payload(contexts=0), qos_payload(contexts=31), qos_payload(property_types=(1, 5)),
                     qos_payload(property_types=(1,) * 31), game[:-1] + bytes([game[-1] | 0x0F])):
            self.assertTrue(ss.qos_payload_ok(good))
            self.assertEqual(qos_set(good), ss.OK)
        kept = qos_payload(contexts=7)
        self.assertEqual(qos_set(kept), ss.OK)
        bad = [qos_payload(users=5), qos_payload(users=4, groups=(1,)), qos_payload(users=0, groups=(1,) * 5),
               qos_payload(users=7, groups=(7,) * 7), game + b'\0', b'\0', b'']
        bad += [qos_payload(property_types=(1, t)) for t in (0, 2, 3, 4, 6, 7, 8, 15)]
        bad += [game[:n] for n in range(1, len(game))]
        for payload in bad:
            self.assertFalse(ss.qos_payload_ok(payload), payload.hex())
            self.assertEqual(qos_set(payload), ss.E_BAD_REQUEST, payload.hex())
        self.assertEqual(self.service.sessions[sid].qos, kept, 'a refused payload leaves the one before it')

    # ---- the round trip ----
    def round_trip(self, asker, sid):
        status, reply = asker.request(ss.OP_QOS_GET, sid)
        self.assertEqual(status, ss.OK)
        n, = struct.unpack_from('>H', reply)
        self.assertEqual(len(reply), 2 + n + 4)
        return struct.unpack_from('>HH', reply, 2 + n)

    def test_a_lookup_gets_the_round_trip_between_the_two_games(self):
        host = self.player('Hosty')
        sid = host.create()
        looker = self.player('Looker')
        self.assertEqual(self.round_trip(looker, sid), (ss.RTT_UNKNOWN, ss.RTT_UNKNOWN), 'nobody measured yet')
        host.ping(40)
        self.assertEqual(self.round_trip(looker, sid), (ss.RTT_UNKNOWN, ss.RTT_UNKNOWN), 'one of the two is not enough')
        looker.ping(25)
        self.assertEqual(self.round_trip(looker, sid), (65, 65))
        host.ping(60)
        host.ping(50)
        self.assertEqual(self.round_trip(looker, sid), (65, 75), 'the fastest and the median of the host, added to the looker')
        far = self.player('Far')
        far.ping(300)
        self.assertEqual(self.round_trip(far, sid), (340, 350), 'another looker, another answer')

    def test_a_round_trip_counts_once_and_only_with_the_token_of_the_latest_pong(self):
        host = self.player('Hosty')
        sid = host.create()
        looker = self.player('Looker')
        looker.ping(0)
        host.packet(ss.ECHO, bytes(4))
        self.assertEqual(len(host.rtt()), 0, 'no pong was waiting')
        host.ping(10, token=bytes(4))
        self.assertEqual(len(host.rtt()), 0, 'not the token')
        old = host.ping()
        new = host.ping()
        self.assertNotEqual(old, new)
        self.now += 0.020
        host.packet(ss.ECHO, old)
        self.assertEqual(len(host.rtt()), 0, 'an older pong\'s token')
        host.packet(ss.ECHO, new)
        self.assertEqual(list(host.rtt()), [20])
        self.now += 5
        host.packet(ss.ECHO, new)
        self.assertEqual(list(host.rtt()), [20], 'a token is good once')
        host.packet(ss.ECHO, new + b'\0')
        host.packet(ss.ECHO)
        self.assertEqual(self.round_trip(looker, sid), (20, 20))

    def test_only_the_latest_round_trips_count_and_none_is_endless(self):
        host = self.player('Hosty')
        sid = host.create()
        looker = self.player('Looker')
        looker.ping(0)
        host.ping(5)
        for _ in range(ss.RTT_SAMPLES):
            host.ping(100)
        self.assertEqual(self.round_trip(looker, sid), (100, 100), 'the fast one is too long ago')
        host.ping(ss.RTT_MOST * 3)
        self.assertEqual(max(host.rtt()), ss.RTT_MOST)

    def test_only_the_host_modifies(self):
        host, guest, sid = self.pair()
        body = sid + struct.pack('>IBB', 0x42F, 0, 2)
        self.assertEqual(guest.request(ss.OP_MODIFY, body)[0], ss.E_NOT_HOST)
        self.assertEqual(self.player('Out').request(ss.OP_MODIFY, body)[0], ss.E_NOT_MEMBER)
        self.assertEqual(host.request(ss.OP_MODIFY, body)[0], ss.OK)
        self.assertEqual(host.request(ss.OP_MODIFY, sid + struct.pack('>IBB', 0x42F, 1, 0))[0], ss.E_BAD_REQUEST,
                         'fewer slots than members')

    def test_the_session_ends_with_its_host(self):
        host, guest, sid = self.pair()
        self.assertEqual(guest.request(ss.OP_LEAVE, sid)[0], ss.OK)
        self.assertIn(sid, self.service.sessions)
        self.assertEqual(guest.request(ss.OP_JOIN, sid)[0], ss.OK)
        self.assertEqual(host.request(ss.OP_LEAVE, sid)[0], ss.OK)
        self.assertNotIn(sid, self.service.sessions)
        self.assertIsNone(self.service.by_index[guest.index].session)
        self.assertEqual(guest.request(ss.OP_LEAVE, sid)[0], ss.OK, 'leaving what is gone is not an error')

    def test_a_silent_client_expires_and_its_session_with_it(self):
        host, guest, sid = self.pair()
        self.now += ss.CLIENT_TIMEOUT - 1
        guest.ping()
        self.now += 2
        self.service.expire()
        self.assertNotIn(host.index, self.service.by_index)
        self.assertNotIn(host.where, self.service.by_where)
        self.assertNotIn(sid, self.service.sessions)
        self.assertIn(guest.index, self.service.by_index)

    def test_goodbye(self):
        host, guest, sid = self.pair()
        host.packet(ss.BYE)
        self.assertNotIn(sid, self.service.sessions)
        self.assertNotIn(host.vaddr, self.service.by_vaddr)
        self.assertNotIn(noise.public_bytes(host.key), self.service.by_static)
        host.packet(ss.PING)
        self.assertEqual(host.raw(), [], 'its keys are gone with it')

    def test_a_repeated_request_is_answered_again_not_run_again(self):
        host = self.player('Hosty')
        body = struct.pack('>IBBB', 0x42F, 2, 0, 0)
        first = host.request(ss.OP_CREATE, body, seq=7)
        again = host.request(ss.OP_CREATE, body, seq=7)
        self.assertEqual(first, again)
        self.assertEqual(len(self.service.sessions), 1)

    def test_short_and_wrong_requests_are_bad_requests(self):
        host, guest, sid = self.pair()
        for body in (b'', struct.pack('>IBBB', 0, 2, 0, 5), struct.pack('>IBBB', 0, 0, 0, 0),
                     struct.pack('>IBBB', 0, 200, 0, 0), struct.pack('>IBBB', 0, 2, 0, ss.MAX_CONTEXTS + 1) + bytes(8 * 40)):
            self.assertEqual(self.player('P').request(ss.OP_CREATE, body)[0], ss.E_BAD_REQUEST, body)
        self.assertEqual(guest.request(ss.OP_SEARCH, b'\0')[0], ss.E_BAD_REQUEST)
        self.assertEqual(guest.request(99)[0], ss.E_BAD_REQUEST)
        for op in (ss.OP_QOS_SET, ss.OP_MODIFY, ss.OP_STATE):
            self.assertEqual(host.request(op, sid)[0], ss.E_BAD_REQUEST, op)  # the id and nothing after it
        for op in (ss.OP_JOIN, ss.OP_SEARCH_ID, ss.OP_QOS_GET, ss.OP_QOS_SET, ss.OP_CODE):
            self.assertEqual(guest.request(op, b'\1\2\3')[0], ss.E_NO_SESSION, op)

    # ---- friend codes ----
    def test_a_private_session_is_joined_by_its_code_and_not_found(self):
        host = self.player('Hosty')
        sid = host.create(public=0, private=2)
        friend = self.player('Friend')
        self.assertEqual(friend.search(), [])
        self.assertEqual(friend.request(ss.OP_CODE, sid)[0], ss.E_NOT_MEMBER)
        status, code = host.request(ss.OP_CODE, sid)
        self.assertEqual((status, len(code)), (ss.OK, ss.CODE_LENGTH))
        self.assertTrue(all(chr(ch) in ss.CODE_ALPHABET for ch in code))
        self.assertEqual(host.request(ss.OP_CODE, sid), (ss.OK, code), 'one code for a session')
        status, reply = friend.request(ss.OP_RESOLVE, code.lower())
        self.assertEqual(status, ss.OK)
        r = parse_results(reply, 1)[0]
        self.assertEqual((r['id'], r['open'], r['filled']), (sid, (0, 1), (0, 1)))
        self.assertEqual(friend.request(ss.OP_JOIN, sid)[0], ss.OK)
        self.assertEqual(friend.request(ss.OP_RESOLVE, b'ZZZZZZ')[0], ss.E_NO_SESSION)
        # Another game with the right code is told so, and which game the host's is; that is no wrong code
        other = self.player('Other', game=OTHER_GAME)
        for _ in range(ss.CODE_FREE_TRIES + 3):
            self.assertEqual(other.request(ss.OP_RESOLVE, code), (ss.E_OTHER_GAME, GAME + struct.pack('>H', 7)))
        host.request(ss.OP_LEAVE, sid)
        self.assertEqual(friend.request(ss.OP_RESOLVE, code)[0], ss.E_NO_SESSION, 'the code goes with the session')

    def test_a_public_session_has_a_code_too(self):
        host = self.player('Hosty')
        sid = host.create()
        status, code = host.request(ss.OP_CODE, sid)
        self.assertEqual(status, ss.OK)
        status, reply = self.player('Friend').request(ss.OP_RESOLVE, code)
        self.assertEqual((status, parse_results(reply, 1)[0]['id']), (ss.OK, sid))

    def test_wrong_codes_make_an_address_wait(self):
        host = self.player('Hosty')
        sid = host.create(public=0, private=2)
        code = host.request(ss.OP_CODE, sid)[1]
        guesser = self.player('Guesser')
        for _ in range(ss.CODE_FREE_TRIES):
            self.assertEqual(guesser.request(ss.OP_RESOLVE, b'ZZZZZZ')[0], ss.E_NO_SESSION)
        self.assertEqual(guesser.request(ss.OP_RESOLVE, code)[0], ss.OK, 'a few mistyped codes cost nothing')
        self.assertEqual(guesser.request(ss.OP_RESOLVE, b'ZZZZZZ')[0], ss.E_NO_SESSION)
        # Now it waits, and is told neither hit nor miss meanwhile; so is another game at its address
        self.assertEqual(guesser.request(ss.OP_RESOLVE, code)[0], ss.E_LIMIT)
        self.assertEqual(guesser.request(ss.OP_RESOLVE, b'ZZZZZZ')[0], ss.E_LIMIT)
        second = Player(self, (guesser.where[0], 50000), 'Second')
        second.hello()
        self.assertEqual(second.request(ss.OP_RESOLVE, code)[0], ss.E_LIMIT)
        self.assertEqual(self.player('Friend').request(ss.OP_RESOLVE, code)[0], ss.OK, 'another address is not held up')
        self.now += ss.CODE_WAIT + 0.1
        self.assertEqual(guesser.request(ss.OP_RESOLVE, code)[0], ss.OK, 'a right code does not shorten the next wait')
        # Each further wrong one doubles the wait, up to the longest
        wait = ss.CODE_WAIT
        for _ in range(12):
            wait = min(wait * 2, ss.CODE_WAIT_MAX)
            self.assertEqual(guesser.request(ss.OP_RESOLVE, b'ZZZZZZ')[0], ss.E_NO_SESSION)
            self.now += wait - 0.1
            self.assertEqual(guesser.request(ss.OP_RESOLVE, code)[0], ss.E_LIMIT)
            self.now += 0.2
            self.assertEqual(guesser.request(ss.OP_RESOLVE, code)[0], ss.OK)
        self.assertEqual(wait, ss.CODE_WAIT_MAX)
        # An hour without a wrong one and it is forgotten
        self.now += ss.CODE_FORGET + 1
        self.service.expire()
        self.assertEqual(self.service.guessers, {})

    def test_the_table_of_guessers_is_bounded(self):
        guesser = self.player('Guesser')
        for i in range(ss.MAX_GUESSERS + 10):
            self.service.wrong_code(f'198.51.100.{i}', self.now + i)
        self.assertEqual(len(self.service.guessers), ss.MAX_GUESSERS)
        self.assertNotIn('198.51.100.0', self.service.guessers, 'the one that guessed longest ago goes first')
        self.assertEqual(guesser.request(ss.OP_RESOLVE, b'ZZZZZZ')[0], ss.E_NO_SESSION)

    # ---- the relay ----
    def test_members_reach_each_other_by_virtual_address(self):
        host, guest, sid = self.pair()
        guest.data(host.vaddr, b'join me')
        self.assertEqual(host.received(), [(ss.DATA_IN, struct.pack('>I', guest.vaddr) + b'join me')])
        host.data(guest.vaddr, bytes(ss.MAX_PAYLOAD))
        self.assertEqual(guest.received(), [(ss.DATA_IN, struct.pack('>I', host.vaddr) + bytes(ss.MAX_PAYLOAD))])
        self.assertLessEqual(len(guest.seal(ss.DATA, bytes(4 + ss.MAX_PAYLOAD))), ss.MAX_DATAGRAM, 'the largest packet fits a datagram')

    def test_nothing_passes_between_a_session_and_outside_it(self):
        host, guest, sid = self.pair()
        outsider = self.player('Outsider')
        elsewhere = self.player('Elsewhere')
        elsewhere.create()
        for sender, to in ((outsider, host), (outsider, guest), (elsewhere, host), (host, outsider), (host, elsewhere),
                           (guest, elsewhere), (host, host)):
            sender.data(to.vaddr, b'x')
        host.data(0x0A000000, b'x')
        host.data(0xFFFFFFFF, b'x')
        host.data(struct.unpack('>I', socket.inet_aton(guest.where[0]))[0], b'x')  # a real address is not an address
        self.assertEqual(self.wire.sent, [])
        self.assertEqual(self.service.stats['relayed'], 0)

    def test_a_member_who_left_is_outside(self):
        host, guest, sid = self.pair()
        guest.request(ss.OP_LEAVE, sid)
        guest.data(host.vaddr, b'x')
        host.data(guest.vaddr, b'x')
        self.assertEqual(self.wire.sent, [])

    def test_oversized_and_empty_data_is_dropped(self):
        host, guest, sid = self.pair()
        host.data(guest.vaddr, bytes(ss.MAX_PAYLOAD + 1))
        host.packet(ss.DATA, b'\x0a')
        host.send(bytes(ss.MAX_DATAGRAM + 1))
        self.assertEqual(self.wire.sent, [])

    # ---- the players' own keys ----
    def test_members_of_a_session_get_each_others_match_key(self):
        host, guest, sid = self.pair()
        self.assertEqual(host.request(ss.OP_PEER_KEY, struct.pack('>I', guest.vaddr)), (ss.OK, noise.public_bytes(guest.match)))
        self.assertEqual(guest.request(ss.OP_PEER_KEY, struct.pack('>I', host.vaddr)), (ss.OK, noise.public_bytes(host.match)))

    def test_nobody_else_gets_a_match_key(self):
        host, guest, sid = self.pair()
        other, alone = self.player('Other'), self.player('Alone')
        other.create()
        for asker in (other, alone):
            for of in (host, guest):
                self.assertEqual(asker.request(ss.OP_PEER_KEY, struct.pack('>I', of.vaddr)), (ss.E_NOT_MEMBER, b''))
        self.assertEqual(host.request(ss.OP_PEER_KEY, struct.pack('>I', other.vaddr))[0], ss.E_NOT_MEMBER)
        self.assertEqual(host.request(ss.OP_PEER_KEY, struct.pack('>I', host.vaddr))[0], ss.E_NOT_MEMBER, 'its own')
        self.assertEqual(host.request(ss.OP_PEER_KEY, b'\x0a')[0], ss.E_BAD_REQUEST)
        self.assertEqual(guest.request(ss.OP_LEAVE, sid)[0], ss.OK)
        self.assertEqual(host.request(ss.OP_PEER_KEY, struct.pack('>I', guest.vaddr))[0], ss.E_NOT_MEMBER, 'after it left')

    def test_a_new_connection_has_a_new_match_key_to_give(self):
        """The key is the connection's: a game that connects again is asked about again."""
        host, guest, sid = self.pair()
        again = Player(self, ('192.0.2.1', 5555), 'Guesty')
        again.key, again.xuid = guest.key, guest.xuid
        again.hello()
        self.assertEqual(again.request(ss.OP_JOIN, sid)[0], ss.OK)
        status, key = host.request(ss.OP_PEER_KEY, struct.pack('>I', again.vaddr))
        self.assertEqual((status, key), (ss.OK, noise.public_bytes(again.match)))
        self.assertNotEqual(key, noise.public_bytes(guest.match))

    def test_the_players_seal_what_the_relay_carries(self):
        """Two players with each other's key through the service: what one seals the other opens,
        and nothing the service handled in between contains the datagram."""
        kept = self.plain
        host, guest, sid = self.pair()
        self.plain = []
        key = host.request(ss.OP_PEER_KEY, struct.pack('>I', guest.vaddr))[1]
        to_guest, from_guest = noise.pair_keys(host.match, key)
        key = guest.request(ss.OP_PEER_KEY, struct.pack('>I', host.vaddr))[1]
        to_host, from_host = noise.pair_keys(guest.match, key)
        datagram = b'hut hut: a play call nobody else should read ' * 4
        host.data(guest.vaddr, noise.seal_datagram(to_guest, 7, datagram))
        (kind, body), = guest.received()
        self.assertEqual((kind, body[:4]), (ss.DATA_IN, struct.pack('>I', host.vaddr)))
        self.assertEqual(noise.open_datagram(from_host, noise.ReplayWindow(), body[4:]), datagram)
        self.assertLessEqual(len(body) - 4, ss.MAX_PAYLOAD)
        for plain in self.plain:
            self.assertNotIn(datagram[:16], plain, 'the service held it only sealed')
        self.plain = kept
        # The largest datagram the game sends still fits with the number and the tag around it
        host.data(guest.vaddr, noise.seal_datagram(to_guest, 8, bytes(ss.MAX_PAYLOAD - noise.DATAGRAM_OVERHEAD)))
        self.assertEqual(len(guest.received()), 1)

    def test_the_relay_has_a_rate_limit(self):
        host, guest, sid = self.pair()
        for _ in range(ss.DATA_BURST + 100):
            host.data(guest.vaddr, b'x')
        self.assertEqual(len(guest.received()), ss.DATA_BURST)
        self.now += 1
        for _ in range(ss.DATA_RATE + 100):
            host.data(guest.vaddr, b'x')
        self.assertEqual(len(guest.received()), ss.DATA_RATE)

    def test_no_packet_carries_a_real_address(self):
        """Everything the service sends in a whole exchange, decrypted, searched for every player's
        address."""
        kept = self.plain
        host, guest, sid = self.pair()
        looker = self.player('Looker')
        looker.search()
        host.request(ss.OP_QOS_SET, sid + struct.pack('>H', 63) + qos_payload())
        looker.request(ss.OP_QOS_GET, sid)
        looker.request(ss.OP_SEARCH_ID, sid)
        code = host.request(ss.OP_CODE, sid)[1]
        looker.request(ss.OP_RESOLVE, code)
        guest.data(host.vaddr, b'hello')
        host.data(guest.vaddr, b'hello yourself')
        host.received(), guest.received()
        self.assertGreater(len(kept), 10)
        self.assertEqual(self.wire.sent, [], 'and nothing was left unread')
        for p in (host, guest, looker):
            address = socket.inet_aton(p.where[0])
            for packet in kept:
                self.assertNotIn(address, packet)
                self.assertNotIn(address[::-1], packet)


    # ---- reports ----
    def reports_file(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        path = os.path.join(folder.name, 'reports')
        self.service.reports = ss.ReportLog(path, self.service.log)
        self.service.wall = lambda: DEC_3 + 12 * 3600
        return path

    def kept_reports(self, path):
        with open(path) as f:
            return [json.loads(line) for line in f]

    def sealed_pair(self):
        """A host and a guest in one session, and the keys each made for the other: (host, guest,
        the host's key to the guest, the host's key from the guest)."""
        host, guest, sid = self.pair()
        key = host.request(ss.OP_PEER_KEY, struct.pack('>I', guest.vaddr))[1]
        to_guest, from_guest = noise.pair_keys(host.match, key)
        key = guest.request(ss.OP_PEER_KEY, struct.pack('>I', host.vaddr))[1]
        guest.to_host, _ = noise.pair_keys(guest.match, key)
        return host, guest, to_guest, from_guest

    def framing_report(self, reporter, accused, key, sealed):
        status, body = reporter.request(ss.OP_REPORT, bytes([ss.REPORT_FRAMING]) + struct.pack('>I', accused.vaddr) + key + sealed)
        return (status, tuple(body))

    def test_a_framing_report_is_confirmed_for_what_the_accused_sent_and_kept_for_review(self):
        path = self.reports_file()
        host, guest, _, from_guest = self.sealed_pair()
        guest.data(host.vaddr, noise.seal_datagram(guest.to_host, 1, GOOD_DATAGRAM))
        host.received()
        bad = BAD_DATAGRAM
        sealed = noise.seal_datagram(guest.to_host, 2, bad)
        guest.data(host.vaddr, sealed)
        (kind, body), = host.received()
        self.assertEqual(body[4:], sealed)
        self.assertEqual(self.framing_report(host, guest, from_guest, sealed), (ss.OK, (ss.REPORT_KEPT, ss.CHECK_CONFIRMED)))
        self.assertEqual(self.framing_report(host, guest, from_guest, sealed), (ss.OK, (ss.REPORT_AGAIN, ss.CHECK_NONE)),
                         'once a connection')
        entry, = self.kept_reports(path)
        self.assertEqual((entry['kind'], entry['checked'], entry['problem'], entry['fitted_rule']),
                         ('framing', 'confirmed', 'a packet header without the 0xAA marker', False))
        self.assertEqual(entry['accused'], {'identity': ss.identity_of(noise.public_bytes(guest.key)), 'name': 'Guesty',
                                            'xuid': f'{guest.xuid:016X}', 'revision': 7})
        self.assertEqual((entry['reporter']['name'], entry['datagram'], entry['when']), ('Hosty', bad.hex(), '2026-12-03T12:00:00Z'))
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)

    def test_a_framing_report_is_not_confirmed_for_what_the_accused_did_not_send(self):
        self.reports_file()
        # The reporter has the key the accused seals with too: what it seals itself was never relayed from the accused
        host, guest, _, from_guest = self.sealed_pair()
        self.assertEqual(self.framing_report(host, guest, from_guest, noise.seal_datagram(from_guest, 9, BAD_DATAGRAM)),
                         (ss.OK, (ss.REPORT_KEPT, ss.CHECK_NOT_CONFIRMED)))
        # What the accused sent, but given with another key
        host, guest, _, from_guest = self.sealed_pair()
        sealed = noise.seal_datagram(guest.to_host, 1, BAD_DATAGRAM)
        guest.data(host.vaddr, sealed)
        host.received()
        self.assertEqual(self.framing_report(host, guest, bytes(32), sealed), (ss.OK, (ss.REPORT_KEPT, ss.CHECK_NOT_CONFIRMED)))
        # What the accused sent, and that is in the game's framing
        host, guest, _, from_guest = self.sealed_pair()
        sealed = noise.seal_datagram(guest.to_host, 1, GOOD_DATAGRAM)
        guest.data(host.vaddr, sealed)
        host.received()
        self.assertEqual(self.framing_report(host, guest, from_guest, sealed), (ss.OK, (ss.REPORT_KEPT, ss.CHECK_NOT_CONFIRMED)))
        # What the accused sent, too long ago
        host, guest, _, from_guest = self.sealed_pair()
        sealed = noise.seal_datagram(guest.to_host, 1, BAD_DATAGRAM)
        guest.data(host.vaddr, sealed)
        host.received()
        self.now += ss.RECORD_SECONDS + 1
        self.assertEqual(self.framing_report(host, guest, from_guest, sealed), (ss.OK, (ss.REPORT_KEPT, ss.CHECK_NOT_CONFIRMED)))
        # What one player sent to another, reported by a third who never got it
        host, guest, _, from_guest = self.sealed_pair()
        sealed = noise.seal_datagram(guest.to_host, 1, BAD_DATAGRAM)
        guest.data(host.vaddr, sealed)
        host.received()
        self.assertEqual(self.framing_report(self.player('Third'), guest, from_guest, sealed)[0], ss.E_NOT_MEMBER)
        checked = [e['checked'] for e in self.kept_reports(self.service.reports.path)]
        self.assertEqual(checked, ['not relayed from that player lately', 'does not open with the key the report gave',
                                   'passes the framing check here', 'not relayed from that player lately'])

    def test_a_player_report_names_someone_it_played_and_keeps_its_words(self):
        path = self.reports_file()
        host, guest, sid = self.pair()
        stranger = self.player('Stranger')

        def report(by, xuid, words):
            status, body = by.request(ss.OP_REPORT, struct.pack('>BQB', ss.REPORT_PLAYER, xuid, len(words)) + words)
            return status, tuple(body)

        self.assertEqual(report(host, stranger.xuid, b'never met')[0], ss.E_NOT_MEMBER)
        self.assertEqual(report(host, guest.xuid, 'caf\u00e9'.encode())[0], ss.E_BAD_REQUEST)
        self.assertEqual(report(host, guest.xuid, b'x' * (ss.MAX_NOTE + 1))[0], ss.E_BAD_REQUEST)
        guest.packet(ss.BYE)  # gone, and still reportable by those who played it
        self.assertEqual(report(host, guest.xuid, b'quit when losing, rude name'), (ss.OK, (ss.REPORT_KEPT, ss.CHECK_NONE)))
        self.assertEqual(report(host, guest.xuid, b'again')[1], (ss.REPORT_AGAIN, ss.CHECK_NONE))
        entry, = self.kept_reports(path)
        self.assertEqual((entry['kind'], entry['checked'], entry['note'], entry['accused']['name'], entry['session']),
                         ('player', 'can not be checked', 'quit when losing, rude name', 'Guesty', sid.hex()))
        # A few a connection
        busy = self.player('Busy')
        sid = busy.create()
        others = []
        for i in range(ss.MAX_REPORTS + 1):
            other = self.player(f'Other{i}')
            self.assertEqual(other.request(ss.OP_JOIN, sid)[0], ss.OK)
            other.request(ss.OP_LEAVE, sid)
            others.append(other)
        answers = [report(busy, o.xuid, b'bad sport')[0] for o in others]
        self.assertEqual(answers, [ss.OK] * ss.MAX_REPORTS + [ss.E_LIMIT])

    def again(self, p):
        """The same installation started again (after a crash, say): its key, a new connection."""
        self.count += 1
        q = Player(self, (f'203.0.113.{self.count}', 40000 + self.count), p.name, p.game, p.revision)
        q.key, q.xuid = p.key, p.xuid
        q.hello()
        self.assertIsNotNone(q.vaddr)
        return q

    def crash_report(self, by, xuid, sid, crash=b'SIGSEGV at guest 0000000B, lr 8234ABCD', words=b''):
        status, body = by.request(ss.OP_REPORT, struct.pack('>BQ', ss.REPORT_CRASH, xuid) + sid
                                  + bytes([len(crash)]) + crash + bytes([len(words)]) + words)
        return status, tuple(body)

    def test_a_report_after_a_crash_names_a_match_of_the_last_day(self):
        path = self.reports_file()
        host, guest, sid = self.pair()
        stranger = self.player('Stranger')
        self.now += 600  # ten minutes into the match the guest's game crashed
        guest = self.again(guest)  # and it was started again
        report = self.crash_report
        self.assertEqual(report(guest, stranger.xuid, sid)[0], ss.E_NOT_MEMBER, 'never played')
        self.assertEqual(report(guest, host.xuid, bytes(8))[0], ss.E_NOT_MEMBER, 'not that match')
        self.assertEqual(report(guest, host.xuid, sid, crash=b'')[0], ss.E_BAD_REQUEST, 'says where it crashed')
        self.assertEqual(report(guest, host.xuid, sid, crash=b'x' * (ss.MAX_NOTE + 1))[0], ss.E_BAD_REQUEST)
        self.assertEqual(report(guest, host.xuid, sid, words='caf\u00e9'.encode())[0], ss.E_BAD_REQUEST)
        self.assertEqual(report(guest, host.xuid, sid, words=b'it froze at their kickoff'), (ss.OK, (ss.REPORT_KEPT, ss.CHECK_NONE)))
        self.assertEqual(report(guest, host.xuid, sid)[1], (ss.REPORT_AGAIN, ss.CHECK_NONE), 'once a match')
        self.assertEqual(self.again(guest).request(ss.OP_REPORT, b'')[0], ss.E_BAD_REQUEST)
        entry, = self.kept_reports(path)
        self.assertEqual((entry['kind'], entry['crash'], entry['note'], entry['accused']['name'], entry['session'], entry['met']),
                         ('crash', 'SIGSEGV at guest 0000000B, lr 8234ABCD', 'it froze at their kickoff', 'Hosty', sid.hex(),
                          time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(DEC_3 + 12 * 3600 - 600))))
        self.assertIn('the crash itself can not be checked', entry['checked'])
        # The host's game crashed too, and was started again a day after the match began: too late
        self.now += ss.CRASH_SECONDS - 600 + 1
        self.assertEqual(report(self.again(host), guest.xuid, sid)[0], ss.E_NOT_MEMBER)

    def test_the_matches_remembered_for_a_report_after_a_crash_are_few(self):
        busy = self.player('Busy')
        sid = busy.create()
        others = []
        for i in range(ss.CRASH_MET_SIZE + 1):
            other = self.player(f'Other{i}')
            self.assertEqual(other.request(ss.OP_JOIN, sid)[0], ss.OK)
            other.request(ss.OP_LEAVE, sid)
            others.append(other)
        busy = self.again(busy)
        self.assertEqual(self.crash_report(busy, others[0].xuid, sid)[0], ss.E_NOT_MEMBER, 'the first one is forgotten')
        self.assertEqual(self.crash_report(busy, others[1].xuid, sid)[0], ss.OK)
        self.assertEqual(len(self.service.matches), ss.CRASH_MET_SIZE + 2, 'Busy and each of the others')
        with unittest.mock.patch.object(ss, 'MAX_REMEMBERED', 4):
            late, later = self.player('Late'), busy.create()
            self.assertEqual(late.request(ss.OP_JOIN, later)[0], ss.OK)
        self.assertEqual(len(self.service.matches), 4)
        self.assertEqual(self.crash_report(self.again(others[1]), busy.xuid, sid)[0], ss.E_NOT_MEMBER,
                         'the installations heard of longest ago are forgotten first')
        self.assertEqual(self.crash_report(self.again(others[-1]), busy.xuid, sid)[0], ss.OK)
        self.assertEqual(self.crash_report(self.again(late), busy.xuid, later)[0], ss.OK)

    def test_without_a_reports_file_a_report_is_checked_and_not_kept(self):
        host, guest, _, from_guest = self.sealed_pair()
        sealed = noise.seal_datagram(guest.to_host, 1, BAD_DATAGRAM)
        guest.data(host.vaddr, sealed)
        host.received()
        self.assertEqual(self.framing_report(host, guest, from_guest, sealed), (ss.OK, (ss.REPORT_NOT_KEPT, ss.CHECK_CONFIRMED)))

    def test_the_reports_file_is_its_owners_only_and_has_a_limit(self):
        path = self.reports_file()
        log = []
        reports = ss.ReportLog(path, log.append)
        self.assertIsNone(reports.check())
        self.assertTrue(reports.add({'n': 1}))
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        os.chmod(path, 0o644)
        self.assertIn('chmod 600', reports.check())
        os.chmod(path, 0o600)
        with open(path, 'a') as f:
            f.truncate(ss.MAX_REPORTS_FILE)
        self.assertFalse(reports.add({'n': 2}))
        self.assertFalse(reports.add({'n': 3}))
        self.assertEqual(len([line for line in log if 'full' in line]), 1, 'said once')

    def test_a_malformed_report_is_a_bad_request(self):
        host, guest, _, from_guest = self.sealed_pair()
        for body in (b'', b'\x09', b'\x01\x00', bytes([1]) + struct.pack('>I', guest.vaddr) + from_guest,
                     bytes([1]) + struct.pack('>I', guest.vaddr) + from_guest + bytes(ss.MAX_PAYLOAD + 1),
                     struct.pack('>BQB', 2, guest.xuid, 5) + b'abc'):
            self.assertEqual(host.request(ss.OP_REPORT, body)[0], ss.E_BAD_REQUEST, body[:12])

    # ---- new installations ----
    def puzzle(self, bits=4, memory=64):
        """The service asks new installations for a small, quick puzzle; the wall clock is 2026-12-03 12:00 UTC."""
        self.service.work_bits, self.service.work_memory = bits, memory
        self.wall = DEC_3 + 12 * 3600
        self.service.wall = lambda: self.wall

    def solve(self, p):
        """What a game's runtime does: asks for the puzzle, tries nonces until one solves it, answers."""
        status, body = p.request(ss.OP_WORK, b'')
        self.assertEqual(status, ss.OK)
        bits, memory, passes = struct.unpack('>BIB', body)
        service = noise.public_bytes(self.service.key)
        static = noise.public_bytes(p.key)
        nonce = next(n for n in range(1 << 20) if ss.solves(ss.work_hash(static, n, service, memory, passes), bits))
        return p.request(ss.OP_WORK, struct.pack('>Q', nonce))

    def test_a_new_installation_plays_strangers_once_it_solves_its_puzzle(self):
        self.puzzle()
        host, looker = self.player('Hosty'), self.player('Looky')
        self.assertTrue(host.limits & ss.LIMIT_NEW and looker.limits & ss.LIMIT_NEW, 'neither is known')
        self.assertEqual(self.solve(looker), (ss.OK, b''))
        sid = host.create()
        self.assertEqual(looker.search(), [], 'a new installation\'s match is found by nobody')
        self.assertEqual(looker.request(ss.OP_JOIN, sid)[0], ss.OK, 'friend codes and invitations work at once')
        looker.request(ss.OP_LEAVE, sid)
        self.assertEqual(host.request(ss.OP_WORK, b''), (ss.OK, struct.pack('>BIB', 4, 64, 1)), 'what the puzzle is')
        # A nonce checked to be wrong: at 4 bits any fixed one solves one key in 16
        static, service = noise.public_bytes(host.key), noise.public_bytes(self.service.key)
        wrong = next(n for n in range(1 << 20) if not ss.solves(ss.work_hash(static, n, service, 64, 1), 4))
        for _ in range(ss.WORK_TRIES):
            self.assertEqual(host.request(ss.OP_WORK, struct.pack('>Q', wrong))[0], ss.E_BAD_REQUEST, 'a wrong answer')
        self.assertEqual(self.solve(host)[0], ss.E_BAD_REQUEST, 'after a few wrong ones nothing more is checked on this connection')
        host = self.again(host)
        self.assertTrue(host.limits & ss.LIMIT_NEW)
        self.assertEqual(self.solve(host), (ss.OK, b''))
        sid = host.create()
        self.assertEqual(len(looker.search()), 1, 'found once its puzzle is solved')
        self.assertEqual(host.request(ss.OP_WORK, b''), (ss.OK, b''), 'nothing more to solve')
        self.assertFalse(self.again(host).limits & ss.LIMIT_NEW, 'and known at its next connection')
        self.assertEqual(self.service.stats['newcomers'], 2)
        self.assertEqual(self.player('Malformed').request(ss.OP_WORK, b'1234')[0], ss.E_BAD_REQUEST)
        # Answers are checked a few a second for everyone together
        self.service.work_checks = ss.Bucket(1, 1, self.now)
        busy, waiting = self.player('Busy'), self.player('Waiting')
        self.assertEqual(self.solve(busy)[0], ss.OK)
        self.assertEqual(self.solve(waiting)[0], ss.E_FULL)
        self.now += 1
        self.assertEqual(self.solve(waiting)[0], ss.OK)

    def test_the_puzzle_is_the_games(self):
        """The same values as tests/noise_test.cpp's, from the game's Monocypher: whichever library
        computes Argon2id here (cryptography, or argon2-cffi on a server), the two agree."""
        self.assertEqual(ss.argon2id(bytes(54), bytes([1]) + bytes(31), 32768, 1).hex(),
                         '2e0b650c7f888fcc85dff689efe4236ccf9681602db50d761ddd70b45134e8ed')
        self.assertEqual(ss.work_hash(bytes(range(32)), 0x0102030405060708, bytes(range(32, 64)), 64, 1).hex(),
                         '2887c62cf86fd40bf430c79e131d4e284b6b2c3407caaaa869a45098d9b82378')
        zeros = bytes([0x00, 0x1F, 0xFF]) + bytes(29)
        self.assertEqual([ss.solves(zeros, b) for b in (0, 8, 11, 12)], [True, True, True, False])

    def test_without_a_puzzle_every_installation_plays_strangers_at_once(self):
        host, looker = self.player('Hosty'), self.player('Looky')
        self.assertFalse(host.limits & ss.LIMIT_NEW)
        host.create()
        self.assertEqual(len(looker.search()), 1)
        self.assertEqual(host.request(ss.OP_WORK, b''), (ss.OK, b''))

    def from_network(self, network, name):
        self.count += 1
        p = Player(self, (f'{network}.{self.count}', 40000 + self.count), name)
        p.hello()
        return p

    def test_a_network_lets_in_five_new_installations_a_week(self):
        self.puzzle()
        for i in range(ss.NEW_PER_NETWORK):
            self.assertEqual(self.solve(self.from_network('203.0.113', f'Home{i}'))[0], ss.OK)
            self.wall += 3600
        late = self.from_network('203.0.113', 'Late')
        self.assertEqual(self.solve(late), (ss.E_LIMIT, struct.pack('>H', 7)), 'told how many days until it can')
        self.assertEqual(self.solve(self.from_network('198.51.100', 'Elsewhere'))[0], ss.OK, 'another network is another count')
        self.assertEqual(self.solve(self.from_network('203.0.113', 'Still'))[0], ss.E_LIMIT)
        self.wall += ss.NEW_SECONDS - 4 * 3600
        self.assertEqual(self.solve(late)[0], ss.OK, 'a week after the first of the five')
        self.assertEqual(ss.network_of('2001:db8:aa:bbcc::1'), '2001:db8:aa:bb00::/56')
        self.assertEqual(ss.network_of('::ffff:203.0.113.9'), '203.0.113.0/24')

    def test_a_banned_installation_closes_its_network_to_new_ones(self):
        self.puzzle()
        banned = self.player('Banned', hello=False)
        self.ban_file(ban_line(banned, 'all', '2026-12-13'))
        self.wall = DEC_3 + 12 * 3600
        self.assertEqual(banned.hello()[0], ss.A_BANNED)
        fresh = self.from_network('203.0.113', 'Fresh')  # the same network: a new key is no way around the ban
        self.assertEqual(self.solve(fresh), (ss.E_LIMIT, struct.pack('>H', 30)))
        self.assertEqual(self.solve(self.from_network('198.51.100', 'Other'))[0], ss.OK)
        self.wall += ss.CLOSED_SECONDS + 1
        self.assertEqual(self.solve(fresh)[0], ss.OK, 'open again 30 days after the banned one last tried')

    def test_the_identities_file_is_its_owners_only_and_kept_across_restarts(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        path = os.path.join(folder.name, 'identities')
        self.service.newcomers = ss.Newcomers(path, self.service.log)
        self.assertIsNone(self.service.newcomers.check(), 'none yet')
        self.puzzle()
        p = self.player('Kept')
        self.assertEqual(self.solve(p)[0], ss.OK)
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
        again = ss.Newcomers(path, self.service.log)
        self.assertIsNone(again.check())
        self.assertTrue(again.known(self.service.by_static[noise.public_bytes(p.key)].identity))
        self.assertEqual(again.new[0][0], '203.0.113.0/24')
        self.service.newcomers = again
        self.assertFalse(self.again(p).limits & ss.LIMIT_NEW, 'known after a restart')
        os.chmod(path, 0o644)
        self.assertIn('chmod 600', ss.Newcomers(path, self.service.log).check())
        with open(path, 'w') as f:
            f.write('{"known": {"me": "x"}, "new": [], "closed": {}}')
        os.chmod(path, 0o600)
        self.assertIn('not one this service wrote', ss.Newcomers(path, self.service.log).check())

    # ---- bans ----
    def ban_file(self, *lines, mode=0o644):
        """The service reads a ban file holding these lines; the wall clock is 2026-12-03 12:00 UTC."""
        if not hasattr(self, 'ban_path'):
            folder = tempfile.TemporaryDirectory()
            self.addCleanup(folder.cleanup)
            self.ban_path = os.path.join(folder.name, 'bans')
            self.ban_stamp = 10 ** 18
            self.service.bans = ss.BanList(self.ban_path, self.service.log)
            self.service.wall = lambda: self.wall
            self.wall = DEC_3 + 12 * 3600
        with open(self.ban_path, 'w') as f:
            f.write(''.join(line + '\n' for line in lines))
        os.chmod(self.ban_path, mode)
        self.ban_stamp += 10 ** 9  # a new time for each version, however fine the file system's clock
        os.utime(self.ban_path, ns=(self.ban_stamp, self.ban_stamp))
        self.service.check_bans()

    def test_a_banned_game_is_refused_and_told_for_how_long(self):
        p, forever, free = (self.player(n, hello=False) for n in ('Banned', 'Gone', 'Free'))
        self.ban_file(ban_line(p, 'all', '2026-12-13'), ban_line(forever, 'all', 'never'))
        self.assertEqual(p.hello(), struct.pack('>BH', ss.A_BANNED, 10))
        self.assertEqual(forever.hello(), struct.pack('>BH', ss.A_BANNED, ss.FOR_GOOD))
        self.assertEqual((len(self.service.by_index), len(self.service.pending)), (0, 0))
        self.assertEqual(self.service.stats['refused'], 2)
        free.hello()
        self.assertEqual((free.limits, free.days), (0, 0))
        self.wall += 9 * ss.DAY
        self.assertEqual(p.hello(), struct.pack('>BH', ss.A_BANNED, 1), 'the last day counts')
        self.wall += 12 * 3600
        self.assertEqual(p.hello()[0], ss.A_WELCOME, 'the ban ends as its day begins')

    def test_a_ban_names_the_whole_key_not_the_xuid(self):
        p = self.player('Banned', hello=False)
        self.ban_file(ban_line(p, 'all', 'never'))
        other = self.player('Other', hello=False)
        self.assertEqual(other.hello()[0], ss.A_WELCOME)
        self.assertEqual(len(ss.identity_of(noise.public_bytes(p.key))), 32)

    def test_a_ban_from_strangers_keeps_its_game_out_of_search_and_the_list_but_not_codes(self):
        kept = self.player('Kept', hello=False)
        self.ban_file(ban_line(kept, 'strangers', '2026-12-10'))
        self.assertEqual(kept.hello()[0], ss.A_WELCOME)
        self.assertEqual((kept.limits, kept.days), (ss.LIMIT_STRANGERS, 7))
        host = self.player('Hosty')
        host_sid = host.create()
        self.assertEqual(kept.search(), [], 'it finds no stranger')
        kept_sid = kept.create()
        looker = self.player('Looker')
        self.assertEqual([r['id'] for r in looker.search()], [host_sid], 'and no stranger finds it')
        self.assertEqual([m['host'] for m in self.service.listing(0)['matches']], ['Hosty'])
        # A friend who has its code still plays it, and it still plays a friend
        code = kept.request(ss.OP_CODE, kept_sid)[1]
        status, reply = looker.request(ss.OP_RESOLVE, code)
        self.assertEqual((status, parse_results(reply, 1)[0]['id']), (ss.OK, kept_sid))
        self.assertEqual(looker.request(ss.OP_JOIN, kept_sid)[0], ss.OK)
        kept.request(ss.OP_LEAVE, kept_sid)
        code = host.request(ss.OP_CODE, host_sid)[1]
        self.assertEqual(kept.request(ss.OP_RESOLVE, code)[0], ss.OK)
        self.assertEqual(kept.request(ss.OP_JOIN, host_sid)[0], ss.OK)

    def test_a_changed_ban_file_reaches_the_games_already_connected(self):
        host, guest, sid = self.pair()
        quiet = self.player('Quiet')
        self.ban_file()
        self.assertEqual(len(quiet.search()), 0)  # the session is full
        self.ban_file(ban_line(host, 'all', 'never'))
        self.assertNotIn(host.index, self.service.by_index, 'dropped')
        self.assertNotIn(sid, self.service.sessions, 'and its session with it')
        self.assertEqual(host.hello(), struct.pack('>BH', ss.A_BANNED, ss.FOR_GOOD), 'told why when it tries again')
        open_sid = guest.create()
        self.ban_file(ban_line(host, 'all', 'never'), ban_line(quiet, 'strangers', '2026-12-31'))
        self.assertEqual(quiet.search(), [])
        self.ban_file(ban_line(host, 'all', 'never'))
        self.assertEqual([r['id'] for r in quiet.search()], [open_sid], 'a lifted ban counts at once')

    def test_a_ban_that_ends_lets_a_connected_game_back_to_strangers(self):
        kept = self.player('Kept', hello=False)
        self.ban_file(ban_line(kept, 'strangers', '2026-12-04'))
        kept.hello()
        host = self.player('Hosty')
        sid = host.create()
        self.assertEqual(kept.search(), [])
        self.wall += ss.DAY
        self.now += 61
        host.ping(), kept.ping()  # neither expires meanwhile
        self.service.check_bans()
        self.assertEqual([r['id'] for r in kept.search()], [sid])

    def test_a_ban_file_that_went_wrong_leaves_the_bans_as_they_were(self):
        p = self.player('Banned', hello=False)
        self.ban_file(ban_line(p, 'all', 'never'))
        self.ban_file('', mode=0o666)  # others could write it: not read
        self.assertEqual(p.hello()[0], ss.A_BANNED)
        os.chmod(self.ban_path, 0o644)  # put right, and nothing else changed
        self.service.check_bans()
        self.assertEqual(p.hello()[0], ss.A_WELCOME, 'read once it is put right')
        self.ban_file(ban_line(p, 'all', 'never'))
        self.ban_file(ban_line(p, 'all', 'nevermore'))  # a garbled line: the whole file waits
        self.assertEqual(p.hello()[0], ss.A_BANNED)
        os.unlink(self.ban_path)
        self.service.check_bans()
        self.assertEqual(p.hello()[0], ss.A_BANNED, 'gone: the bans read before stay')
        self.ban_file('# nobody')
        self.assertEqual(p.hello()[0], ss.A_WELCOME, 'a good file that lifts it does')

    def test_a_hidden_name_shows_as_player_and_digits_to_others(self):
        quiet = self.player('Rude', hello=False)
        self.ban_file(ban_line(quiet, 'name', '2026-12-10'))
        self.assertEqual(quiet.hello()[0], ss.A_WELCOME)
        self.assertEqual((quiet.limits, quiet.days), (ss.LIMIT_NAME, 7))
        shown = f'Player {(quiet.xuid & 0xFFFFFFFFFFFF) % 10000:04d}'
        sid = quiet.create()
        looker = self.player('Looker')
        self.assertEqual([(r['id'], r['name']) for r in looker.search()], [(sid, shown)], 'strangers still find it, by the other name')
        self.assertEqual([m['host'] for m in self.service.listing(0)['matches']], [shown])
        code = quiet.request(ss.OP_CODE, sid)[1]
        status, reply = looker.request(ss.OP_RESOLVE, code)
        self.assertEqual((status, parse_results(reply, 1)[0]['name']), (ss.OK, shown), 'and a friend code')
        self.assertNotIn(b'Rude', b''.join(self.plain), 'nobody is sent the name it gave')
        self.assertEqual(self.service.by_index[quiet.index].name, 'Rude', 'the service keeps it, for whoever reviews')
        # Lifted: the name it gave again, at once
        self.ban_file()
        self.assertEqual([r['name'] for r in looker.search()], ['Rude'])

    def test_a_name_ban_changes_for_a_connected_game_at_once(self):
        host = self.player('Rude')
        host.create()
        looker = self.player('Looker')
        self.ban_file(ban_line(host, 'name', 'never'))
        self.assertEqual([r['name'] for r in looker.search()], [ss.shown_name(host.xuid)])
        self.assertIn(host.index, self.service.by_index, 'its match goes on: the game is not dropped')

    def test_the_ban_file_format(self):
        a, b = '0' * 32, 'f' * 32
        bans, bad = ss.parse_bans('\n'.join([
            '# a comment',
            '',
            f'{a} all 2026-12-01 never framing',
            f'{b} strangers 2026-12-01 2027-01-01 name',
            f'{b} all 2026-12-02 2027-02-01 conduct',  # the later line counts
            f'{a[:31]} all 2026-12-01 never framing',  # too short
            f'{"AB" * 16} all 2026-12-01 never framing',  # lowercase only
            f'{a} everything 2026-12-01 never framing',  # no such scope
            f'{a} all 2026-13-01 never framing',  # no such day
            f'{a} all 2026-12-01 never two words',
            f'{a} all 2026-12-01 never Framing',
            f'{a} all 2026-12-01 never',
        ]))
        self.assertEqual(bad, list(range(6, 13)))
        self.assertEqual((bans[a].scope, bans[a].until, bans[a].reason), ('all', None, 'framing'))
        self.assertEqual((bans[b].scope, bans[b].until, bans[b].reason), ('all', ss.parse_day('2027-02-01'), 'conduct'))
        self.assertEqual(bans[b].line(), f'{b} all 2026-12-02 2027-02-01 conduct')


def ban_line(player, scope, until, reason='framing'):
    return f'{ss.identity_of(noise.public_bytes(player.key))} {scope} 2026-12-01 {until} {reason}'


DEC_3 = 1796256000  # 2026-12-03 00:00 UTC


def framed(*packets, marker=0x55):
    """A match datagram in the game's framing (runtime/online/datagram_check.h) holding these
    packets, each (flags, payload)."""
    body = bytes([marker]) + b''.join(struct.pack('>II', 0x12345678, flags) + payload for flags, payload in packets)
    return struct.pack('>H', len(body)) + body


GOOD_DATAGRAM = framed((0xAA000000 | 2, bytes(8)), (0xAB000000 | 4 << 3, bytes(4)))
BAD_DATAGRAM = framed((0xAA000000, b''), (0x12000000, b''))  # the second header lacks the marker


@unittest.skipIf(ss is None, 'needs the cryptography package')
class FramingTest(unittest.TestCase):
    """The service's copy of the framing check (framing_problem) says what the runtime's does
    (runtime/online/datagram_check.h), held to it through tests/fuzz/datagram_check_test.cpp
    when a C++ compiler is here."""

    def test_the_examples(self):
        self.assertIsNone(ss.framing_problem(GOOD_DATAGRAM))
        self.assertIsNone(ss.framing_problem(b'\x00\x03\xaa\x78\x9c'), 'packed: a deflate header is all it looks at')
        self.assertEqual(ss.framing_problem(BAD_DATAGRAM), 'a packet header without the 0xAA marker')
        self.assertEqual(ss.framing_problem(framed((0xAA000000 | 1 << 3, b'x'))), ss.FRAMING_FITTED)
        self.assertEqual(ss.framing_problem(framed((0xAA000000 | 7, b''))), 'a packet runs past its end')
        self.assertEqual(ss.framing_problem(GOOD_DATAGRAM[:-1]), 'its length field is not its length')
        self.assertEqual(ss.framing_problem(b'\x00\x01'), 'shorter than its length field and marker')

    def test_it_agrees_with_the_runtimes(self):
        import shutil
        import subprocess
        compiler = next((c for c in ('c++', 'clang++', 'g++') if shutil.which(c)), None)
        if compiler is None:
            self.skipTest('no C++ compiler')
        root = os.path.join(os.path.dirname(__file__), '..')
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        binary = os.path.join(folder.name, 'datagram_check_test')
        built = subprocess.run([compiler, '-std=c++20', '-O1', '-I', os.path.join(root, 'runtime'),
                                os.path.join(root, 'tests', 'fuzz', 'datagram_check_test.cpp'), '-o', binary],
                               capture_output=True, text=True)
        if built.returncode:
            self.skipTest(f'{compiler} could not build the check: {built.stderr[:200]}')
        rng = random.Random(214)
        passing, failing = os.path.join(folder.name, 'pass'), []
        os.mkdir(passing)
        counts = collections.Counter()
        for i in range(3000):
            d = random_datagram(rng)
            problem = ss.framing_problem(d)
            counts[problem] += 1
            name = os.path.join(folder.name if problem else passing, f'{i:05d}')
            with open(name, 'wb') as f:
                f.write(d)
            if problem:
                failing.append(name)
        self.assertGreater(counts[None], 300, 'enough of each side to mean something')
        self.assertGreater(len(failing), 300)
        self.assertGreaterEqual(len(counts), 8, f'most of the rules are reached: {sorted(map(str, counts))}')
        # The framing alone: the runtime goes on to the packets (packet_check.h), which the service doesn't check
        run = subprocess.run([binary, '--framing', passing, '--reject', *failing], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr[-2000:])


def random_datagram(rng):
    """A datagram that is often in the game's framing and often just not: a chain of packets
    with flags near the family's, then sometimes a byte changed, a length off, or cut short."""
    if rng.random() < 0.1:
        cmf = rng.choice((0x78, 0x68, 0x88, 0x79, rng.randrange(256)))
        flg = rng.randrange(256)
        if rng.random() < 0.5:
            flg = (flg & 0xE0) + (31 - (cmf << 8 | flg & 0xE0) % 31) % 31
        body = bytes([0xAA, cmf, flg]) + rng.randbytes(rng.randrange(0, 40))
        return struct.pack('>H', len(body)) + body
    packets = []
    for _ in range(rng.randrange(1, 6)):
        prefix = rng.choice((0, 0, rng.randrange(1, 40)))
        words = rng.randrange(0, 8)
        high = 0xAB if prefix and rng.random() < 0.9 else rng.choice((0xAA, 0xAB))
        if rng.random() < 0.05:
            high = rng.randrange(256)
        flags = high << 24 | rng.randrange(0, 1 << 13) << 11 & 0x00FFC000 | prefix << 3 | words
        packets.append((flags, rng.randbytes(prefix + words * 4)))
    d = bytearray(framed(*packets, marker=rng.choice((0x55,) * 9 + (rng.randrange(256),))))
    d += rng.randbytes(rng.choice((0, 0, 0, rng.randrange(1, 9))))
    roll = rng.random()
    if roll < 0.15:
        d[rng.randrange(len(d))] = rng.randrange(256)
    elif roll < 0.3:
        d = d[:rng.randrange(len(d))]
    if rng.random() < 0.8 and len(d) >= 2:
        d[0:2] = struct.pack('>H', len(d) - 2)
    return bytes(d)


class NamesTest(unittest.TestCase):
    """The names word list (--names-file). Its tests use made-up words: the real list is the
    public instance's own and is not in the repository."""

    def test_a_word_refuses_names_that_have_it_as_a_word(self):
        words, pieces = {'grumble', 'oaf'}, set()
        for name in ('grumble', 'Grumble', 'BigGrumble', 'big_grumble', 'GRUMBLE', 'xX_Grumbl3_Xx',
                     'gr0mbl3'.replace('0', 'u'), 'The Oaf', 'oaf99'):
            self.assertTrue(ss.name_refused(name, words, pieces), name)
        for name in ('grumbles', 'Grumbler', 'loaf', 'Oafish', 'sofa', 'Player 1234'):
            self.assertFalse(ss.name_refused(name, words, pieces), name)

    def test_a_star_word_refuses_names_that_have_it_anywhere(self):
        words, pieces = set(), {ss.squeezed('snarf')}
        for name in ('snarf', 'MegaSnarfer', 'sn4rf', 'S N A R F', 's.n.a.r.f', 'snnaaarrff', 'xSNARFx'):
            self.assertTrue(ss.name_refused(name, words, pieces), name)
        for name in ('snare', 'Narf', 'scarf'):
            self.assertFalse(ss.name_refused(name, words, pieces), name)

    def test_the_file_format(self):
        (words, pieces), bad = ss.parse_names('# a comment\n\ngrumble\n*snarf\n  oaf  \n')
        self.assertEqual((words, pieces, bad), ({'grumble', 'oaf'}, {'snarf'}, []))
        for line in ('Grumble', 'two words', 'x', '*', 'gr*mble', 'caf\u00e9', 'a' * 33):
            self.assertEqual(ss.parse_names(line + '\n')[1], [1], line)

    def test_the_service_refuses_a_listed_name_and_keeps_its_list_when_the_file_goes_wrong(self):
        t = ServiceTest('setUp')
        t.setUp()
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        path = os.path.join(folder.name, 'names')
        logged = []
        names = t.service.names = ss.NameList(path, logged.append)

        def write(text, mode=0o644, stamp=[10 ** 18]):
            with open(path, 'w') as f:
                f.write(text)
            os.chmod(path, mode)
            stamp[0] += 10 ** 9
            os.utime(path, ns=(stamp[0], stamp[0]))
            names.refresh()

        write('grumble\n')
        p = t.player('BigGrumble', hello=False)
        self.assertEqual(p.hello(), bytes([ss.A_NAME]))
        self.assertEqual(t.player('Fine', hello=False).hello()[0], ss.A_WELCOME)
        write('grumble\nNot An Entry\n')  # the whole file waits
        write('', mode=0o666)               # others could write it: not read
        os.unlink(path)
        names.refresh()
        self.assertEqual(t.player('Grumble', hello=False).hello(), bytes([ss.A_NAME]), 'the list read last still counts')
        self.assertTrue(any('not an entry' in line for line in logged))
        self.assertTrue(any('others can write' in line for line in logged))
        self.assertFalse(any('grumble' in line.lower() for line in logged), 'the log names no word and no refused name')


class BanToolTest(unittest.TestCase):
    """tools/ban.py, the one way the ban file is written."""

    def setUp(self):
        sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
        import ban
        self.ban = ban
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = os.path.join(folder.name, 'bans')
        self.wall = DEC_3 + 12 * 3600

    def run_tool(self, *args):
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = self.ban.main([self.path, *args], wall=self.wall)
        return code, out.getvalue()

    def test_add_list_remove_prune(self):
        key = noise.public_bytes(noise.secret_key())
        a, b, c = ss.identity_of(key), '1' * 32, '2' * 32
        self.assertEqual(self.run_tool('add', key.hex(), '--reason', 'framing', '--days', '30')[0], 0)
        self.run_tool('add', b, '--reason', 'name', '--for-good', '--strangers')
        self.run_tool('add', c, '--reason', 'conduct', '--days', '1')
        d = '3' * 32
        self.run_tool('add', d, '--reason', 'name', '--days', '30', '--name')
        out = self.run_tool('list')[1].splitlines()
        self.assertEqual(sorted(out), sorted([
            f'{a} all 2026-12-03 2027-01-03 framing  (31 day(s) left)',  # the public key, as its identity
            f'{b} strangers 2026-12-03 never name  (for good)',
            f'{c} all 2026-12-03 2026-12-05 conduct  (2 day(s) left)',
            f'{d} name 2026-12-03 2027-01-03 name  (31 day(s) left)',
        ]))
        self.assertEqual(self.run_tool('remove', d)[0], 0)
        out.remove(f'{d} name 2026-12-03 2027-01-03 name  (31 day(s) left)')
        self.assertEqual(out, sorted(out), 'by the day added, then the identity')
        # What the tool wrote is what the service reads
        bans = ss.BanList(self.path, lambda text: None)
        self.assertTrue(bans.refresh())
        self.assertEqual(bans.lookup(a, self.wall).scope, 'all')
        self.assertEqual(bans.lookup(b, self.wall).scope, 'strangers')
        self.assertFalse(os.stat(self.path).st_mode & 0o022)
        self.assertFalse(os.path.exists(self.path + '.part'))
        # Changed, not doubled
        self.run_tool('add', a, '--reason', 'conduct', '--days', '2', '--strangers')
        self.assertEqual(sum(a in line for line in self.run_tool('list')[1].splitlines()), 1)
        self.assertEqual(self.run_tool('remove', b), (0, f'removed: {b}\n'))
        self.assertEqual(self.run_tool('remove', b)[0], 1)
        self.wall += 3 * ss.DAY
        self.assertEqual(self.run_tool('list')[1], '', 'both have ended')
        self.assertEqual(len(self.run_tool('list', '--all')[1].splitlines()), 2)
        self.assertEqual(self.run_tool('prune')[1], '2 ended ban(s) taken out, 0 left\n')
        self.assertEqual(self.run_tool('list', '--all')[1], '')

    def test_a_file_with_a_line_that_is_not_a_ban_is_left_alone(self):
        with open(self.path, 'w') as f:
            f.write('this is not a ban\n')
        with self.assertRaises(SystemExit):
            self.run_tool('add', '3' * 32, '--reason', 'framing', '--days', '1')
        with open(self.path) as f:
            self.assertEqual(f.read(), 'this is not a ban\n')

    def test_what_it_refuses(self):
        import contextlib
        import io
        for args in (['add', 'xyz', '--reason', 'framing', '--days', '1'],     # no identity
                     ['add', '4' * 32, '--reason', 'Two words', '--days', '1'],  # no reason
                     ['add', '4' * 32, '--reason', 'framing'],                   # how long?
                     ['add', '4' * 32, '--reason', 'framing', '--days', '0'],
                     ['add', '4' * 32, '--reason', 'framing', '--days', '1', '--for-good']):
            with self.assertRaises(SystemExit, msg=args), contextlib.redirect_stderr(io.StringIO()):
                self.run_tool(*args)
        self.assertFalse(os.path.exists(self.path))


@unittest.skipIf(ss is None, 'needs the cryptography package')
class ReportsToolTest(unittest.TestCase):
    """tools/reports.py, which the people who review reports read them with."""

    def setUp(self):
        import reports
        self.tool = reports
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = os.path.join(folder.name, 'reports')
        self.log = ss.ReportLog(self.path, lambda text: None)
        self.wall = DEC_3 + 12 * 3600

    def add(self, day, accused, reporter, kind='player', **more):
        entry = {'when': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(DEC_3 + day * 86400)), 'kind': kind,
                 'accused': {'identity': accused * 32, 'name': accused.upper() + 'name', 'xuid': '0009000000000001', 'revision': 1},
                 'reporter': {'identity': reporter * 32, 'name': reporter, 'revision': 1}, 'session': 'ae' + '0' * 14}
        entry.update(more)
        self.assertTrue(self.log.add(entry))

    def run_tool(self, *args):
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = self.tool.main([self.path, *args], wall=self.wall)
        return code, out.getvalue()

    def test_summary_list_prune(self):
        self.add(-40, 'a', 'b', note='old')
        self.add(0, 'a', 'c', note='rude name')
        self.add(0, 'a', 'c', note='rude name again')  # one player twice counts once
        self.add(0, 'd', 'b', kind='framing', checked='confirmed', problem='a packet runs past its end', fitted_rule=False,
                 datagram='0011')
        self.add(0, 'e', 'b', note='bad sport')
        self.add(0, 'e', 'b', kind='crash', crash='SIGSEGV at guest 0000000B (lr 8234ABCD), build 7d69b43',
                 met='2026-12-02T23:40:00Z', note='froze at their kickoff')
        with open(self.path, 'a') as f:
            f.write('not a report\n')
        code, out = self.run_tool('summary')
        lines = out.splitlines()
        self.assertEqual(code, 0)
        self.assertTrue(lines[0].startswith('d' * 32 + '  1 report(s) from 1 player(s), 1 confirmed'), 'a confirmed one first')
        self.assertTrue(lines[1].startswith('a' * 32 + '  3 report(s) from 2 player(s), 0 confirmed; names Aname'), lines[1])
        self.assertIn('2 player(s)', self.run_tool('summary')[1])
        self.assertNotIn('2 player(s)', self.run_tool('summary', '--days', '30')[1], 'the old one left out')
        out = self.run_tool('list', '--about', 'aaaa')[1]
        self.assertEqual([l.split(': ', 1)[1] for l in out.splitlines()], ['"old"', '"rude name"', '"rude name again"'])
        self.assertIn('a datagram, confirmed: a packet runs past its end\n      0011', self.run_tool('list', '--about', 'd')[1])
        self.assertTrue(lines[2].startswith('e' * 32 + '  2 report(s) from 1 player(s), 0 confirmed, 1 after a crash;'), lines[2])
        self.assertIn("the reporter's game crashed in their match of 2026-12-02T23:40:00Z: SIGSEGV at guest 0000000B "
                      '(lr 8234ABCD), build 7d69b43; "froze at their kickoff"', self.run_tool('list', '--about', 'e')[1])
        self.assertEqual(self.run_tool('prune', '--days', '30')[1], '1 report(s) older than 30 day(s) taken out, 6 left\n')
        self.assertEqual(os.stat(self.path).st_mode & 0o777, 0o600)
        with open(self.path) as f:
            self.assertIn('not a report', f.read(), 'what is not a report is left for a person')

    def test_prune_keeps_the_files_owner(self):
        # Run as root on a file the service's user owns: the new file must be that user's, or the
        # service can add no report to it. Without root, what prune gives os.fchown is checked.
        self.add(-40, 'a', 'b', note='old')
        self.add(0, 'a', 'c', note='new')
        real = os.fstat
        given = []

        class Owned:  # the file as the service's user's, whoever runs the test
            def __init__(self, st):
                self.st = st

            def __getattr__(self, name):
                return {'st_uid': 61234, 'st_gid': 61235}.get(name, getattr(self.st, name))

        with unittest.mock.patch.object(self.tool.os, 'fstat', side_effect=lambda fd: Owned(real(fd))), \
                unittest.mock.patch.object(self.tool.os, 'fchown', side_effect=lambda fd, uid, gid: given.append((uid, gid))):
            self.assertEqual(self.run_tool('prune', '--days', '30')[1], '1 report(s) older than 30 day(s) taken out, 1 left\n')
        self.assertEqual(given, [(61234, 61235)])

    def test_a_report_added_while_prune_runs_goes_to_the_new_file(self):
        import fcntl
        import threading
        self.add(-40, 'a', 'b', note='old')
        fd = os.open(self.path, os.O_RDWR)
        fcntl.flock(fd, fcntl.LOCK_EX)  # as prune holds it
        done = threading.Event()

        def service():
            self.add(0, 'e', 'b', note='during the prune')
            done.set()

        threading.Thread(target=service).start()
        self.assertFalse(done.wait(0.3), 'the service waits for the lock')
        with open(self.path + '.part', 'w') as f:
            f.write('')
        os.replace(self.path + '.part', self.path)  # prune's new file, in place before the lock goes
        os.close(fd)
        self.assertTrue(done.wait(5))
        with open(self.path) as f:
            self.assertIn('during the prune', f.read())


class KeyFileTest(unittest.TestCase):
    @unittest.skipUnless(os.name == 'posix', 'file modes')
    def test_the_key_file_is_its_owners_only(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, 'key')
            made = ss.load_key(path)
            self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)
            self.assertEqual(noise.public_bytes(ss.load_key(path)), noise.public_bytes(made))
            os.chmod(path, 0o640)
            with self.assertRaises(ValueError):
                ss.load_key(path)


HOOK = 'https://discord.com/api/webhooks/123456789012345678/abcDEF_ghi-JKL'


class ReportNoticeTest(unittest.TestCase):
    """The notices in the moderators' Discord channel (--discord-webhook-file)."""

    def setUp(self):
        self.posted, self.paused, self.logged = [], [], []
        self.replies = []  # what the fake Discord answers, in turn; (204, None) once they are used up

    def post(self, url, body):
        self.posted.append((url, body))
        return self.replies.pop(0) if self.replies else (204, None)

    def notices(self):
        return ss.ReportNotices(HOOK, self.logged.append, '`reports.py FILE list --days 1`', post=self.post,
                                pause=self.paused.append)

    def entry(self, kind='player', name='Rudey', checked='can not be checked'):
        return {'kind': kind, 'checked': checked, 'note': 'my words, which stay on the server',
                'accused': {'identity': 'ab' * 16, 'name': name, 'xuid': '0009000000000001', 'revision': 2},
                'reporter': {'identity': 'cd' * 16, 'name': 'Reporty', 'revision': 2}, 'session': 'ae' * 8}

    def test_only_a_discord_webhook_is_taken(self):
        self.assertEqual(ss.webhook_url(f'  {HOOK}\n'), HOOK)
        self.assertEqual(ss.webhook_url(HOOK.replace('discord.com', 'discordapp.com')), HOOK.replace('discord.com', 'discordapp.com'))
        for bad in ('http://discord.com/api/webhooks/1/x', 'https://discord.com.example.net/api/webhooks/1/x',
                    'https://example.com/api/webhooks/1/x', 'https://discord.com:8443/api/webhooks/1/x',
                    'https://me@discord.com/api/webhooks/1/x', 'https://discord.com/api/webhooks/1/x?wait=true',
                    'https://discord.com/api/webhooks/1/x#y', 'https://discord.com/api/webhooks/x/1',
                    'https://discord.com/api/channels/1/messages', 'https://discord.com:x/api/webhooks/1/x', '', 'not a url'):
            self.assertIsNone(ss.webhook_url(bad), bad)

    def test_the_webhook_file_is_its_owners_only(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        path = os.path.join(folder.name, 'webhook')
        self.assertIsNone(ss.load_webhook(path), 'no file: no notices')
        with open(path, 'w') as f:
            f.write(HOOK + '\n')
        os.chmod(path, 0o644)
        with self.assertRaisesRegex(ValueError, 'chmod 600'):
            ss.load_webhook(path)
        os.chmod(path, 0o440)
        self.assertEqual(ss.load_webhook(path), HOOK, 'as systemd hands a credential to a service')
        os.chmod(path, 0o600)
        self.assertEqual(ss.load_webhook(path), HOOK)
        with open(path, 'w') as f:
            f.write('https://example.com/hook')
        with self.assertRaisesRegex(ValueError, 'no Discord webhook'):
            ss.load_webhook(path)

    def test_a_notice_says_a_report_came_and_whom_it_is_about_and_nothing_more(self):
        n = self.notices()
        n.add(self.entry(name='@everyone'))
        self.assertTrue(n.send(n.message()))
        (url, body), = self.posted
        self.assertEqual(url, HOOK)
        self.assertEqual(body['allowed_mentions'], {'parse': []}, 'a name never pings anyone')
        self.assertEqual(body['content'], "A new report on the session service:\n- a player's own words: about `@everyone` "
                                          '(abababab)\nRead them on the server: `reports.py FILE list --days 1`')
        for private in ('my words', 'Reporty', 'cd' * 4, 'ab' * 5, 'ae' * 8, '0009000000000001'):
            self.assertNotIn(private, body['content'], 'the report itself stays on the server')
        self.assertEqual(ss.discord_text('a`b'), "`a'b`", 'a backquote would end the code span')
        n.add(self.entry('framing', checked='confirmed'))
        n.add(self.entry('framing', checked='passes the framing check here'))
        n.add(self.entry('crash', checked='the two played that match; the crash itself can not be checked'))
        text = n.message()
        self.assertIn("a datagram that broke the game's framing, confirmed", text)
        self.assertIn('not confirmed', text)
        self.assertIn('- after a crash: about `Rudey`', text)
        self.assertIsNone(n.message(), 'nothing waits after a notice')

    def test_many_reports_at_once_make_one_notice_that_counts_them(self):
        n = self.notices()
        for i in range(ss.NOTICE_QUEUE + 7):
            n.add(self.entry(name=f'P{i}'))
        text = n.message()
        self.assertTrue(text.startswith(f'{ss.NOTICE_QUEUE + 7} new reports'), text[:40])
        self.assertEqual(text.count('\n- a player'), ss.NOTICE_MOST)
        self.assertIn(f'\n- and {ss.NOTICE_QUEUE + 7 - ss.NOTICE_MOST} more', text)

    def test_discord_saying_wait_is_waited_for_and_a_failure_said_once(self):
        n = self.notices()
        self.replies = [(429, 2.5), (204, None)]
        self.assertTrue(n.send('x'))
        self.assertEqual((len(self.posted), self.paused), (2, [2.5]))
        self.replies = [(500, None), (None, 'timed out')]
        self.assertFalse(n.send('x'))
        self.assertFalse(n.send('x'))
        self.assertEqual(len([line for line in self.logged if 'did not reach Discord' in line]), 1)
        self.assertTrue(n.send('x'))
        self.assertIn('reach Discord again', self.logged[-1])
        self.replies = [(429, 1000.0)] * 3
        self.paused.clear()
        self.assertFalse(n.send('x'))
        self.assertEqual(self.paused, [60.0, 60.0], 'never long: twice at most, a minute at most')

    def test_the_thread_posts_what_comes_and_the_service_adds_what_it_keeps(self):
        import threading
        posted = threading.Event()
        n = ss.ReportNotices(HOOK, self.logged.append, '', post=lambda url, body: (posted.set(), (204, None))[1],
                             pause=lambda seconds: None)
        test = ServiceTest('test_a_player_report_names_someone_it_played_and_keeps_its_words')
        test.setUp()
        test.service.notices = n
        host, guest, _ = test.pair()
        body = struct.pack('>BQB', ss.REPORT_PLAYER, guest.xuid, 5) + b'rude!'
        self.assertEqual(host.request(ss.OP_REPORT, body)[1][0], ss.REPORT_NOT_KEPT)
        self.assertIsNone(n.message(), 'a report not kept is not announced')
        test.reports_file()
        n.start()
        body = struct.pack('>BQB', ss.REPORT_PLAYER, host.xuid, 5) + b'rude!'
        self.assertEqual(guest.request(ss.OP_REPORT, body)[1][0], ss.REPORT_KEPT)
        self.assertTrue(posted.wait(5), 'the thread posted it')
        test.doCleanups()

    def test_posting_to_a_web_server(self):
        """post_to_discord against a local stand-in for Discord: its status, and the wait it asks for."""
        import http.server
        import threading
        got = []

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                got.append((self.path, self.headers['Content-Type'], self.headers['User-Agent'],
                            json.loads(self.rfile.read(int(self.headers['Content-Length'])))))
                if len(got) == 1:
                    self.send_response(204)
                    self.end_headers()
                else:
                    reply = b'{"retry_after": 1.5}'
                    self.send_response(429)
                    self.send_header('Content-Length', str(len(reply)))
                    self.end_headers()
                    self.wfile.write(reply)

            def log_message(self, *args):
                pass

        server = http.server.HTTPServer(('127.0.0.1', 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        url = f'http://127.0.0.1:{server.server_address[1]}/api/webhooks/1/x'
        self.assertEqual(ss.post_to_discord(url, {'content': 'hi'}), (204, None))
        self.assertEqual(ss.post_to_discord(url, {'content': 'again'}), (429, 1.5))
        self.assertEqual(got[0][:2], ('/api/webhooks/1/x', 'application/json'))
        self.assertTrue(got[0][2].startswith('DiscordBot ('))
        self.assertEqual(got[0][3], {'content': 'hi'})
        server.shutdown()
        server.server_close()  # nothing listens there now
        status, why = ss.post_to_discord(url, {'content': 'gone'})
        self.assertIsNone(status)
        self.assertTrue(why)


class AlertTest(unittest.TestCase):
    """The alerts channel (--alerts-webhook-file): a message when the service starts, and one from
    the unit's stop hook (--alert-stopped) when it stops, saying why."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = folder.name
        self.marker = os.path.join(self.folder, ss.ALERT_MARKER)

    def test_a_start_after_a_run_that_never_stopped_says_so(self):
        self.assertNotIn('never stopped', ss.start_alert(self.marker))
        self.assertTrue(os.path.exists(self.marker), 'the marker stays while the service runs')
        self.assertIn('never stopped: the machine went down', ss.start_alert(self.marker))
        ss.stop_alert(self.marker, {'SERVICE_RESULT': 'success', 'EXIT_CODE': 'exited', 'EXIT_STATUS': '0'})
        self.assertFalse(os.path.exists(self.marker), 'the stop hook takes it away')
        self.assertIn('**up**', ss.start_alert(self.marker))
        self.assertNotIn('never stopped', ss.start_alert(self.marker + '-other'))

    def test_the_stop_says_why(self):
        def why(result, code='', status=''):
            return ss.stop_alert(self.marker, {'SERVICE_RESULT': result, 'EXIT_CODE': code, 'EXIT_STATUS': status})
        self.assertIn('**stopped**: someone stopped or restarted it', why('success', 'exited', '0'))
        self.assertIn('**down**: it stopped with an error (exit status 2)', why('exit-code', 'exited', '2'))
        self.assertIn('it crashed (signal SEGV)', why('core-dump', 'dumped', 'SEGV'))
        self.assertIn('it was killed (signal KILL)', why('signal', 'killed', 'KILL'))
        self.assertIn('too much memory', why('oom-kill', 'killed', 'KILL'))
        self.assertIn('it stopped (resources)', why('resources'))
        self.assertIn('no reason given', ss.stop_alert(self.marker, {}))
        self.assertIn('journalctl -u backbreaker-session', why('exit-code', 'exited', '1'))

    def test_an_alert_is_tried_twice_at_most_and_never_waits_long(self):
        posted, paused = [], []

        def post(url, body):
            posted.append(body)
            return (429, 30.0) if len(posted) == 1 else (204, None)
        self.assertTrue(ss.send_alert(HOOK, 'x', post=post, pause=paused.append))
        self.assertEqual((len(posted), paused), (2, [5.0]))
        self.assertEqual(posted[0]['allowed_mentions'], {'parse': []})
        posted.clear()
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertFalse(ss.send_alert(HOOK, 'x', post=lambda url, body: (posted.append(body), (500, None))[1]))
        self.assertEqual(len(posted), 1, 'not again after an error that is not a wait')
        self.assertIn('did not reach Discord (500)', out.getvalue())

    def run_main(self, *argv, env=None):
        posted = []
        with unittest.mock.patch.object(sys, 'argv', ['session_service.py', *argv]), \
                unittest.mock.patch.object(ss, 'post_to_discord', lambda url, body: (posted.append((url, body)), (204, None))[1]), \
                unittest.mock.patch.dict(os.environ, env or {}), contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as stop:
                ss.main()
        return stop.exception.code, posted

    def test_the_stop_hook_posts_through_the_copy_the_start_kept_and_never_fails(self):
        key = os.path.join(self.folder, 'session_service.key')
        copy = os.path.join(self.folder, ss.ALERT_COPY)
        stop = {'SERVICE_RESULT': 'core-dump', 'EXIT_CODE': 'dumped', 'EXIT_STATUS': 'SEGV'}
        code, posted = self.run_main('--alert-stopped', '--key-file', key, env=stop)
        self.assertEqual((code, posted), (0, []), 'no copy: nothing, and no failure')
        ss.keep_alert_copy(copy, HOOK)
        self.assertEqual(os.stat(copy).st_mode & 0o777, 0o600)
        with open(self.marker, 'w') as f:
            f.write('1\n')
        code, posted = self.run_main('--alert-stopped', '--key-file', key, env=stop)
        self.assertEqual(code, 0)
        (url, body), = posted
        self.assertEqual(url, HOOK)
        self.assertIn('it crashed (signal SEGV)', body['content'])
        self.assertFalse(os.path.exists(self.marker), "the start's marker is taken away")
        os.chmod(copy, 0o666)
        self.assertEqual(self.run_main('--alert-stopped', '--key-file', key, env=stop), (0, []),
                         'a copy others can write is not used, and fails nothing either')
        ss.keep_alert_copy(copy, None)
        self.assertFalse(os.path.exists(copy), 'no credential at the start: no copy, so no alerts')
        ss.keep_alert_copy(copy, None)

    def test_the_alerts_webhook_takes_a_test_message(self):
        hook = os.path.join(self.folder, 'alerts')
        with open(hook, 'w') as f:
            f.write(HOOK)
        os.chmod(hook, 0o600)
        code, posted = self.run_main('--discord-test', '--alerts-webhook-file', hook, '--key-file',
                                     os.path.join(self.folder, 'session_service.key'))
        self.assertEqual(code, 0)
        self.assertIn('its alerts here', posted[0][1]['content'])
        self.assertFalse(os.path.exists(os.path.join(self.folder, ss.ALERT_COPY)), 'a test keeps no copy')


class LoopTest(unittest.TestCase):
    """The service as a process: its loop, which the tests above go around."""

    def test_a_packet_that_makes_the_code_fail_costs_only_itself(self):
        """A bug a packet can reach must not end everyone's match: the loop says so and goes on."""
        import signal
        import subprocess
        import tempfile
        tools = os.path.dirname(os.path.abspath(ss.__file__))
        with tempfile.TemporaryDirectory() as folder:
            code = (f'import sys; sys.path.insert(0, {tools!r})\n'
                    'import session_service as ss\n'
                    'class Failing(ss.Service):\n'
                    '    def handle(self, packet, where):\n'
                    '        if packet == b"boom": raise RuntimeError("as a bug would")\n'
                    '        return super().handle(packet, where)\n'
                    f'sys.argv = ["service", "--port", "0", "--key-file", {os.path.join(folder, "key")!r}]\n'
                    'ss.main(Failing)\n')
            p = subprocess.Popen([sys.executable, '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            try:
                port = int(p.stdout.readline().split(':')[-1].split()[0])
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                    s.settimeout(5)
                    for _ in range(5):
                        s.sendto(b'boom', ('127.0.0.1', port))
                    s.sendto(bytes([ss.HELLO]) + struct.pack('>H', ss.PROTOCOL) + bytes(29), ('127.0.0.1', port))
                    self.assertEqual(s.recv(100)[0], ss.COOKIE, 'it still answers')
            finally:
                p.send_signal(signal.SIGTERM)
                out = p.communicate(timeout=10)[0]
        self.assertIn('a packet made the service fail', out)
        self.assertEqual(out.count('it goes on'), 1, 'said once, not once a packet')
        self.assertIn('stopped (', out)


if __name__ == '__main__':
    unittest.main()
