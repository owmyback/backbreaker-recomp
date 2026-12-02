#!/usr/bin/env python3
"""tools/session_service.py with made-up clients (no game, no network): a socket that records what
the service sends and a clock the test moves. What the relay must never do is tested here: tell
one player where another is, or pass a packet to or from someone outside the session. And what
the encryption must do: nobody without a game's keys is answered, takes its place, or has a
recorded packet of its accepted a second time.

Needs the `cryptography` package, as the service does."""
import json
import os
import socket
import struct
import sys
import tempfile
import unittest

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
            _, self.index, self.vaddr, xuid = struct.unpack('>BIIQ', payload)
            self.test.assertEqual(xuid, self.xuid)
            self.sent, self.window = 0, noise.ReplayWindow()
            if confirm:
                self.packet(ss.PING)
                self.test.assertEqual(self.received(), [(ss.PONG, b'')])
        return payload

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
        self.assertEqual(a.received(), [(ss.PONG, b'')])

    def test_a_game_that_moves_is_followed(self):
        """A router gave the game another port: its next packet says where it is now, because only
        the game could have made it."""
        host, guest, sid = self.pair()
        old = guest.where
        guest.where = ('203.0.113.200', 5555)
        guest.packet(ss.PING)
        self.assertEqual(guest.received(), [(ss.PONG, b'')])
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
            Player(self, (f'198.51.{i // 250}.{i % 250 + 1}', 4000), 'x').hello()
        self.assertEqual(len(self.service.by_index), ss.MAX_CLIENTS)
        self.assertEqual(Player(self, ('192.0.2.1', 4000), 'late').hello(), bytes([ss.A_FULL]))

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
        payload = bytes(range(63))
        self.assertEqual(guest.request(ss.OP_QOS_SET, sid + struct.pack('>H', 63) + payload)[0], ss.E_NOT_HOST)
        self.assertEqual(host.request(ss.OP_QOS_SET, sid + struct.pack('>H', 63) + payload)[0], ss.OK)
        self.assertEqual(self.player('Looker').request(ss.OP_QOS_GET, sid), (ss.OK, struct.pack('>H', 63) + payload))
        big = bytes(ss.MAX_QOS + 1)
        self.assertEqual(host.request(ss.OP_QOS_SET, sid + struct.pack('>H', len(big)) + big)[0], ss.E_BAD_REQUEST)
        self.assertEqual(host.request(ss.OP_QOS_SET, sid + struct.pack('>H', 80) + bytes(10))[0], ss.E_BAD_REQUEST)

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
        guest.packet(ss.PING)
        self.assertEqual(guest.received(), [(ss.PONG, b'')])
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
            self.assertEqual(other.request(ss.OP_RESOLVE, code), (ss.E_OTHER_GAME, GAME))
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
        host.request(ss.OP_QOS_SET, sid + struct.pack('>H', 4) + b'data')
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


@unittest.skipIf(ss is None, 'needs the cryptography package')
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
