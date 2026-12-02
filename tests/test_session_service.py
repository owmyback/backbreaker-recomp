#!/usr/bin/env python3
"""tools/session_service.py with made-up clients (no game, no network): a socket that records what
the service sends and a clock the test moves. What the relay must never do is tested here: tell
one player where another is, or pass a packet to or from someone outside the session."""
import os
import socket
import struct
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
import session_service as ss  # noqa: E402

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

    def __init__(self, test, where, name, xuid, game=GAME):
        self.test, self.where, self.name, self.xuid, self.game = test, where, name, xuid, game
        self.seq = 0
        self.vaddr = None

    def send(self, packet):
        self.test.service.handle(packet, self.where)

    def received(self):
        return self.test.wire.take(self.where)

    def hello(self, protocol=ss.PROTOCOL, name=None):
        name = (self.name if name is None else name).encode()
        self.send(struct.pack('>BH16sQB', ss.HELLO, protocol, self.game, self.xuid, len(name)) + name)
        got = self.received()
        if got and got[0][0] == ss.WELCOME:
            _, protocol, self.vaddr = struct.unpack('>BHI', got[0])
        return got

    def request(self, op, body=b'', seq=None):
        """(status, body) of the reply."""
        if seq is None:
            self.seq += 1
            seq = self.seq
        self.send(struct.pack('>BIB', ss.REQUEST, seq, op) + body)
        replies = [p for p in self.received() if p[0] == ss.REPLY]
        self.test.assertEqual(len(replies), 1, 'one reply to a request')
        _, got_seq, status = struct.unpack_from('>BIB', replies[0])
        self.test.assertEqual(got_seq, seq)
        return status, replies[0][6:]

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
        self.send(struct.pack('>BI', ss.DATA, to) + payload)


def parse_results(raw, count):
    out = []
    for _ in range(count):
        sid, key = raw[:8], raw[8:24]
        host, xuid, op, oq, fp, fq, flags, n = struct.unpack_from('>IQBBBBIB', raw, 24)
        contexts = [struct.unpack_from('>II', raw, 45 + i * 8) for i in range(n)]
        out.append({'id': sid, 'key': key, 'host': host, 'xuid': xuid, 'open': (op, oq), 'filled': (fp, fq),
                    'flags': flags, 'contexts': contexts})
        raw = raw[45 + n * 8:]
    assert raw == b'', 'nothing after the last result'
    return out


class ServiceTest(unittest.TestCase):
    def setUp(self):
        self.now = 1000.0
        self.wire = Wire()
        self.service = ss.Service(self.wire, clock=lambda: self.now)
        self.service.log = lambda text: None
        self.count = 0

    def player(self, name, game=GAME, hello=True):
        self.count += 1
        p = Player(self, (f'203.0.113.{self.count}', 40000 + self.count), name, 0x0009000000000000 | self.count, game)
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

    # ---- hello ----
    def test_hello_gives_a_virtual_address(self):
        a, b = self.player('A'), self.player('B')
        for p in (a, b):
            self.assertEqual(p.vaddr >> 24, 10)
            self.assertNotEqual(p.vaddr & 0xFFFFFF, 0)
        self.assertNotEqual(a.vaddr, b.vaddr)
        again = a.hello()  # the welcome was lost: the same address, not a second client
        self.assertEqual(struct.unpack('>BHI', again[0])[2], a.vaddr)
        self.assertEqual(len(self.service.by_where), 2)

    def test_another_protocol_is_refused_and_told_ours(self):
        p = self.player('Old', hello=False)
        got = p.hello(protocol=ss.PROTOCOL + 1)
        self.assertEqual(got, [struct.pack('>BBH', ss.REFUSED, ss.R_PROTOCOL, ss.PROTOCOL)])
        self.assertEqual(len(self.service.by_where), 0)

    def test_names_are_short_printable_ascii(self):
        for name in ('', 'x' * 16, 'bad\nname', 'café'):
            p = self.player('x', hello=False)
            got = p.hello(name=name)
            self.assertTrue(not got or got[0][0] == ss.REFUSED, name)
        self.assertEqual(len(self.service.by_where), 0)

    def test_a_stranger_gets_no_answer(self):
        stranger = self.player('Nobody', hello=False)
        for packet in (struct.pack('>BIB', ss.REQUEST, 1, ss.OP_SEARCH) + bytes(9), bytes([ss.PING]),
                       struct.pack('>BI', ss.DATA, 0x0A000001) + b'x', b'', bytes(2000), bytes([0x77])):
            stranger.send(packet)
        self.assertEqual(self.wire.sent, [])

    def test_a_hello_flood_from_one_address_does_not_fill_the_table(self):
        for port in range(1000):
            self.service.handle(struct.pack('>BH16sQB', ss.HELLO, ss.PROTOCOL, GAME, port, 1) + b'x', ('198.51.100.9', port))
        self.assertLessEqual(len(self.service.by_where), ss.HELLO_RATE * 2)

    def test_the_table_has_a_limit(self):
        for i in range(ss.MAX_CLIENTS + 5):
            self.service.handle(struct.pack('>BH16sQB', ss.HELLO, ss.PROTOCOL, GAME, i, 1) + b'x',
                                (f'198.51.{i // 250}.{i % 250 + 1}', 4000))
        self.assertEqual(len(self.service.by_where), ss.MAX_CLIENTS)
        self.assertEqual(self.wire.sent[-1][1][:2], bytes([ss.REFUSED, ss.R_FULL]))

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

    def test_search_matches_mode_type_and_game(self):
        host = self.player('Hosty')
        host.create()
        guest = self.player('Guesty')
        self.assertEqual(guest.search(mode=1), [])
        self.assertEqual(guest.search(kind=0), [])
        other = self.player('Other', game=OTHER_GAME)
        self.assertEqual(other.search(), [], 'another executable')
        self.assertEqual(len(guest.search()), 1)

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
        self.assertIsNone(self.service.by_where[guest.where].session)
        self.assertEqual(guest.request(ss.OP_LEAVE, sid)[0], ss.OK, 'leaving what is gone is not an error')

    def test_a_silent_client_expires_and_its_session_with_it(self):
        host, guest, sid = self.pair()
        self.now += ss.CLIENT_TIMEOUT - 1
        guest.send(bytes([ss.PING]))
        self.assertEqual(guest.received(), [bytes([ss.PONG])])
        self.now += 2
        self.service.expire()
        self.assertNotIn(host.where, self.service.by_where)
        self.assertNotIn(sid, self.service.sessions)
        self.assertIn(guest.where, self.service.by_where)

    def test_goodbye(self):
        host, guest, sid = self.pair()
        host.send(bytes([ss.BYE]))
        self.assertNotIn(sid, self.service.sessions)
        self.assertNotIn(host.vaddr, self.service.by_vaddr)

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
        self.assertEqual(self.player('Other', game=OTHER_GAME).request(ss.OP_RESOLVE, code)[0], ss.E_NO_SESSION)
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
        second = Player(self, (guesser.where[0], 50000), 'Second', 0x0009000000000999)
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
        self.assertEqual(host.received(), [struct.pack('>BI', ss.DATA_IN, guest.vaddr) + b'join me'])
        host.data(guest.vaddr, bytes(ss.MAX_PAYLOAD))
        self.assertEqual(guest.received(), [struct.pack('>BI', ss.DATA_IN, host.vaddr) + bytes(ss.MAX_PAYLOAD)])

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
        host.send(bytes([ss.DATA, 0x0A]))
        host.send(bytes(ss.MAX_DATAGRAM + 1))
        self.assertEqual(self.wire.sent, [])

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
        """Everything the service sends in a whole exchange, searched for every player's address."""
        kept = []
        send = self.wire.sendto
        self.wire.sendto = lambda packet, where: (kept.append(bytes(packet)), send(packet, where))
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
        self.assertGreater(len(kept), 10)
        for p in (host, guest, looker):
            address = socket.inet_aton(p.where[0])
            for packet in kept:
                self.assertNotIn(address, packet)
                self.assertNotIn(address[::-1], packet)


if __name__ == '__main__':
    unittest.main()
