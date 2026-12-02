#!/usr/bin/env python3
"""The session service and relay for online play, as a local instance (roadmap phase 12, #223).

    tools/session_service.py [--bind ADDRESS] [--port N] [--verbose]

One UDP socket. A game says hello and gets a virtual address; it then registers, searches and joins
sessions, and sends its match traffic here addressed to another member's virtual address. The
service forwards a packet only between two members of one session, and never tells a game where
another one is: no message carries a real address. docs/online-protocol.md has the format; the
runtime's side is runtime/online/.

This is the instance the LAN proof and the tests run. It has no encryption yet and must not face
the internet as it is (docs/multiplayer.md, "Security").
"""
import argparse
import secrets
import signal
import socket
import struct
import sys
import time

PROTOCOL = 1

# client -> service
HELLO, REQUEST, DATA, PING, BYE = 1, 2, 3, 4, 5
# service -> client
WELCOME, REPLY, DATA_IN, PONG, REFUSED = 0x81, 0x82, 0x83, 0x84, 0x85

# requests
OP_CREATE, OP_JOIN, OP_LEAVE, OP_SEARCH, OP_SEARCH_ID, OP_QOS_SET, OP_QOS_GET = 1, 2, 3, 4, 5, 6, 7
OP_MODIFY, OP_STATE, OP_CODE, OP_RESOLVE = 8, 9, 10, 11
OP_NAMES = {1: 'create', 2: 'join', 3: 'leave', 4: 'search', 5: 'search by id', 6: 'qos set', 7: 'qos get',
            8: 'modify', 9: 'state', 10: 'code', 11: 'resolve'}

# reply status
OK, E_BAD_REQUEST, E_NO_SESSION, E_FULL, E_NOT_MEMBER, E_NOT_HOST, E_LIMIT = 0, 1, 2, 3, 4, 5, 6

# refusal reasons
R_PROTOCOL, R_FULL, R_NAME = 1, 2, 3

MAX_DATAGRAM = 1400       # anything longer is dropped unread
MAX_PAYLOAD = 1300        # match traffic: the game's own datagrams are 1264 bytes at most
MAX_QOS = 512             # the game publishes 63 to 71 bytes
MAX_NAME = 15             # a gamertag
MAX_CLIENTS = 256
MAX_RESULTS = 14          # what the game asks for
MAX_CONTEXTS = 32         # a session's contexts (the game sets 7)
CONTEXT_GAME_TYPE, CONTEXT_GAME_MODE = 0x800A, 0x800B  # ranked or standard; 11v11 or Tackle Alley
CLIENT_TIMEOUT = 20.0     # seconds without a packet: the client is gone, and its sessions with it
DATA_RATE = 240           # match packets a second from one client (the game sends 30 to 60), with
DATA_BURST = 480          # this many allowed at once
REQUEST_RATE = 20         # requests a second from one client
REQUEST_BURST = 60
HELLO_RATE = 5            # hellos a second from one address, so a flood can't fill the table
CODE_ALPHABET = 'ABCDEFGHJKMNPQRSTUVWXYZ23456789'  # no 0/O, 1/I/L
CODE_LENGTH = 6
# Guessing codes: this many wrong ones from one address cost nothing, each one after that makes the
# address wait (2 s, 4 s, ... up to ten minutes) before any code of its is looked at again. An hour
# without a wrong one and it is forgotten. A right code doesn't reset the count: a guesser has one.
CODE_FREE_TRIES = 5
CODE_WAIT, CODE_WAIT_MAX = 2.0, 600.0
CODE_FORGET = 3600.0
MAX_GUESSERS = 4096

# XSESSION_CREATE flags the service looks at
FLAG_HOST = 0x01


class Bucket:
    """A token bucket: `rate` a second, `burst` at once."""

    def __init__(self, rate, burst, now):
        self.rate, self.burst, self.tokens, self.at = rate, burst, float(burst), now

    def take(self, now):
        self.tokens = min(self.burst, self.tokens + (now - self.at) * self.rate)
        self.at = now
        if self.tokens < 1:
            return False
        self.tokens -= 1
        return True


class Client:
    def __init__(self, where, vaddr, xuid, name, game, now):
        self.where = where        # the real (address, port): never sent to anyone
        self.vaddr = vaddr        # what other games see
        self.xuid = xuid
        self.name = name
        self.game = game          # 16 bytes: which executable (two that differ can't play each other)
        self.seen = now
        self.session = None       # the one session it is a member of
        self.last_seq = None      # a repeated request gets the same reply, not a second execution
        self.last_reply = b''
        self.data = Bucket(DATA_RATE, DATA_BURST, now)
        self.requests = Bucket(REQUEST_RATE, REQUEST_BURST, now)


class Session:
    def __init__(self, sid, key, host, flags, public, private, contexts, now):
        self.sid, self.key, self.host = sid, key, host
        self.flags, self.public, self.private = flags, public, private
        # What the host's game set with XUserSetContext before it made the session. A search
        # matches on two of them and returns them all: the joining game takes its own from there.
        self.contexts = contexts
        values = dict(contexts)
        self.mode, self.kind = values.get(CONTEXT_GAME_MODE, 0), values.get(CONTEXT_GAME_TYPE, 0)
        self.members = {host.vaddr: host}
        self.qos = b''
        self.started = False
        self.code = None
        self.created = now

    def open_slots(self):
        """(open public, open private, filled public, filled private); the host's own slot counts.

        A private session has only private slots, a public one only public ones, as the game makes them."""
        filled = len(self.members)
        if self.public:
            fp = min(filled, self.public)
            fq = min(filled - fp, self.private)
        else:
            fq = min(filled, self.private)
            fp = 0
        return self.public - fp, self.private - fq, fp, fq

    def full(self):
        return len(self.members) >= self.public + self.private


class Service:
    def __init__(self, sock, verbose=False, clock=time.monotonic):
        self.sock, self.verbose, self.clock = sock, verbose, clock
        self.by_where = {}   # (address, port) -> Client
        self.by_vaddr = {}   # virtual address -> Client
        self.sessions = {}   # 8-byte id -> Session
        self.codes = {}      # friend code -> Session
        self.hellos = {}     # address -> Bucket
        self.guessers = {}   # address -> [wrong codes, no code looked at before, the last wrong one]
        self.stats = {'relayed': 0, 'dropped': 0, 'bytes': 0, 'largest': 0}

    def log(self, text):
        print(f'[service] {text}', flush=True)

    def debug(self, text):
        if self.verbose:
            self.log(text)

    # ---- clients ----
    def new_vaddr(self):
        while True:
            v = 0x0A000000 | (secrets.randbelow(0xFFFFFE) + 1)  # 10.x.y.z, never .0.0.0
            if v not in self.by_vaddr:
                return v

    def drop_client(self, c, why):
        self.log(f'{c.name} ({vaddr_text(c.vaddr)}) is gone: {why}')
        if c.session:
            self.leave(c, c.session)
        self.by_where.pop(c.where, None)
        self.by_vaddr.pop(c.vaddr, None)

    def expire(self):
        now = self.clock()
        for c in [c for c in self.by_where.values() if now - c.seen > CLIENT_TIMEOUT]:
            self.drop_client(c, f'nothing from it for {CLIENT_TIMEOUT:.0f} s')
        for a in [a for a, b in self.hellos.items() if now - b.at > 60]:
            del self.hellos[a]
        for a in [a for a, g in self.guessers.items() if now - g[2] > CODE_FORGET]:
            del self.guessers[a]

    def wrong_code(self, address, now):
        g = self.guessers.get(address)
        if g is None or now - g[2] > CODE_FORGET:
            if len(self.guessers) >= MAX_GUESSERS:
                del self.guessers[min(self.guessers, key=lambda a: self.guessers[a][2])]
            g = self.guessers[address] = [0, 0.0, now]
        g[0] += 1
        g[2] = now
        if g[0] > CODE_FREE_TRIES:
            wait = min(CODE_WAIT * 2 ** min(g[0] - CODE_FREE_TRIES - 1, 16), CODE_WAIT_MAX)
            g[1] = now + wait
            if g[0] == CODE_FREE_TRIES + 1:
                self.log(f'{g[0]} wrong friend codes from one address: it now waits between tries')

    def leave(self, c, s):
        s.members.pop(c.vaddr, None)
        c.session = None
        if c is s.host or not s.members:
            # The game has no host migration for a player match: the session ends with its host
            for m in s.members.values():
                m.session = None
            self.sessions.pop(s.sid, None)
            if s.code:
                self.codes.pop(s.code, None)
            self.log(f'session {s.sid.hex()} is over ({c.name} left)')
        else:
            self.log(f'{c.name} left session {s.sid.hex()}')

    # ---- packets ----
    def handle(self, packet, where):
        if not packet or len(packet) > MAX_DATAGRAM:
            return
        now = self.clock()
        kind = packet[0]
        c = self.by_where.get(where)
        if kind == HELLO:
            self.hello(packet, where, c, now)
            return
        if c is None:
            return  # not a client: no answer, so the service can't be used to reflect traffic
        c.seen = now
        if kind == DATA:
            self.relay(c, packet, now)
        elif kind == REQUEST:
            self.request(c, packet, now)
        elif kind == PING:
            self.send(c, bytes([PONG]))
        elif kind == BYE:
            self.drop_client(c, 'it said goodbye')

    def send(self, c, packet):
        try:
            self.sock.sendto(packet, c.where)
        except OSError as e:
            self.debug(f'send to {c.name} failed: {e}')

    def hello(self, packet, where, c, now):
        # u8 type, u16 protocol, 16 bytes game, u64 xuid, u8 name length, name
        b = self.hellos.setdefault(where[0], Bucket(HELLO_RATE, HELLO_RATE * 2, now))
        if not b.take(now):
            return
        if len(packet) < 28:
            return
        protocol, = struct.unpack_from('>H', packet, 1)
        if protocol != PROTOCOL:
            self.sock.sendto(struct.pack('>BBH', REFUSED, R_PROTOCOL, PROTOCOL), where)
            return
        game = packet[3:19]
        xuid, n = struct.unpack_from('>QB', packet, 19)
        name = packet[28:28 + n]
        if n == 0 or n > MAX_NAME or len(name) != n or not all(0x20 <= ch < 0x7F for ch in name):
            self.sock.sendto(struct.pack('>BBH', REFUSED, R_NAME, PROTOCOL), where)
            return
        if c is None:
            if len(self.by_where) >= MAX_CLIENTS:
                self.sock.sendto(struct.pack('>BBH', REFUSED, R_FULL, PROTOCOL), where)
                return
            c = Client(where, self.new_vaddr(), xuid, name.decode(), game, now)
            self.by_where[where] = c
            self.by_vaddr[c.vaddr] = c
            self.log(f'{c.name} connected as {vaddr_text(c.vaddr)} (game {game.hex()[:12]}, {len(self.by_where)} online)')
        c.seen = now
        self.send(c, struct.pack('>BHI', WELCOME, PROTOCOL, c.vaddr))

    def relay(self, c, packet, now):
        # u8 type, u32 destination (virtual), payload
        if len(packet) < 5 or len(packet) - 5 > MAX_PAYLOAD or not c.data.take(now):
            self.stats['dropped'] += 1
            return
        dst, = struct.unpack_from('>I', packet, 1)
        s = c.session
        to = s.members.get(dst) if s else None
        if to is None or to is c:
            self.stats['dropped'] += 1  # not in a session, or not to a member of it
            return
        self.stats['relayed'] += 1
        self.stats['bytes'] += len(packet) - 5
        self.stats['largest'] = max(self.stats['largest'], len(packet) - 5)
        self.send(to, struct.pack('>BI', DATA_IN, c.vaddr) + packet[5:])

    def request(self, c, packet, now):
        # u8 type, u32 sequence number, u8 operation, body
        if len(packet) < 6 or not c.requests.take(now):
            return
        seq, op = struct.unpack_from('>IB', packet, 1)
        if seq == c.last_seq:
            self.send(c, c.last_reply)  # our reply was lost: the same one again
            return
        try:
            status, body = self.execute(c, op, packet[6:], now)
        except (struct.error, IndexError):
            status, body = E_BAD_REQUEST, b''
        self.debug(f'{c.name}: {OP_NAMES.get(op, op)} -> {status} ({len(body)} bytes)')
        c.last_seq = seq
        c.last_reply = struct.pack('>BIB', REPLY, seq, status) + body
        self.send(c, c.last_reply)

    def result(self, s):
        """A search result: id, key, the host's virtual address and XUID, the four slot counts, flags,
        then the session's contexts (a count, and for each its id and value)."""
        op, oq, fp, fq = s.open_slots()
        return (s.sid + s.key + struct.pack('>IQBBBBIB', s.host.vaddr, s.host.xuid, op, oq, fp, fq, s.flags, len(s.contexts))
                + b''.join(struct.pack('>II', i, v) for i, v in s.contexts))

    def member_session(self, c, sid):
        s = self.sessions.get(bytes(sid))
        if s is None:
            return None, E_NO_SESSION
        if c.vaddr not in s.members:
            return None, E_NOT_MEMBER
        return s, OK

    def execute(self, c, op, body, now):
        if op == OP_CREATE:
            flags, public, private, n = struct.unpack_from('>IBBB', body)
            if n > MAX_CONTEXTS or len(body) < 7 + n * 8:
                return E_BAD_REQUEST, b''
            contexts = [struct.unpack_from('>II', body, 7 + i * 8) for i in range(n)]
            if c.session:
                self.leave(c, c.session)
            if public + private < 1 or public + private > 16:
                return E_BAD_REQUEST, b''
            if len(self.sessions) >= MAX_CLIENTS:
                return E_LIMIT, b''
            sid = bytes([0xAE]) + secrets.token_bytes(7)  # the first byte as an online peer session's
            while sid in self.sessions:
                sid = bytes([0xAE]) + secrets.token_bytes(7)
            s = Session(sid, secrets.token_bytes(16), c, flags, public, private, contexts, now)
            self.sessions[sid] = s
            c.session = s
            self.log(f'{c.name} hosts session {sid.hex()} (flags {flags:X}, {public} public, {private} private, '
                     f'mode {s.mode}, type {s.kind})')
            return OK, s.sid + s.key

        if op == OP_JOIN:
            s = self.sessions.get(bytes(body[:8]))
            if s is None or len(body) < 8:
                return E_NO_SESSION, b''
            if c.vaddr in s.members:
                return OK, self.result(s)
            if s.host.game != c.game:
                return E_NO_SESSION, b''
            if s.full():
                return E_FULL, b''
            if c.session:
                self.leave(c, c.session)
            s.members[c.vaddr] = c
            c.session = s
            self.log(f'{c.name} joined session {s.sid.hex()} ({len(s.members)} of {s.public + s.private})')
            return OK, self.result(s)

        if op == OP_LEAVE:
            s, status = self.member_session(c, body[:8])
            if s:
                self.leave(c, s)
            return OK, b''  # leaving a session that is gone already is not an error

        if op == OP_SEARCH:
            mode, kind, limit = struct.unpack_from('>IIB', body)
            found = [s for s in self.sessions.values()
                     if s.mode == mode and s.kind == kind and s.host.game == c.game and not s.started
                     and s.open_slots()[0] > 0 and c.vaddr not in s.members]
            found.sort(key=lambda s: s.created)
            found = found[:min(limit, MAX_RESULTS)]
            return OK, bytes([len(found)]) + b''.join(self.result(s) for s in found)

        if op == OP_SEARCH_ID:
            s = self.sessions.get(bytes(body[:8]))
            if s is None or len(body) < 8 or s.host.game != c.game:
                return E_NO_SESSION, b''
            return OK, self.result(s)

        if op == OP_QOS_SET:
            s, status = self.member_session(c, body[:8])
            if not s:
                return status, b''
            if c is not s.host:
                return E_NOT_HOST, b''
            n, = struct.unpack_from('>H', body, 8)
            payload = bytes(body[10:10 + n])
            if n > MAX_QOS or len(payload) != n:
                return E_BAD_REQUEST, b''
            s.qos = payload
            return OK, b''

        if op == OP_QOS_GET:
            s = self.sessions.get(bytes(body[:8]))
            if s is None or len(body) < 8 or s.host.game != c.game:
                return E_NO_SESSION, b''
            return OK, struct.pack('>H', len(s.qos)) + s.qos

        if op == OP_MODIFY:
            s, status = self.member_session(c, body[:8])
            if not s:
                return status, b''
            if c is not s.host:
                return E_NOT_HOST, b''
            flags, public, private = struct.unpack_from('>IBB', body, 8)
            if public + private < len(s.members) or public + private > 16:
                return E_BAD_REQUEST, b''
            s.flags, s.public, s.private = flags, public, private
            return OK, b''

        if op == OP_STATE:
            s, status = self.member_session(c, body[:8])
            if not s:
                return status, b''
            if c is s.host:
                s.started = body[8] != 0
                self.log(f'session {s.sid.hex()} {"started" if s.started else "ended"}')
            return OK, b''

        if op == OP_CODE:
            s, status = self.member_session(c, body[:8])
            if not s:
                return status, b''
            if c is not s.host:
                return E_NOT_HOST, b''
            if not s.code:
                code = ''.join(secrets.choice(CODE_ALPHABET) for _ in range(CODE_LENGTH))
                while code in self.codes:
                    code = ''.join(secrets.choice(CODE_ALPHABET) for _ in range(CODE_LENGTH))
                s.code = code
                self.codes[code] = s
                self.log(f'session {s.sid.hex()} has a friend code')
            return OK, s.code.encode()

        if op == OP_RESOLVE:
            g = self.guessers.get(c.where[0])
            if g and now < g[1]:
                return E_LIMIT, b''  # hit or miss, it isn't told: waiting must not be a way to keep guessing
            code = bytes(body[:CODE_LENGTH]).decode('ascii', 'replace').upper()
            s = self.codes.get(code)
            if s is None or s.host.game != c.game:
                self.wrong_code(c.where[0], now)
                return E_NO_SESSION, b''
            return OK, self.result(s)

        return E_BAD_REQUEST, b''


def vaddr_text(v):
    return '.'.join(str((v >> s) & 0xFF) for s in (24, 16, 8, 0))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--bind', default='127.0.0.1', help='address to listen on (default: this computer only)')
    ap.add_argument('--port', type=int, default=31000)
    ap.add_argument('--verbose', action='store_true', help='log every request')
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.bind, args.port))
    sock.settimeout(1.0)
    service = Service(sock, args.verbose)
    service.log(f'listening on {args.bind}:{sock.getsockname()[1]} (protocol {PROTOCOL}, no encryption: local use only)')
    last_expiry = time.monotonic()
    signal.signal(signal.SIGTERM, signal.default_int_handler)  # stopped by a script: the same goodbye
    try:
        while True:
            try:
                packet, where = sock.recvfrom(2048)
                service.handle(packet, where)
            except socket.timeout:
                pass
            except ConnectionError:
                pass  # Windows reports an earlier send's ICMP error on the next receive
            now = time.monotonic()
            if now - last_expiry >= 1.0:
                service.expire()
                last_expiry = now
    except KeyboardInterrupt:
        st = service.stats
        service.log(f'stopped ({st["relayed"]} packets relayed, {st["bytes"]} bytes, the largest {st["largest"]}; {st["dropped"]} dropped)')


if __name__ == '__main__':
    sys.exit(main())
