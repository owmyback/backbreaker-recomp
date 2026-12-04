#!/usr/bin/env python3
"""The session service and relay for online play, as a local instance (roadmap phase 12, #223).

    tools/session_service.py [--bind ADDRESS] [--port N] [--key-file FILE] [--min-revision N] [--ban-file FILE]
                             [--names-file FILE] [--verbose]

One UDP socket. A game proves its address, then the two do a Noise handshake (tools/online_noise.py):
the game knows this service's public key beforehand, and the service learns the game's. Everything
after that is encrypted and numbered. The game gets a virtual address; it registers, searches and
joins sessions, and sends its match traffic here addressed to another member's virtual address.
The service forwards a packet only between two members of one session, and never tells a game
where another one is: no message carries a real address. docs/online-protocol.md has the format;
the runtime's side is runtime/online/.

Needs the `cryptography` package (pip install cryptography; python3-cryptography on most systems).

This is the instance the tests run and a group's own server. It is not yet what a public service
needs (docs/multiplayer.md, "Security").
"""
import argparse
import calendar
import collections
import hashlib
import hmac
import json
import os
import re
import secrets
import signal
import socket
import struct
import sys
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # its other file, also under python -I
import online_noise as noise  # noqa: E402

PROTOCOL = 3
PROLOGUE = b'backbreaker-recomp online' + struct.pack('>H', PROTOCOL)  # both sides hash it into the handshake

# game -> service, outside the encryption
HELLO, INIT, PACKET = 1, 2, 3
# service -> game, outside the encryption
COOKIE, ANSWER, PACKET_OUT, REFUSED = 0x81, 0x82, 0x83, 0x85
# inside a packet from a game
REQUEST, DATA, PING, BYE, ECHO = 2, 3, 4, 5, 6
# inside a packet to a game
REPLY, DATA_IN, PONG = 1, 2, 3
# the first byte of a handshake's answer
A_WELCOME, A_FULL, A_NAME, A_UPDATE, A_ADDRESS, A_BANNED = 0, 2, 3, 4, 5, 6
# what a welcome's limits byte can say
LIMIT_STRANGERS = 0x01    # kept out of matches with strangers: no search finds anything for it or its sessions
LIMIT_NAME = 0x02         # its name is hidden: others see shown_name() instead (a ban of scope name)
FOR_GOOD = 0xFFFF         # the days left of a ban without an end

# requests
OP_CREATE, OP_JOIN, OP_LEAVE, OP_SEARCH, OP_SEARCH_ID, OP_QOS_SET, OP_QOS_GET = 1, 2, 3, 4, 5, 6, 7
OP_MODIFY, OP_STATE, OP_CODE, OP_RESOLVE, OP_PEER_KEY = 8, 9, 10, 11, 12
OP_NAMES = {1: 'create', 2: 'join', 3: 'leave', 4: 'search', 5: 'search by id', 6: 'qos set', 7: 'qos get',
            8: 'modify', 9: 'state', 10: 'code', 11: 'resolve', 12: 'peer key'}

# reply status
OK, E_BAD_REQUEST, E_NO_SESSION, E_FULL, E_NOT_MEMBER, E_NOT_HOST, E_LIMIT, E_OTHER_GAME = 0, 1, 2, 3, 4, 5, 6, 7

# the reason in REFUSED, the one refusal that is not encrypted: there is no handshake across versions
R_PROTOCOL = 1

HELLO_SIZE = 32           # a hello is padded to this, so the cookie that answers it is the smaller packet
COOKIE_SIZE = 16
COOKIE_EVERY = 30.0       # seconds a cookie key is the current one; the one before it still counts
HEADER_IN = 13            # type, u32 index, u64 counter
HEADER_OUT = 9            # type, u64 counter
PENDING_TIMEOUT = 10.0    # a handshake answered and not yet confirmed by a first packet
MAX_PENDING = 512

MAX_DATAGRAM = 1400       # anything longer is dropped unread
MAX_PAYLOAD = 1300        # match traffic: the game's own datagrams are 1264 bytes at most
MAX_QOS = 512             # the game publishes 63 to 71 bytes
MAX_NAME = 15             # a gamertag
MAX_CLIENTS = 256         # games connected (--max-games)
MAX_PER_ADDRESS = 8       # of them from one address (--max-per-address): one computer can't fill the service
MAX_PENDING_PER_ADDRESS = 4  # handshakes of one address that wait for their first packet
MAX_HELLO_ADDRESSES = 16384  # addresses whose handshakes are being counted
HANDSHAKE_RATE = 100      # handshakes a second from everyone together, with
HANDSHAKE_BURST = 200     # this many at once: a crowd of addresses can't spend the processor the relay needs
REPORT_EVERY = 60.0       # seconds between the log's lines of numbers
MAX_RESULTS = 14          # what the game asks for
RTT_SAMPLES = 8           # round trips to a game that are remembered: the last 16 seconds' worth
RTT_MOST = 30000          # ms: nothing is slower than this and still connected
RTT_UNKNOWN = 0xFFFF      # in a reply: not measured yet
MAX_LISTED = 100          # matches in the "who's hosting" list
LIST_EVERY = 5.0          # seconds between writes of the list
MAX_REPLY = 1290          # a reply's body: with its packet around it, one datagram that needs no fragmenting
MAX_CONTEXTS = 32         # a session's contexts (the game sets 7)
CONTEXT_GAME_TYPE, CONTEXT_GAME_MODE = 0x800A, 0x800B  # ranked or standard; 11v11 or Tackle Alley
CLIENT_TIMEOUT = 20.0     # seconds without a packet: the client is gone, and its sessions with it
DATA_RATE = 240           # match packets a second from one client (the game sends 30 to 60), with
DATA_BURST = 480          # this many allowed at once
REQUEST_RATE = 20         # requests a second from one client
REQUEST_BURST = 60
HELLO_RATE = 5            # handshakes a second from one address (each costs four X25519 operations)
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


QOS_MOST_USERS = 4        # a console signs in four at most
QOS_VALUE_TYPES = (1, 5)  # property types whose value fits the format's 32 bits: int32, float


def qos_payload_ok(payload):
    """True for a QoS payload in the format the game writes and reads (runtime/online/qos_payload.h
    has the same check and its description; #214): every field inside the payload, four users at
    most, int32 and float properties only, and nothing after the last field but the rest of its
    byte. Nothing else comes from a game, so the service keeps nothing else."""
    size = len(payload) * 8
    bits = int.from_bytes(payload, 'big')
    at = 0

    def read(n):
        nonlocal at
        if at + n > size:
            raise ValueError
        v = bits >> (size - at - n) & ((1 << n) - 1)
        at += n
        return v

    try:
        users = read(3)
        read(64 * users)
        for _ in range(read(3)):
            n = read(3)
            users += n
            read(64 * n)
        if users > QOS_MOST_USERS:
            return False
        read(32 + 1 + 3)
        read(64 * read(5))
        for _ in range(read(5)):
            if read(32) >> 28 not in QOS_VALUE_TYPES:
                return False
            read(32)
    except ValueError:
        return False
    return len(payload) > 0 and size - at < 8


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


def xuid_of(static):
    """A game's XUID is made from its public key, by the service and by the game alike, so nobody
    can claim another installation's: the handshake proves the key."""
    return 0x0009000000000000 | int.from_bytes(hashlib.blake2b(b'bb-online xuid' + static, digest_size=6).digest(), 'big')


def shown_name(xuid):
    """What others see in place of a hidden name: "Player" and four digits of the XUID, which the
    game works out the same way (runtime/online/client.cpp), so the two agree without the name being sent."""
    return f'Player {(xuid & 0xFFFFFFFFFFFF) % 10000:04d}'


def identity_of(static):
    """What a ban names a game by: 16 bytes of a hash of its public key, as 32 hexadecimal digits.
    Not the XUID: 48 bits are few enough that someone could make a key whose XUID is another
    player's, and then a ban for what they did would be that player's too."""
    return hashlib.blake2b(b'bb-online identity' + static, digest_size=16).hexdigest()


# ---- the ban list (--ban-file; tools/ban.py writes it) ----
# Mildest first: its name hidden from others (shown_name()); out of matches with strangers; or not
# taken by the service at all
BAN_SCOPES = ('name', 'strangers', 'all')
BAN_REASON = re.compile(r'[a-z][a-z0-9-]{0,23}$')
BAN_IDENTITY = re.compile(r'[0-9a-f]{32}$')
DAY = 86400


class Ban:
    def __init__(self, identity, scope, added, until, reason):
        self.identity, self.scope, self.added, self.until, self.reason = identity, scope, added, until, reason

    def days_left(self, wall):
        """Whole days until it ends, the day it ends counted, or FOR_GOOD; 0 once it has ended."""
        if self.until is None:
            return FOR_GOOD
        return max(0, min(FOR_GOOD - 1, -int((wall - self.until) // DAY)))

    def line(self):
        return ' '.join((self.identity, self.scope, day_text(self.added),
                         'never' if self.until is None else day_text(self.until), self.reason))


def day_text(t):
    return time.strftime('%Y-%m-%d', time.gmtime(t))


def parse_day(text):
    """A day as YYYY-MM-DD, as the Unix time of its start in UTC."""
    return calendar.timegm(time.strptime(text, '%Y-%m-%d'))


def parse_bans(text):
    """The ban file's lines: `IDENTITY SCOPE ADDED UNTIL REASON`, where IDENTITY is identity_of()
    of the game's key, SCOPE is name, strangers or all, ADDED and UNTIL are days (UTC; the ban ends as
    UNTIL begins, or UNTIL is `never`) and REASON one short word. `#` begins a comment line.
    Nothing else: no names, addresses or notes, so the file holds no more about anyone than it
    needs. Returns ({identity: Ban}, [numbers of the lines that are not a ban]); for an identity
    named twice, the later line counts."""
    bans, bad = {}, []
    for n, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        fields = line.split()
        try:
            identity, scope, added, until, reason = fields
            if not BAN_IDENTITY.match(identity) or scope not in BAN_SCOPES or not BAN_REASON.match(reason):
                raise ValueError
            bans[identity] = Ban(identity, scope, parse_day(added), None if until == 'never' else parse_day(until), reason)
        except ValueError:
            bad.append(n)
    return bans, bad


class BanList:
    """The ban file, read again when it changes (checked every second). A file that is gone, can't
    be read, has a line that is not a ban, or that others than its owner can write leaves the list
    as it was: a ban never lapses because the file went wrong."""

    def __init__(self, path, log):
        self.path, self.log = path, log
        self.bans = {}
        self.seen = None  # how the file looked when last read: see refresh()

    def refresh(self):
        """Reads the file if it changed. True when the list did."""
        try:
            st = os.stat(self.path)
        except FileNotFoundError:
            if self.seen != 'missing':
                if self.seen is not None:
                    self.log('the ban file is gone: the bans read from it before stay')
                self.seen = 'missing'
            return False
        except OSError as e:
            self.log(f'the ban file can not be looked at ({e.strerror}): the bans stay as they were')
            return False
        # The change time and mode too: a chmod that puts the file right changes nothing else
        stamp = (st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns, st.st_mode)
        if stamp == self.seen:
            return False
        self.seen = stamp
        if os.name == 'posix' and st.st_mode & 0o022:
            self.log('others can write the ban file (chmod go-w): it is not read, the bans stay as they were')
            return False
        try:
            with open(self.path, encoding='ascii') as f:
                bans, bad = parse_bans(f.read())
        except (OSError, UnicodeDecodeError) as e:
            self.log(f'the ban file can not be read ({e}): the bans stay as they were')
            return False
        if bad:
            # Taking the rest would lift whatever ban the bad line was: the whole file waits
            self.log(f'line(s) {", ".join(map(str, bad[:10]))} of the ban file are not a ban: '
                     'the file is not taken until they are put right, the bans stay as they were')
            return False
        self.bans = bans
        self.log(f'{len(bans)} ban(s) read')
        return True

    def lookup(self, identity, wall):
        """The ban in force for an identity, or None."""
        b = self.bans.get(identity)
        return b if b and b.days_left(wall) > 0 else None


# ---- the names word list (--names-file) ----
LEET = str.maketrans('0134578@$!|', 'oieastbasii')


def name_words(name):
    """The words of a name as the list is held up against them: digits and signs that stand for
    letters read as those letters, then split where a letter is followed by anything else and
    where a lowercase letter is followed by a capital ("BigJerk" is "big" and "jerk"); lowercase."""
    text = name.translate(LEET)
    return [w.lower() for w in re.findall(r'[A-Z]?[a-z]+|[A-Z]+(?![a-z])', text)]


def squeezed(text):
    """Only the letters, lowercase, and a letter that repeats counted once: what a `*` entry is
    looked for in, so "B a d d d" and "b.a.d" are both "bad"."""
    out = ''
    for ch in text.translate(LEET).lower():
        if 'a' <= ch <= 'z' and not out.endswith(ch):
            out += ch
    return out


def parse_names(text):
    """The word list's lines: a word, which refuses a name that has it as one of its words
    (name_words), or `*` and a word, which refuses a name that has it anywhere among its letters
    (squeezed): for words no innocent one contains. Lowercase letters only; `#` begins a comment line.
    Returns ((words, pieces), [numbers of the lines that are neither])."""
    words, pieces, bad = set(), set(), []
    for n, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        entry = line[1:] if line.startswith('*') else line
        if not re.fullmatch(r'[a-z]{2,32}', entry):
            bad.append(n)
        elif line.startswith('*'):
            pieces.add(squeezed(entry))
        else:
            words.add(entry)
    return (words, pieces), bad


def name_refused(name, words, pieces):
    return bool(words.intersection(name_words(name))) or any(p in squeezed(name) for p in pieces)


class NameList:
    """The names word list, read again when it changes (checked every second), with the ban list's
    rules: a file that is gone, can't be read, has a line that is no entry, or that others than its
    owner can write leaves the list as it was. It is checked when a game connects: a name added
    later is hidden with a ban of scope name instead."""

    def __init__(self, path, log):
        self.path, self.log = path, log
        self.words, self.pieces = set(), set()
        self.seen = None

    def refresh(self):
        try:
            st = os.stat(self.path)
        except FileNotFoundError:
            if self.seen != 'missing':
                if self.seen is not None:
                    self.log('the names word list is gone: the words read from it before stay')
                self.seen = 'missing'
            return False
        except OSError as e:
            self.log(f'the names word list can not be looked at ({e.strerror}): it stays as it was')
            return False
        stamp = (st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns, st.st_mode)
        if stamp == self.seen:
            return False
        self.seen = stamp
        if os.name == 'posix' and st.st_mode & 0o022:
            self.log('others can write the names word list (chmod go-w): it is not read, it stays as it was')
            return False
        try:
            with open(self.path, encoding='ascii') as f:
                (words, pieces), bad = parse_names(f.read())
        except (OSError, UnicodeDecodeError) as e:
            self.log(f'the names word list can not be read ({e}): it stays as it was')
            return False
        if bad:
            self.log(f'line(s) {", ".join(map(str, bad[:10]))} of the names word list are not an entry: '
                     'the file is not taken until they are put right, the list stays as it was')
            return False
        self.words, self.pieces = words, pieces
        self.log(f'names word list read: {len(words)} word(s), {len(pieces)} anywhere in a name')
        return True

    def refuses(self, name):
        return name_refused(name, self.words, self.pieces)


class Pending:
    """A handshake this service answered. It becomes a client with the first packet that its key opens."""

    def __init__(self, where, vaddr, static, match_key, name, game, revision, key_in, key_out, now):
        self.where, self.vaddr, self.static, self.match_key = where, vaddr, static, match_key
        self.name, self.game, self.revision = name, game, revision
        self.key_in, self.key_out, self.at = key_in, key_out, now
        self.kept = False         # out of matches with strangers (a ban, scope strangers)
        self.hidden = False       # its name hidden (a ban, scope name)


class Client:
    def __init__(self, index, p, where, now):
        self.index = index        # what its packets name it by; the address they come from may change
        self.where = where        # the real (address, port): never sent to anyone
        self.vaddr = p.vaddr      # what other games see
        self.static = p.static    # its public key, proven by the handshake
        self.match_key = p.match_key  # its public key for the players' own encryption, for this connection
        self.xuid = xuid_of(p.static)
        self.name = p.name
        self.game = p.game        # 16 bytes: which executable (two that differ can't play each other)
        self.revision = p.revision  # of its online code (runtime/online/online.h, kRevision)
        self.key_in, self.key_out = p.key_in, p.key_out
        self.sent = 0             # the number of the next packet to it
        self.window = noise.ReplayWindow()
        self.seen = now
        self.session = None       # the one session it is a member of
        self.last_seq = None      # a repeated request gets the same reply, not a second execution
        self.last_reply = b''
        self.data = Bucket(DATA_RATE, DATA_BURST, now)
        self.requests = Bucket(REQUEST_RATE, REQUEST_BURST, now)
        self.probe = None         # (token, when): what the latest pong carried, until its echo comes
        self.rtt = collections.deque(maxlen=RTT_SAMPLES)  # ms, the service to this game and back
        self.identity = identity_of(p.static)
        self.kept = p.kept        # out of matches with strangers: it finds nobody, and nobody finds its sessions
        self.hidden = p.hidden    # its name hidden: others see shown_name()

    @property
    def shown(self):
        """The name others see. The log keeps the one it gave, for whoever reviews a report."""
        return shown_name(self.xuid) if self.hidden else self.name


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
    def __init__(self, sock, key, verbose=False, clock=time.monotonic, min_revision=0, matchmaking=True, list_file=None,
                 max_games=MAX_CLIENTS, max_per_address=MAX_PER_ADDRESS, bans=None, wall=time.time, names=None):
        self.sock, self.verbose, self.clock = sock, verbose, clock
        self.wall = wall     # days, for the bans: the other clock only measures time
        self.bans = bans     # BanList, or None for none
        self.names = names   # NameList, or None for no word list
        self.bans_at = None  # when the connected games were last held up against the list
        self.max_games, self.max_per_address = max_games, max_per_address
        # Off: no search finds anything and the list is empty, so nobody meets a stranger. Friend
        # codes go on working. The switch for the day a hole in the game's own network code is
        # known and not yet fixed (docs/multiplayer.md, "Security").
        self.matchmaking = matchmaking
        self.list_file, self.listed_at = list_file, None
        self.key = key       # this service's secret key; games are given the public one beforehand
        self.min_revision = min_revision  # a game whose online code is older is told to update (a hole known in it)
        self.cookie_keys = [secrets.token_bytes(32), secrets.token_bytes(32)]  # current, previous
        self.cookie_at = clock()
        self.by_index = {}   # packet index -> Client
        self.by_where = {}   # (address, port) -> Client
        self.by_static = {}  # public key -> Client
        self.by_vaddr = {}   # virtual address -> Client
        self.pending = {}    # packet index -> Pending
        self.sessions = {}   # 8-byte id -> Session
        self.codes = {}      # friend code -> Session
        self.hellos = {}     # address -> Bucket
        self.guessers = {}   # address -> [wrong codes, no code looked at before, the last wrong one]
        self.handshakes = Bucket(HANDSHAKE_RATE, HANDSHAKE_BURST, clock())
        self.stats = {'relayed': 0, 'dropped': 0, 'bytes': 0, 'largest': 0,
                      'hellos': 0,     # cookies given
                      'welcomed': 0,   # handshakes answered with a welcome
                      'refused': 0,    # handshakes answered with a refusal (full, name, update, address, banned)
                      'ignored': 0,    # handshakes not answered: over a rate or a limit
                      'strange': 0,    # packets that named no game, did not open, or came twice
                      'limited': 0}    # requests over a game's rate
        self.reported, self.reported_at = dict(self.stats), clock()

    def log(self, text):
        print(f'[service] {text}', flush=True)

    def debug(self, text):
        if self.verbose:
            self.log(text)

    # ---- clients ----
    def new_vaddr(self):
        while True:
            v = 0x0A000000 | (secrets.randbelow(0xFFFFFE) + 1)  # 10.x.y.z, never .0.0.0
            if v not in self.by_vaddr and all(p.vaddr != v for p in self.pending.values()):
                return v

    def new_index(self):
        while True:
            i = secrets.randbits(32)
            if i and i not in self.by_index and i not in self.pending:
                return i

    def drop_client(self, c, why):
        self.log(f'{c.name} ({vaddr_text(c.vaddr)}) is gone: {why}')
        if c.session:
            self.leave(c, c.session)
        self.by_index.pop(c.index, None)
        if self.by_where.get(c.where) is c:
            del self.by_where[c.where]
        self.by_static.pop(c.static, None)
        self.by_vaddr.pop(c.vaddr, None)

    def listing(self, wall):
        """The "who's hosting" list, for people who are not in the game: the public matches that
        can be joined, oldest first. A host's name, how long it has been hosting and its friend
        code; never an address, an XUID, a session's id or key, and nothing of a private match
        or of one that has started beyond their number."""
        now = self.clock()
        matches, playing = [], 0
        for s in sorted(self.sessions.values(), key=lambda s: s.created):
            op, oq, fp, fq = s.open_slots()
            if s.started:
                playing += 1
            elif self.matchmaking and not s.host.kept and op > 0 and len(matches) < MAX_LISTED:
                matches.append({'host': s.host.shown, 'ranked': s.kind == 0, 'players': fp + fq, 'slots': s.public + s.private,
                                'minutes': int((now - s.created) // 60), 'code': s.code or ''})
        return {'updated': int(wall), 'protocol': PROTOCOL, 'matchmaking': self.matchmaking, 'online': len(self.by_index),
                'playing': playing, 'matches': matches}

    def publish(self, wall=None):
        """Writes the list to --list-file, whole or not at all (a web server serves the file: the
        service itself listens to nothing but its UDP socket)."""
        now = self.clock()
        if not self.list_file or (self.listed_at is not None and now - self.listed_at < LIST_EVERY):
            return
        self.listed_at = now
        text = json.dumps(self.listing(time.time() if wall is None else wall), separators=(',', ':'))
        part = self.list_file + '.part'
        # Never through a link someone put where the part file goes
        fd = os.open(part, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | getattr(os, 'O_NOFOLLOW', 0), 0o644)
        with os.fdopen(fd, 'w', encoding='ascii') as f:
            f.write(text)
        os.replace(part, self.list_file)

    def report(self):
        """One line of numbers a minute, when there was anything to count: what a person watching
        the service reads, and where a flood shows. No names and no addresses."""
        now = self.clock()
        if now - self.reported_at < REPORT_EVERY:
            return
        since = {k: v - self.reported[k] for k, v in self.stats.items() if k != 'largest'}
        self.reported, self.reported_at = dict(self.stats), now
        if not any(since.values()) and not self.by_index:
            return
        self.log(f'{len(self.by_index)} online, {len(self.sessions)} sessions ({sum(s.started for s in self.sessions.values())} playing); '
                 f'in the last minute: {since["hellos"]} hellos, {since["welcomed"]} welcomed, {since["refused"]} refused, '
                 f'{since["ignored"]} handshakes ignored; {since["relayed"]} packets relayed, {since["dropped"]} dropped, '
                 f'{since["strange"]} strange, {since["limited"]} requests over the rate')

    def expire(self):
        now = self.clock()
        for c in [c for c in self.by_index.values() if now - c.seen > CLIENT_TIMEOUT]:
            self.drop_client(c, f'nothing from it for {CLIENT_TIMEOUT:.0f} s')
        for i in [i for i, p in self.pending.items() if now - p.at > PENDING_TIMEOUT]:
            del self.pending[i]
        for a in [a for a, b in self.hellos.items() if now - b.at > 60]:
            del self.hellos[a]
        for a in [a for a, g in self.guessers.items() if now - g[2] > CODE_FORGET]:
            del self.guessers[a]

    def check_bans(self):
        """Reads the ban file again if it changed, and holds the connected games up against the
        list when it did, and once a minute anyway (a ban that ended lets its game back to
        strangers). A game banned altogether is dropped: when it tries again it is told why."""
        if not self.bans:
            return
        now = self.clock()
        if not self.bans.refresh() and self.bans_at is not None and now - self.bans_at < 60:
            return
        self.bans_at = now
        wall = self.wall()
        for c in list(self.by_index.values()):
            ban = self.bans.lookup(c.identity, wall)
            if ban and ban.scope == 'all':
                self.drop_client(c, 'banned')
            else:
                # At once for everyone else; its own player is told at its next connection
                c.kept, c.hidden = bool(ban and ban.scope == 'strangers'), bool(ban and ban.scope == 'name')
        for i, p in list(self.pending.items()):
            ban = self.bans.lookup(identity_of(p.static), wall)
            if (ban and ban.scope == 'all') or (bool(ban and ban.scope == 'strangers'), bool(ban and ban.scope == 'name')) != (p.kept, p.hidden):
                del self.pending[i]  # its welcome said otherwise: when it tries again it is told this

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
        if kind == PACKET:
            self.packet(packet, where, now)
        elif kind == HELLO:
            self.hello(packet, where, now)
        elif kind == INIT:
            self.init(packet, where, now)

    def packet(self, packet, where, now):
        # u8 type, u32 index, u64 counter, then the sealed kind and body; the header is authenticated with them
        if len(packet) < HEADER_IN + 1 + noise.TAG_SIZE:
            return
        index, counter = struct.unpack_from('>IQ', packet, 1)
        c = self.by_index.get(index)
        p = None if c else self.pending.get(index)
        if c is None and p is None:
            self.stats['strange'] += 1
            return  # not a client: no answer, so the service can't be used to reflect traffic
        if c and not c.window.fresh(counter):
            self.stats['strange'] += 1
            return  # a packet sent again by someone who recorded it, or one too old to tell
        try:
            plain = noise.open_(c.key_in if c else p.key_in, counter, packet[:HEADER_IN], packet[HEADER_IN:])
        except noise.Refused:
            self.stats['strange'] += 1
            return
        if c is None:
            c = self.confirm(index, p, where, now)
        c.window.take(counter)
        if c.where != where:
            # The same game from another address or port (its router gave it a new one). Only a
            # packet its key opened gets here, so nobody can move a game's traffic to themselves.
            if self.by_where.get(c.where) is c:
                del self.by_where[c.where]
            c.where = where
            self.by_where[where] = c
        c.seen = now
        kind, body = plain[0], plain[1:]
        if kind == DATA:
            self.relay(c, body, now)
        elif kind == REQUEST:
            self.request(c, body, now)
        elif kind == PING:
            # The pong carries a token the game sends straight back: the time until then is the
            # round trip to that game, measured here. A game can make itself look slower and not
            # faster: it cannot know the token before the pong has reached it.
            c.probe = (secrets.token_bytes(4), now)
            self.send(c, PONG, c.probe[0])
        elif kind == ECHO:
            if c.probe and hmac.compare_digest(bytes(body), c.probe[0]):
                c.rtt.append(min(int((now - c.probe[1]) * 1000 + 0.5), RTT_MOST))
                c.probe = None  # once
        elif kind == BYE:
            self.drop_client(c, 'it said goodbye')

    def confirm(self, index, p, where, now):
        """The first packet a handshake's key opened: the game has the keys, so it is the holder of
        its static key, and it is where the answer went."""
        del self.pending[index]
        known = self.by_static.get(p.static)
        if known:
            # The same installation again (it was started again, or lost us for a while): it
            # knows nothing of the session the old connection was in, so that one ends here
            self.drop_client(known, 'it connected again')
        for i in [i for i, q in self.pending.items() if q.static == p.static]:
            del self.pending[i]
        c = Client(index, p, where, now)
        self.by_index[index] = c
        self.by_where[where] = c
        self.by_static[c.static] = c
        self.by_vaddr[c.vaddr] = c
        # The identity is what a ban names (ban.py), so a moderator can go from this line to one
        self.log(f'{c.name} connected as {vaddr_text(c.vaddr)} (identity {c.identity}, game {c.game.hex()}, '
                 f'revision {c.revision}, {len(self.by_index)} online)')
        return c

    def send(self, c, kind, body=b''):
        header = struct.pack('>BQ', PACKET_OUT, c.sent)
        sealed = noise.seal(c.key_out, c.sent, header, bytes([kind]) + body)
        c.sent += 1
        try:
            self.sock.sendto(header + sealed, c.where)
        except OSError as e:
            self.debug(f'send to {c.name} failed: {e}')

    def round_trip(self, c):
        """(fastest, median) of the round trips measured to this game lately, in ms, or None
        before the first."""
        if not c.rtt:
            return None
        ordered = sorted(c.rtt)
        return ordered[0], ordered[len(ordered) // 2]

    def between(self, a, b):
        """(fastest, median) round trip between two games, in ms: everything between them goes
        through here, so it is one game's and the other's added up. RTT_UNKNOWN before both
        have been measured."""
        ra, rb = self.round_trip(a), self.round_trip(b)
        if ra is None or rb is None:
            return RTT_UNKNOWN, RTT_UNKNOWN
        return min(ra[0] + rb[0], RTT_UNKNOWN - 1), min(ra[1] + rb[1], RTT_UNKNOWN - 1)

    def cookie(self, where, key):
        return hashlib.blake2b(f'{where[0]}|{where[1]}'.encode(), key=key, digest_size=COOKIE_SIZE).digest()

    def hello(self, packet, where, now):
        # u8 type, u16 protocol, zeros up to HELLO_SIZE. Answered with a cookie: a keyed hash of
        # the sender's address that only this service can make, and that the handshake must
        # bring back. So a handshake (which costs this service four X25519 operations and a table
        # entry) is only ever started for an address that can be reached, and nothing is kept here
        # for a hello: a flood of them from made-up addresses costs one hash each.
        if len(packet) < HELLO_SIZE:
            return
        protocol, = struct.unpack_from('>H', packet, 1)
        if protocol != PROTOCOL:
            self.sock.sendto(struct.pack('>BBH', REFUSED, R_PROTOCOL, PROTOCOL), where)
            return
        if now - self.cookie_at >= COOKIE_EVERY:
            self.cookie_keys = [secrets.token_bytes(32), self.cookie_keys[0]]
            self.cookie_at = now
        self.stats['hellos'] += 1
        self.sock.sendto(bytes([COOKIE]) + self.cookie(where, self.cookie_keys[0]), where)

    def init(self, packet, where, now):
        # u8 type, u16 protocol, the cookie, then the handshake's first message. Its payload:
        # u16 revision, 16 bytes game, 32 bytes match key, u8 name length, name
        at = 3 + COOKIE_SIZE
        if len(packet) < at + 96 + 51 or struct.unpack_from('>H', packet, 1)[0] != PROTOCOL:
            return
        cookie = bytes(packet[3:at])
        if not any(secrets.compare_digest(cookie, self.cookie(where, k)) for k in self.cookie_keys):
            return
        # From here on the address is a real one (the cookie came back from it), and everything
        # below costs: four X25519 operations and a place in a table. Each limit is checked
        # before that work is done, and what is over one gets no answer.
        b = self.hellos.get(where[0])
        if b is None:
            if len(self.hellos) >= MAX_HELLO_ADDRESSES:
                self.stats['ignored'] += 1
                return
            b = self.hellos[where[0]] = Bucket(HELLO_RATE, HELLO_RATE * 2, now)
        if (not b.take(now) or not self.handshakes.take(now) or len(self.pending) >= MAX_PENDING
                or sum(p.where[0] == where[0] for p in self.pending.values()) >= MAX_PENDING_PER_ADDRESS):
            self.stats['ignored'] += 1
            return
        responder = noise.Responder(self.key, PROLOGUE)
        try:
            payload = responder.read(packet[at:])
        except noise.Refused:
            return
        revision, game, match_key, n = struct.unpack_from('>H', payload)[0], payload[2:18], payload[18:50], payload[50]
        name = payload[51:]
        static = responder.remote_static
        ban = self.bans.lookup(identity_of(static), self.wall()) if self.bans else None
        refusal = None
        if (len(name) != n or n == 0 or n > MAX_NAME or not all(0x20 <= ch < 0x7F for ch in name)
                or (self.names and self.names.refuses(name.decode()))):
            refusal = bytes([A_NAME])
        elif ban and ban.scope == 'all':
            refusal = struct.pack('>BH', A_BANNED, ban.days_left(self.wall()))
        elif revision < self.min_revision:
            refusal = struct.pack('>BH', A_UPDATE, self.min_revision)
        elif static not in self.by_static and len(self.by_index) >= self.max_games:
            refusal = bytes([A_FULL])
        elif static not in self.by_static and sum(c.where[0] == where[0] for c in self.by_index.values()) >= self.max_per_address:
            refusal = bytes([A_ADDRESS])
        if refusal:
            self.stats['refused'] += 1
            # Encrypted like a welcome: only the holder of this service's key can refuse a game
            self.sock.sendto(bytes([ANSWER]) + responder.write(refusal)[0], where)
            return
        index, vaddr = self.new_index(), self.new_vaddr()
        # The welcome ends with what the game is kept from and for how many more days, so that
        # its player is told
        limits = LIMIT_STRANGERS if ban and ban.scope == 'strangers' else LIMIT_NAME if ban and ban.scope == 'name' else 0
        days = ban.days_left(self.wall()) if ban else 0
        answer, key_in, key_out = responder.write(struct.pack('>BIIQBH', A_WELCOME, index, vaddr, xuid_of(static), limits, days))
        self.pending[index] = Pending(where, vaddr, static, match_key, name.decode(), game, revision, key_in, key_out, now)
        self.pending[index].kept = bool(ban and ban.scope == 'strangers')
        self.pending[index].hidden = bool(ban and ban.scope == 'name')
        self.stats['welcomed'] += 1
        self.sock.sendto(bytes([ANSWER]) + answer, where)

    def relay(self, c, body, now):
        # u32 destination (virtual), payload
        if len(body) < 4 or len(body) - 4 > MAX_PAYLOAD or not c.data.take(now):
            self.stats['dropped'] += 1
            return
        dst, = struct.unpack_from('>I', body)
        s = c.session
        to = s.members.get(dst) if s else None
        if to is None or to is c:
            self.stats['dropped'] += 1  # not in a session, or not to a member of it
            return
        self.stats['relayed'] += 1
        self.stats['bytes'] += len(body) - 4
        self.stats['largest'] = max(self.stats['largest'], len(body) - 4)
        self.send(to, DATA_IN, struct.pack('>I', c.vaddr) + body[4:])

    def request(self, c, packet, now):
        # u32 sequence number, u8 operation, body
        if len(packet) < 5:
            return
        if not c.requests.take(now):
            self.stats['limited'] += 1
            return
        seq, op = struct.unpack_from('>IB', packet)
        if seq == c.last_seq:
            self.send(c, REPLY, c.last_reply)  # our reply was lost: the same one again, under a new number
            return
        try:
            status, body = self.execute(c, op, packet[5:], now)
        except (struct.error, IndexError):
            status, body = E_BAD_REQUEST, b''
        self.debug(f'{c.name}: {OP_NAMES.get(op, op)} -> {status} ({len(body)} bytes)')
        c.last_seq = seq
        c.last_reply = struct.pack('>IB', seq, status) + body
        self.send(c, REPLY, c.last_reply)

    def result(self, s):
        """A search result: id, key, the host's virtual address and XUID, the four slot counts, flags,
        then the session's contexts (a count, and for each its id and value), then the host's name
        (its length, and the name)."""
        op, oq, fp, fq = s.open_slots()
        name = s.host.shown.encode()
        return (s.sid + s.key + struct.pack('>IQBBBBIB', s.host.vaddr, s.host.xuid, op, oq, fp, fq, s.flags, len(s.contexts))
                + b''.join(struct.pack('>II', i, v) for i, v in s.contexts) + bytes([len(name)]) + name)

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
            if len(self.sessions) >= self.max_games:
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
                     if self.matchmaking and not c.kept and not s.host.kept
                     and s.mode == mode and s.kind == kind and s.host.game == c.game and not s.started
                     and s.open_slots()[0] > 0 and c.vaddr not in s.members]
            found.sort(key=lambda s: s.created)
            results = []
            for s in found[:min(limit, MAX_RESULTS)]:
                r = self.result(s)
                if 1 + sum(map(len, results)) + len(r) > MAX_REPLY:
                    break  # the oldest sessions that fit: a game joins one of them, and the rest are found next time
                results.append(r)
            return OK, bytes([len(results)]) + b''.join(results)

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
            if n > MAX_QOS or len(payload) != n or not qos_payload_ok(payload):
                return E_BAD_REQUEST, b''
            s.qos = payload
            return OK, b''

        if op == OP_QOS_GET:
            s = self.sessions.get(bytes(body[:8]))
            if s is None or len(body) < 8 or s.host.game != c.game:
                return E_NO_SESSION, b''
            return OK, struct.pack('>H', len(s.qos)) + s.qos + struct.pack('>HH', *self.between(c, s.host))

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
            if s is None:
                self.wrong_code(c.where[0], now)
                return E_NO_SESSION, b''
            if s.host.game != c.game:
                # The code is right and the two games are not the same one: the asker is told
                # the host's tag, so that its game can say which part differs
                return E_OTHER_GAME, s.host.game
            return OK, self.result(s)

        if op == OP_PEER_KEY:
            # u32 a member of the asker's session -> the public key that member's game made for
            # this connection. The two games make their own keys from it (runtime/online/noise.h),
            # and what is relayed between them after that is sealed with keys this service doesn't have.
            other, = struct.unpack_from('>I', body)
            s = c.session
            to = s.members.get(other) if s else None
            if to is None or to is c:
                return E_NOT_MEMBER, b''
            return OK, to.match_key

        return E_BAD_REQUEST, b''


def vaddr_text(v):
    return '.'.join(str((v >> s) & 0xFF) for s in (24, 16, 8, 0))


def load_key(path):
    """This service's secret key, 32 bytes as hexadecimal, made on the first run. Whoever has the
    file can pass for the service, so it is readable by its owner only."""
    try:
        with open(path) as f:
            if os.name == 'posix' and os.fstat(f.fileno()).st_mode & 0o077:
                raise ValueError('others can read it (chmod 600)')
            return noise.secret_key(bytes.fromhex(f.read().strip()))
    except FileNotFoundError:
        key = noise.secret_key()
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, 'w') as f:
            f.write(noise.secret_bytes(key).hex() + '\n')
        return key


def main(service_class=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--bind', default='127.0.0.1', help='address to listen on (default: this computer only)')
    ap.add_argument('--port', type=int, default=31000)
    ap.add_argument('--key-file', default='session_service.key',
                    help="this service's secret key; made on the first run (default: session_service.key in the current folder)")
    ap.add_argument('--min-revision', type=int, default=0,
                    help="games whose online code is older than this revision (kRevision in runtime/online/online.h) are told to update")
    ap.add_argument('--list-file', metavar='FILE',
                    help='write the "who\'s hosting" list there as JSON every few seconds, for a web server to serve '
                         '(tools/hosting_page); the public matches only, no addresses')
    ap.add_argument('--no-matchmaking', action='store_true',
                    help='no search finds a match and the list is empty: players meet by friend code only')
    ap.add_argument('--max-games', type=int, default=MAX_CLIENTS, metavar='N',
                    help=f'games connected at once (default: {MAX_CLIENTS})')
    ap.add_argument('--max-per-address', type=int, default=MAX_PER_ADDRESS, metavar='N',
                    help=f'of them from one address (default: {MAX_PER_ADDRESS})')
    ap.add_argument('--ban-file', metavar='FILE',
                    help='the ban list, written with tools/ban.py; read again when it changes')
    ap.add_argument('--names-file', metavar='FILE',
                    help='a word list for the names games give (docs/online-protocol.md, "Names"); read again when it changes')
    ap.add_argument('--verbose', action='store_true', help='log every request')
    args = ap.parse_args()
    if not 0 <= args.min_revision <= 0xFFFF:
        ap.error('--min-revision is 0 to 65535')
    if not 1 <= args.max_per_address <= args.max_games <= 65536:
        ap.error('--max-games is 1 to 65536, and --max-per-address no more than it')
    if hasattr(os, 'geteuid') and os.geteuid() == 0:
        ap.error('not as root: this service needs no privilege, so give it a user of its own (docs/online-protocol.md, "A public instance")')
    try:
        key = load_key(args.key_file)
    except (OSError, ValueError) as e:
        ap.error(f'{args.key_file} is not a key file this service can use: {e}')

    bans = None
    if args.ban_file:
        bans = BanList(args.ban_file, lambda text: print(f'[service] {text}', flush=True))
        if not os.path.exists(args.ban_file):
            bans.log(f'no ban file at {args.ban_file} yet: no bans until there is')
        elif not bans.refresh():
            ap.error(f'{args.ban_file} is not a ban file this service can use (see the line above)')

    names = None
    if args.names_file:
        names = NameList(args.names_file, lambda text: print(f'[service] {text}', flush=True))
        if not os.path.exists(args.names_file):
            names.log(f'no names word list at {args.names_file} yet: names are only checked for their length and letters until there is')
        elif not names.refresh():
            ap.error(f'{args.names_file} is not a word list this service can use (see the line above)')

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:  # room for a burst while one packet is worked on; the system may give less
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    except OSError:
        pass
    sock.bind((args.bind, args.port))
    sock.settimeout(1.0)
    service = (service_class or Service)(sock, key, args.verbose, min_revision=args.min_revision,
                                         matchmaking=not args.no_matchmaking, list_file=args.list_file,
                                         max_games=args.max_games, max_per_address=args.max_per_address, bans=bans,
                                         names=names)
    if args.no_matchmaking:
        service.log('matchmaking is off: friend codes only')
    service.log(f'listening on {args.bind}:{sock.getsockname()[1]} (protocol {PROTOCOL})')
    service.log(f'public key: {noise.public_bytes(key).hex()}')
    last_expiry = time.monotonic()
    errors, last_error = 0, 0.0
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
            except Exception:  # pylint: disable=broad-except
                # A packet this code did not foresee must cost that packet, not everyone's match.
                # Said once a second at most, so that sending it again doesn't fill the log.
                errors += 1
                if time.monotonic() - last_error >= 1.0:
                    last_error = time.monotonic()
                    service.log(f'a packet made the service fail ({errors} so far); it goes on:\n{traceback.format_exc()}')
            now = time.monotonic()
            if now - last_expiry >= 1.0:
                last_expiry = now
                try:
                    service.expire()
                    service.check_bans()
                    if service.names:
                        service.names.refresh()
                    service.publish()
                    service.report()
                except Exception:  # pylint: disable=broad-except
                    service.log(f'expiring failed; the service goes on:\n{traceback.format_exc()}')
    except KeyboardInterrupt:
        st = service.stats
        service.log(f'stopped ({st["relayed"]} packets relayed, {st["bytes"]} bytes, the largest {st["largest"]}; {st["dropped"]} dropped)')


if __name__ == '__main__':
    sys.exit(main())
