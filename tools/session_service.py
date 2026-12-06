#!/usr/bin/env python3
"""The session service and relay for online play, as a local instance (roadmap phase 12, #223).

    tools/session_service.py [--bind ADDRESS] [--port N] [--key-file FILE] [--min-revision N] [--ban-file FILE]
                             [--names-file FILE] [--reports-file FILE] [--verbose]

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
import array
import calendar
import collections
import hashlib
import hmac
import ipaddress
import json
import os
import re
import secrets
import signal
import socket
import struct
import sys
import threading
import time
import traceback
import urllib.error
import urllib.parse
import urllib.request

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
LIMIT_NEW = 0x04          # a new installation: out of matches with strangers until it solves its puzzle (OP_WORK)
FOR_GOOD = 0xFFFF         # the days left of a ban without an end

# requests
OP_CREATE, OP_JOIN, OP_LEAVE, OP_SEARCH, OP_SEARCH_ID, OP_QOS_SET, OP_QOS_GET = 1, 2, 3, 4, 5, 6, 7
OP_MODIFY, OP_STATE, OP_CODE, OP_RESOLVE, OP_PEER_KEY, OP_REPORT, OP_WORK = 8, 9, 10, 11, 12, 13, 14
OP_NAMES = {1: 'create', 2: 'join', 3: 'leave', 4: 'search', 5: 'search by id', 6: 'qos set', 7: 'qos get',
            8: 'modify', 9: 'state', 10: 'code', 11: 'resolve', 12: 'peer key', 13: 'report', 14: 'work'}
# what a report is about (OP_REPORT's first byte)
REPORT_FRAMING = 1        # a datagram from that player opened with the two players' key and failed the framing check: checked here
REPORT_PLAYER = 2         # the player's own words about another one (Player Review): kept as they are
REPORT_CRASH = 3          # the game crashed in a match with that player, and the player chose to say so at the next start
# a report's reply: u8 what became of it, u8 what the check found
REPORT_KEPT, REPORT_NOT_KEPT, REPORT_AGAIN = 0, 1, 2
CHECK_NONE, CHECK_CONFIRMED, CHECK_NOT_CONFIRMED = 0, 1, 2

# reply status
OK, E_BAD_REQUEST, E_NO_SESSION, E_FULL, E_NOT_MEMBER, E_NOT_HOST, E_LIMIT, E_OTHER_GAME = 0, 1, 2, 3, 4, 5, 6, 7

# the reason in REFUSED, the one refusal that is not encrypted: there is no handshake across versions
R_PROTOCOL = 1

HELLO_SIZE = 32           # a hello is padded to this, so the cookie that answers it is the smaller packet
COOKIE_SIZE = 16
COOKIE_EVERY = 30.0       # seconds a cookie key is the current one; the one before it still counts
HEADER_IN = 13            # type, u32 index, u64 counter
HEADER_OUT = 9            # type, u64 counter
_INDEX_COUNTER = struct.Struct('>IQ')  # in a game's header, after the type
_HEADER_OUT = struct.Struct('>BQ')
_VADDR = struct.Struct('>I')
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
DATA_RATE = 480           # match packets a second from one client (the game sends 60 to 180 at 60 steps a second), with
DATA_BURST = 960          # this many allowed at once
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
# Reports (docs/online-protocol.md, "Reports")
RECORD_SIZE = 1024        # datagrams relayed to a game that are remembered (a keyed hash, who sent it, when): six
                          # seconds or more at the game's own rate, two at the most the relay passes from one player
RECORD_SECONDS = 30.0     # a report about a datagram relayed longer ago than this is not confirmed
MET_SIZE = 16             # the players a game shared a session with on this connection that it can still report
MAX_REPORTS = 8           # reports from one connection
MAX_NOTE = 120            # a player's words in a report
# A report after a crash comes from the game's next start, on a new connection: the matches of the
# last day are remembered for that, by installation, in memory only (docs/online-protocol.md, "Reports")
CRASH_SECONDS = 24 * 3600 # a report after a crash names a match that began at most this long ago
CRASH_MET_SIZE = 8        # an installation's matches that are remembered, the latest
MAX_REMEMBERED = 4096     # installations whose matches are remembered: the one longest unheard of goes first
MAX_REPORTS_FILE = 64 << 20  # the reports file stops growing here (tools/reports.py prune makes room)
MAX_GUESSERS = 4096
# New installations (docs/online-protocol.md, "New installations"). An identity costs nothing to
# make, so one the service doesn't know plays friends by friend code at once, and strangers once
# it has solved a puzzle: Argon2id, memory-hard so that a graphics card can't make many at once.
WORK_BITS = 11            # zero bits a solution's hash starts with: 2048 tries on average, about a minute of one core (--work-bits)
WORK_MEMORY = 65536       # KiB of memory for each try
WORK_PASSES = 1
WORK_RATE, WORK_BURST = 2, 8  # answers checked a second for everyone together: each costs the service one try
WORK_TRIES = 4            # wrong answers from one connection that are checked
NEW_PER_NETWORK = 5       # new installations let in from one network (/24, /56) in a week
NEW_SECONDS = 7 * 86400
CLOSED_SECONDS = 30 * 86400  # a network a banned installation came from lets in no new ones this long
MAX_NEWCOMER_FILE = 16 << 20
# Notices of reports in the moderators' Discord channel (--discord-webhook-file)
DISCORD_HOSTS = ('discord.com', 'discordapp.com', 'canary.discord.com', 'ptb.discord.com')
NOTICE_EVERY = 5.0        # seconds between two notices at least: reports that come meanwhile go in the next one
NOTICE_MOST = 5           # reports a notice names; the rest are counted
NOTICE_QUEUE = 200        # waiting to be named; past that they are only counted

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


FRAMING_MAX_BODY = 1210   # the game's own ceiling for a datagram body
FRAMING_FITTED = 'a payload prefix on the 0xAA side'  # the one rule fitted to the traffic seen, not one the game enforces


def framing_problem(data):
    """What is wrong with a match datagram by the game's framing, or None when there is nothing:
    the same check as runtime/online/datagram_check.h (its description has the format), which a
    test holds this one to. Here for reports: a datagram the reporting game's runtime refused is
    checked again by the service before the report counts as confirmed."""
    size = len(data)
    if size < 3:
        return 'shorter than its length field and marker'
    body = data[0] << 8 | data[1]
    if not 1 <= body <= FRAMING_MAX_BODY:
        return 'its length field is out of range'
    if body + 2 != size:
        return 'its length field is not its length'
    if data[2] == 0xAA:
        if body < 3:
            return 'packed, and too short for a deflate header'
        cmf, flg = data[3], data[4]
        if cmf & 0x0F != 8 or cmf >> 4 > 7 or (cmf << 8 | flg) % 31:
            return 'packed, and not a deflate header the game takes'
        return None
    if data[2] != 0x55:
        return 'its marker is neither 0x55 nor 0xAA'
    if body < 1 + 8:
        return 'no whole packet'
    at = 3
    while at + 5 < size:
        if at + 8 > size:
            return 'a packet header runs past its end'
        flags, = struct.unpack_from('>I', data, at + 4)
        if flags & 0xFE000000 != 0xAA000000:
            return 'a packet header without the 0xAA marker'
        prefix = flags >> 3 & 0x7FF
        if prefix and not flags & 0x01000000:
            return FRAMING_FITTED
        at += 8 + prefix + ((flags & 7) << 2)
        if at > size:
            return 'a packet runs past its end'
    return None


class Record:
    """What the relay passed to one game lately: for each datagram a hash keyed with a secret of
    this run (nobody can make two datagrams with the same one), who sent it and when. A report
    about a datagram counts only if it is here, from the player it accuses."""

    def __init__(self):
        self.digests = array.array('Q', bytes(8 * RECORD_SIZE))
        self.senders = array.array('I', bytes(4 * RECORD_SIZE))  # virtual addresses: 0 is none
        self.times = array.array('d', bytes(8 * RECORD_SIZE))
        self.next = 0

    def add(self, digest, sender, now):
        i = self.next
        self.digests[i], self.senders[i], self.times[i] = digest, sender, now
        self.next = (i + 1) % RECORD_SIZE

    def has(self, digest, sender, now):
        i = -1
        while True:
            try:
                i = self.digests.index(digest, i + 1)
            except ValueError:
                return False
            if self.senders[i] == sender and now - self.times[i] <= RECORD_SECONDS:
                return True


class Met:
    """A player a game shared a session with: who it was then, for a report after it has gone."""

    def __init__(self, c, sid, now):
        self.vaddr, self.identity, self.xuid, self.name = c.vaddr, c.identity, c.xuid, c.name
        self.revision, self.sid, self.when = c.revision, sid, now
        self.crash_reported = False  # a report after a crash in this match came already


class ReportLog:
    """The reports file (--reports-file): one JSON object a line, added to and never rewritten here
    (tools/reports.py reads and prunes it). It holds identities, names and players' words, so it
    is readable by its owner only, and it stops growing at MAX_REPORTS_FILE."""

    def __init__(self, path, log):
        self.path, self.log = path, log
        self.full_said = False

    def check(self):
        """At the start: None, or why the file can't be used."""
        try:
            st = os.stat(self.path)
        except FileNotFoundError:
            return None
        if os.name == 'posix' and st.st_mode & 0o077:
            return 'others can read or write it (chmod 600)'
        return None

    def add(self, entry):
        try:
            if os.path.getsize(self.path) >= MAX_REPORTS_FILE:
                if not self.full_said:
                    self.full_said = True
                    self.log(f'the reports file is full ({MAX_REPORTS_FILE >> 20} MiB): reports are not kept until it is pruned (tools/reports.py)')
                return False
        except FileNotFoundError:
            pass
        self.full_said = False
        try:
            with open_reports(self.path) as f:
                f.write(json.dumps(entry, sort_keys=True) + '\n')
            return True
        except OSError as e:
            self.log(f'a report could not be kept ({e.strerror})')
            return False


def open_reports(path):
    """The reports file, to add to, locked: tools/reports.py prune takes the same lock while it
    writes the file again, and puts the new one in place before letting go. So this waits, and
    then opens the new one."""
    while True:
        fd = os.open(path, os.O_WRONLY | os.O_APPEND | os.O_CREAT, 0o600)
        try:
            import fcntl
        except ImportError:  # not a POSIX system: no prune runs beside the service there
            return os.fdopen(fd, 'a')
        fcntl.flock(fd, fcntl.LOCK_EX)
        try:
            if os.fstat(fd).st_ino == os.stat(path).st_ino:
                return os.fdopen(fd, 'a')  # the lock goes with the file
        except FileNotFoundError:
            pass
        os.close(fd)  # replaced while it waited: the new one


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


def argon2id(password, salt, memory, passes):
    """Argon2id (RFC 9106; version 0x13, one lane, 32 bytes) from whichever library this Python has:
    `cryptography` 44 or later, or argon2-cffi (Debian and Ubuntu's python3-argon2). None when neither."""
    try:
        from cryptography.hazmat.primitives.kdf.argon2 import Argon2id
    except ImportError:
        pass
    else:
        return Argon2id(salt=salt, length=32, iterations=passes, lanes=1, memory_cost=memory).derive(password)
    try:
        from argon2.low_level import Type, hash_secret_raw
    except ImportError:
        return None
    return hash_secret_raw(password, salt, time_cost=passes, memory_cost=memory, parallelism=1, hash_len=32, type=Type.ID, version=19)


def work_hash(static, nonce, service_public, memory=WORK_MEMORY, passes=WORK_PASSES):
    """One try at a new installation's puzzle: bound to its key and to this service's."""
    return argon2id(b'bb-online work' + static + struct.pack('>Q', nonce), service_public, memory, passes)


def solves(digest, bits):
    """Whether a try's hash starts with `bits` zero bits."""
    return digest is not None and int.from_bytes(digest, 'big') >> (256 - bits) == 0


def network_of(address):
    """The network an address is counted in for new installations: its /24, or an IPv6 address's
    /56 (a household's, usually)."""
    ip = ipaddress.ip_address(address)
    if ip.version == 6 and ip.ipv4_mapped:
        ip = ip.ipv4_mapped
    return str(ipaddress.ip_network(f'{ip}/{24 if ip.version == 4 else 56}', strict=False))


class Newcomers:
    """The installations that solved their puzzle, the networks new ones came from this week (to
    count them), and the networks closed to new ones because a banned installation came from
    there (--identities-file). The file is JSON, written whole, readable by its owner only; without
    one the same is kept in memory, and a restart forgets it (every installation solves again).
    A network is kept a week after a new installation came from it, or 30 days after a banned one."""

    def __init__(self, path, log):
        self.path, self.log = path, log
        self.known_ = {}   # identity -> the day it was let in (YYYY-MM-DD)
        self.new = []      # [network, when (seconds)]: new installations let in, the last week's
        self.closed = {}   # network -> until (seconds)

    def check(self):
        """At the start: None, or why the file can't be used. Reads it."""
        try:
            st = os.stat(self.path)
        except FileNotFoundError:
            return None
        if os.name == 'posix' and st.st_mode & 0o077:
            return 'others can read or write it (chmod 600)'
        if st.st_size > MAX_NEWCOMER_FILE:
            return 'it is larger than this service writes'
        try:
            with open(self.path) as f:
                data = json.load(f)
            known = {str(k): str(v) for k, v in data['known'].items()}
            new = [[str(n), float(t)] for n, t in data['new']]
            closed = {str(n): float(t) for n, t in data['closed'].items()}
            if not all(BAN_IDENTITY.match(k) for k in known):
                raise ValueError
            for n in [n for n, _ in new] + list(closed):
                ipaddress.ip_network(n)
        except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
            return f'it is not one this service wrote ({e.__class__.__name__})'
        self.known_, self.new, self.closed = known, new, closed
        return None

    def save(self):
        if not self.path:
            return
        tmp = f'{self.path}.{os.getpid()}.tmp'
        try:
            fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, 'w') as f:
                json.dump({'known': self.known_, 'new': self.new, 'closed': self.closed}, f, sort_keys=True)
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp, self.path)
        except OSError as e:
            self.log(f'the new installations file could not be written ({e.strerror}): kept in memory until it can')

    def forget_old(self, wall):
        self.new = [e for e in self.new if wall - e[1] < NEW_SECONDS]
        self.closed = {n: t for n, t in self.closed.items() if t > wall}

    def known(self, identity):
        return identity in self.known_

    def wait(self, network, wall):
        """Seconds until a new installation from this network can be let in, or 0 now."""
        self.forget_old(wall)
        if network in self.closed:
            return self.closed[network] - wall
        times = sorted(t for n, t in self.new if n == network)
        if len(times) < NEW_PER_NETWORK:
            return 0
        return times[-NEW_PER_NETWORK] + NEW_SECONDS - wall

    def admit(self, identity, network, wall):
        self.forget_old(wall)
        self.known_[identity] = time.strftime('%Y-%m-%d', time.gmtime(wall))
        self.new.append([network, wall])
        self.save()

    def close(self, network, wall):
        until = wall + CLOSED_SECONDS
        if self.closed.get(network, 0) < until - 3600:  # written once an hour at most, while it keeps trying
            self.forget_old(wall)
            self.closed[network] = until
            self.save()


def webhook_url(text):
    """A Discord webhook's URL (https://discord.com/api/webhooks/ID/TOKEN), or None: nothing else
    is ever sent a report's notice."""
    try:
        u = urllib.parse.urlsplit(text.strip())
        port = u.port
    except ValueError:
        return None
    if (u.scheme != 'https' or u.hostname not in DISCORD_HOSTS or port not in (None, 443) or u.username or u.password
            or u.query or u.fragment or not re.fullmatch(r'/api/webhooks/[0-9]{1,24}/[A-Za-z0-9_-]{1,100}', u.path)):
        return None
    return f'https://{u.hostname}{u.path}'


def load_webhook(path):
    """The webhook's URL from its file (readable by its owner and group only, as systemd hands a
    credential to a service: whoever has the URL can write in the channel), or None when there is
    no file. ValueError when the file can't be used."""
    try:
        with open(path) as f:
            if os.name == 'posix' and os.fstat(f.fileno()).st_mode & 0o027:
                raise ValueError('others can read it, or its group can write it (chmod 600)')
            text = f.read(4096)
    except FileNotFoundError:
        return None
    url = webhook_url(text)
    if url is None:
        raise ValueError('it holds no Discord webhook URL (https://discord.com/api/webhooks/...)')
    return url


def discord_text(text):
    """A name as Discord shows it in a notice: in a code span, which no markdown, link or mention
    gets out of (names are printable ASCII; a backquote would end the span)."""
    return '`' + (text.replace('`', "'") or ' ') + '`'


class ReportNotices:
    """A line in the moderators' Discord channel for each report kept (--discord-webhook-file),
    through the channel's webhook: that one came, its kind, and whom it is about. The report
    itself, the player's words, the reporter and the identities stay on the server, where
    tools/reports.py reads them. On a thread of its own, so that the relay never waits for Discord:
    one message every NOTICE_EVERY seconds at most, naming NOTICE_MOST reports and counting the rest."""

    def __init__(self, url, log, read_with, post=None, pause=time.sleep):
        self.url, self.log, self.read_with = url, log, read_with
        self.post = post or post_to_discord
        self.pause = pause
        self.waiting = collections.deque()
        self.uncounted = 0       # past NOTICE_QUEUE
        self.ready = threading.Condition()
        self.failing = False     # said once until a notice goes through again

    def start(self):
        threading.Thread(target=self.run, name='report notices', daemon=True).start()

    def add(self, entry):
        kind = {'framing': "a datagram that broke the game's framing", 'player': "a player's own words",
                'crash': 'after a crash'}.get(entry['kind'], entry['kind'])
        if entry['kind'] == 'framing':
            kind += ', confirmed' if entry.get('checked') == 'confirmed' else ', not confirmed'
        line = f'{kind}: about {discord_text(entry["accused"]["name"])} ({entry["accused"]["identity"][:8]})'
        with self.ready:
            if len(self.waiting) >= NOTICE_QUEUE:
                self.uncounted += 1
            else:
                self.waiting.append(line)
            self.ready.notify()

    def message(self):
        """The next notice's text: what waits, and nothing waits after it. None when nothing does."""
        with self.ready:
            lines = [self.waiting.popleft() for _ in range(min(NOTICE_MOST, len(self.waiting)))]
            more = len(self.waiting) + self.uncounted
            self.waiting.clear()
            self.uncounted = 0
        if not lines:
            return None
        text = ('A new report on the session service:' if len(lines) == 1 and not more else
                f'{len(lines) + more} new reports on the session service:') + ''.join(f'\n- {line}' for line in lines)
        if more:
            text += f'\n- and {more} more'
        return text + f'\nRead them on the server: {self.read_with}'

    def run(self):
        while True:
            with self.ready:
                while not self.waiting and not self.uncounted:
                    self.ready.wait()
            self.send(self.message())
            self.pause(NOTICE_EVERY)

    def send(self, text):
        """True when Discord took it. Again after the wait Discord asks for, twice at most."""
        for attempt in range(3):
            status, detail = self.post(self.url, {'content': text, 'username': 'Backbreaker session service',
                                                  'allowed_mentions': {'parse': []}})
            if status in (200, 204):
                if self.failing:
                    self.failing = False
                    self.log('report notices reach Discord again')
                return True
            if status != 429 or attempt == 2:
                break
            self.pause(min(60.0, detail if isinstance(detail, (int, float)) else 5.0))
        if not self.failing:
            self.failing = True
            self.log(f'a report notice did not reach Discord ({status or detail}): the reports are kept all the same')
        return False


def post_to_discord(url, body):
    """POSTs JSON to a webhook: (HTTP status, the seconds Discord asks to wait or what went wrong)."""
    request = urllib.request.Request(url, data=json.dumps(body).encode(), method='POST', headers={
        'Content-Type': 'application/json',
        'User-Agent': 'DiscordBot (report notices, 1)'})
    try:
        with urllib.request.urlopen(request, timeout=10) as reply:
            return reply.status, None
    except urllib.error.HTTPError as e:
        wait = None
        try:
            wait = float(json.loads(e.read(4096)).get('retry_after'))
        except (ValueError, TypeError, AttributeError, OSError):
            pass
        finally:
            e.close()
        return e.code, wait
    except (urllib.error.URLError, OSError, ValueError) as e:
        return None, getattr(e, 'reason', None) or e.__class__.__name__


# In the key file's folder (the unit's state directory), with --alerts-webhook-file
ALERT_MARKER = 'running'         # there while the service runs
ALERT_COPY = 'alerts-webhook'    # the alerts webhook, for the stop hook: systemd takes the credential away before it runs


def send_alert(url, text, post=None, pause=time.sleep):
    """One message in the alerts channel: True when Discord took it. Tried twice at most, the
    second after a wait of 5 s at most, so that a stop hook never holds up a restart for long."""
    post = post or post_to_discord
    for attempt in range(2):
        status, detail = post(url, {'content': text, 'username': 'Backbreaker session service',
                                    'allowed_mentions': {'parse': []}})
        if status in (200, 204):
            return True
        if status != 429 or attempt:
            break
        pause(min(5.0, detail if isinstance(detail, (int, float)) else 5.0))
    print(f'[service] an alert did not reach Discord ({status or detail})', flush=True)
    return False


def keep_alert_copy(path, url):
    """The alerts webhook where the stop hook finds it (ALERT_COPY), readable by the service's own
    user only; taken away when there is none, so that removing the credential ends the alerts.
    Kept by every start, before anything that can stop it, so that a start that fails still has
    its stop reported."""
    try:
        if url is None:
            if os.path.exists(path):
                os.remove(path)
            return
        part = path + '.part'
        fd = os.open(part, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | getattr(os, 'O_NOFOLLOW', 0), 0o600)
        try:
            os.write(fd, (url + '\n').encode())
        finally:
            os.close(fd)
        os.replace(part, path)
    except OSError as e:
        print(f'[service] the copy of the alerts webhook for the stop hook could not be kept ({e.strerror})', flush=True)


def start_alert(marker):
    """The alert a start sends, and the marker it leaves until the stop hook takes it away: one
    there already means the last run never got to its stop hook (the machine went down)."""
    never_stopped = os.path.exists(marker)
    try:
        with open(marker, 'w') as f:
            f.write(f'{int(time.time())}\n')
    except OSError:
        pass
    text = '🟢 The session service is **up**: games can connect.'
    if never_stopped:
        text += (' Its last run never stopped: the machine went down, lost power or was reset, and players could not '
                 'play online until now.')
    return text


def stop_alert(marker, env):
    """The alert the stop hook (the unit's ExecStopPost) sends, from what systemd tells it about the
    stop ($SERVICE_RESULT, $EXIT_CODE, $EXIT_STATUS); it takes the start's marker away."""
    try:
        os.remove(marker)
    except OSError:
        pass
    result, code, status = env.get('SERVICE_RESULT', ''), env.get('EXIT_CODE', ''), env.get('EXIT_STATUS', '')
    if result == 'success':
        return ('🟠 The session service **stopped**: someone stopped or restarted it, or the machine is shutting down '
                'or restarting. Games reconnect by themselves once it is up again.')
    why = {'exit-code': f'it stopped with an error (exit status {status})',
           'signal': f'it was killed (signal {status})',
           'core-dump': f'it crashed (signal {status})',
           'oom-kill': 'it was killed for using too much memory',
           'timeout': 'it did not start or stop in time',
           'watchdog': 'it stopped answering systemd'}.get(
        result, f'it stopped ({", ".join(x for x in (result, code, status) if x) or "no reason given"})')
    return (f'🔴 The session service is **down**: {why}. Nobody can play online until it is back. systemd starts it '
            'again in 2 seconds unless it keeps failing; if no "up" follows, its log says why: '
            '`sudo journalctl -u backbreaker-session -e`')


class Pending:
    """A handshake this service answered. It becomes a client with the first packet that its key opens."""

    def __init__(self, where, vaddr, static, match_key, name, game, revision, key_in, key_out, now):
        self.where, self.vaddr, self.static, self.match_key = where, vaddr, static, match_key
        self.name, self.game, self.revision = name, game, revision
        self.key_in, self.key_out, self.at = key_in, key_out, now
        # Made once: building them for each packet was a good part of what a relayed packet cost
        self.open_in, self.seal_out = noise.cipher(key_in), noise.cipher(key_out)
        self.kept = False         # out of matches with strangers (a ban, scope strangers)
        self.hidden = False       # its name hidden (a ban, scope name)
        self.new = False          # an installation the service doesn't know: strangers once it solves its puzzle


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
        self.open_in, self.seal_out = p.open_in, p.seal_out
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
        self.new = p.new          # the same until it solves its puzzle (OP_WORK)
        self.work_tries = 0       # wrong answers to it checked on this connection
        self.hidden = p.hidden    # its name hidden: others see shown_name()
        self.record = None        # Record of what the relay passed to it, made with the first datagram
        self.met = collections.OrderedDict()  # vaddr -> Met: whom it shared a session with, the latest last
        self.reports = 0          # sent on this connection
        self.reported = set()     # (identity, kind) reported on this connection: once each

    @property
    def closed(self):
        """Out of matches with strangers: by a ban, or until a new installation solves its puzzle."""
        return self.kept or self.new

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


def same_game(a, b):
    """Two games that can play each other: the same executable and update archive (the tag), and
    the same revision of the runtime's online code, which is also how two games play (from revision 2:
    sessions step at 60 a second, and a game that steps at 30 can't play one that steps at 60)."""
    return a.game == b.game and a.revision == b.revision


def meet(c, other, sid, now):
    c.met.pop(other.vaddr, None)
    c.met[other.vaddr] = Met(other, sid, now)
    while len(c.met) > MET_SIZE:
        c.met.popitem(last=False)


class Service:
    def __init__(self, sock, key, verbose=False, clock=time.monotonic, min_revision=0, matchmaking=True, list_file=None,
                 max_games=MAX_CLIENTS, max_per_address=MAX_PER_ADDRESS, bans=None, wall=time.time, names=None,
                 reports=None, work_bits=0, work_memory=WORK_MEMORY, newcomers=None, notices=None):
        self.sock, self.verbose, self.clock = sock, verbose, clock
        self.wall = wall     # days, for the bans: the other clock only measures time
        self.bans = bans     # BanList, or None for none
        self.names = names   # NameList, or None for no word list
        self.reports = reports  # ReportLog, or None: reports are checked and answered, and not kept
        self.notices = notices  # ReportNotices, or None: nobody is told of a report as it comes
        self.record_key = secrets.token_bytes(32)  # the relay record's hashes: of this run only
        self.record_hash = hashlib.blake2b(digest_size=8, key=self.record_key)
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
        # identity -> OrderedDict((session id, XUID) -> Met): the matches of the last day, for a
        # report after a crash, which comes from the game's next start on a new connection
        self.matches = collections.OrderedDict()
        # New installations' puzzle (WORK_BITS): 0 for none, when every installation is as one that solved it
        self.work_bits, self.work_memory = work_bits, work_memory
        self.newcomers = newcomers or Newcomers(None, self.log)
        self.work_checks = Bucket(WORK_RATE, WORK_BURST, clock())
        self.handshakes = Bucket(HANDSHAKE_RATE, HANDSHAKE_BURST, clock())
        self.stats = {'relayed': 0, 'dropped': 0, 'bytes': 0, 'largest': 0,
                      'hellos': 0,     # cookies given
                      'welcomed': 0,   # handshakes answered with a welcome
                      'refused': 0,    # handshakes answered with a refusal (full, name, update, address, banned)
                      'ignored': 0,    # handshakes not answered: over a rate or a limit
                      'strange': 0,    # packets that named no game, did not open, or came twice
                      'limited': 0,    # requests over a game's rate
                      'reports': 0,    # reports taken (kept or not)
                      'newcomers': 0}  # new installations that solved their puzzle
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
            elif self.matchmaking and not s.host.closed and op > 0 and len(matches) < MAX_LISTED:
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
                 f'{since["strange"]} strange, {since["limited"]} requests over the rate, {since["reports"]} reports')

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
            if ban and ban.scope in ('all', 'strangers'):
                self.newcomers.close(network_of(c.where[0]), wall)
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
        index, counter = _INDEX_COUNTER.unpack_from(packet, 1)
        c = self.by_index.get(index)
        p = None if c else self.pending.get(index)
        if c is None and p is None:
            self.stats['strange'] += 1
            return  # not a client: no answer, so the service can't be used to reflect traffic
        if c and not c.window.fresh(counter):
            self.stats['strange'] += 1
            return  # a packet sent again by someone who recorded it, or one too old to tell
        try:
            plain = noise.open_(c.open_in if c else p.open_in, counter, packet[:HEADER_IN], packet[HEADER_IN:])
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
        header = _HEADER_OUT.pack(PACKET_OUT, c.sent)
        sealed = noise.seal(c.seal_out, c.sent, header, bytes((kind,)) + body)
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
        if ban and ban.scope in ('all', 'strangers'):
            # A banned installation came from this network: no new ones from it for a while, so
            # that making a new identity is no way around the ban (its household's existing ones play on)
            self.newcomers.close(network_of(where[0]), self.wall())
        if refusal:
            self.stats['refused'] += 1
            # Encrypted like a welcome: only the holder of this service's key can refuse a game
            self.sock.sendto(bytes([ANSWER]) + responder.write(refusal)[0], where)
            return
        index, vaddr = self.new_index(), self.new_vaddr()
        # The welcome ends with what the game is kept from and for how many more days, so that
        # its player is told
        limits = LIMIT_STRANGERS if ban and ban.scope == 'strangers' else LIMIT_NAME if ban and ban.scope == 'name' else 0
        new = bool(self.work_bits) and not self.newcomers.known(identity_of(static))
        if new:
            limits |= LIMIT_NEW
        days = ban.days_left(self.wall()) if ban else 0
        answer, key_in, key_out = responder.write(struct.pack('>BIIQBH', A_WELCOME, index, vaddr, xuid_of(static), limits, days))
        self.pending[index] = Pending(where, vaddr, static, match_key, name.decode(), game, revision, key_in, key_out, now)
        self.pending[index].kept = bool(ban and ban.scope == 'strangers')
        self.pending[index].hidden = bool(ban and ban.scope == 'name')
        self.pending[index].new = new
        self.stats['welcomed'] += 1
        self.sock.sendto(bytes([ANSWER]) + answer, where)

    def relay(self, c, body, now):
        # u32 destination (virtual), payload
        if len(body) < 4 or len(body) - 4 > MAX_PAYLOAD or not c.data.take(now):
            self.stats['dropped'] += 1
            return
        dst, = _VADDR.unpack_from(body)
        s = c.session
        to = s.members.get(dst) if s else None
        if to is None or to is c:
            self.stats['dropped'] += 1  # not in a session, or not to a member of it
            return
        self.stats['relayed'] += 1
        self.stats['bytes'] += len(body) - 4
        self.stats['largest'] = max(self.stats['largest'], len(body) - 4)
        if to.record is None:
            to.record = Record()
        to.record.add(self.digest(body[4:]), c.vaddr, now)
        self.send(to, DATA_IN, _VADDR.pack(c.vaddr) + body[4:])

    def digest(self, payload):
        h = self.record_hash.copy()  # the key's block hashed once, not for each datagram
        h.update(payload)
        return int.from_bytes(h.digest(), 'little')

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
            if not same_game(s.host, c):
                return E_NO_SESSION, b''
            if s.full():
                return E_FULL, b''
            if c.session:
                self.leave(c, c.session)
            s.members[c.vaddr] = c
            c.session = s
            for m in s.members.values():
                if m is not c:
                    meet(c, m, s.sid, now)
                    meet(m, c, s.sid, now)
                    self.remember(c, m, s.sid, now)
                    self.remember(m, c, s.sid, now)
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
                     if self.matchmaking and not c.closed and not s.host.closed
                     and s.mode == mode and s.kind == kind and same_game(s.host, c) and not s.started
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
            if s is None or len(body) < 8 or not same_game(s.host, c):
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
            if s is None or len(body) < 8 or not same_game(s.host, c):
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
            if not same_game(s.host, c):
                # The code is right and the two games are not the same one: the asker is told
                # the host's tag and revision, so that its game can say which differs
                return E_OTHER_GAME, s.host.game + struct.pack('>H', s.host.revision)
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

        if op == OP_REPORT:
            return self.take_report(c, body, now)

        if op == OP_WORK:
            return self.take_work(c, body, now)

        return E_BAD_REQUEST, b''

    def take_work(self, c, body, now):
        """A new installation's puzzle (docs/online-protocol.md, "New installations"). Empty: what
        the puzzle is. A u64: an answer. The network's limit is looked at before the answer, which
        costs the service a try of its own, and the answer counts only if it solves the puzzle."""
        if not c.new:
            return OK, b''  # known already: nothing to solve
        if not body:
            return OK, struct.pack('>BIB', self.work_bits, self.work_memory, WORK_PASSES)
        if len(body) != 8:
            return E_BAD_REQUEST, b''
        wall = self.wall()
        network = network_of(c.where[0])
        wait = self.newcomers.wait(network, wall)
        if wait:
            return E_LIMIT, struct.pack('>H', min(0xFFFF, -(-wait // 86400)))
        if c.work_tries >= WORK_TRIES:
            return E_BAD_REQUEST, b''
        if not self.work_checks.take(now):
            return E_FULL, b''  # many answers at once: try again in a few seconds
        nonce, = struct.unpack('>Q', body)
        if not solves(work_hash(c.static, nonce, noise.public_bytes(self.key), self.work_memory), self.work_bits):
            c.work_tries += 1
            return E_BAD_REQUEST, b''
        self.newcomers.admit(c.identity, network, wall)
        c.new = False
        self.stats['newcomers'] += 1
        self.log(f'{c.name} ({vaddr_text(c.vaddr)}) solved its puzzle: a new installation, let in to matches with strangers')
        return OK, b''

    def remember(self, c, other, sid, now):
        """A match of c's with other, for a report after a crash (CRASH_SECONDS)."""
        mine = self.matches.pop(c.identity, None) or collections.OrderedDict()
        self.matches[c.identity] = mine  # the latest last
        mine.pop((sid, other.xuid), None)
        mine[(sid, other.xuid)] = Met(other, sid, now)
        while len(mine) > CRASH_MET_SIZE:
            mine.popitem(last=False)
        while len(self.matches) > MAX_REMEMBERED:
            self.matches.popitem(last=False)

    def remembered(self, identity, sid, xuid, now):
        """The match a report after a crash names, if this installation played it in the last day."""
        met = self.matches.get(identity, {}).get((sid, xuid))
        return met if met and now - met.when <= CRASH_SECONDS else None

    def take_report(self, c, body, now):
        """A report about another player (docs/online-protocol.md, "Reports"). One about a datagram
        is checked: the relay passed those very bytes to the reporter from the player it accuses,
        they open with the key the report gives, and what is inside fails the framing check. A
        player's own words can't be checked, nor where a game crashed: one after a crash is
        checked only for the match it names (remembered()). Either way a person reviews it: nothing is decided
        here, and the reply only says whether it was kept and what the check found."""
        kind = body[0]
        if kind == REPORT_FRAMING:
            # u32 the accused's virtual address, the 32-byte key it sealed with, the datagram as relayed
            accused, = struct.unpack_from('>I', body, 1)
            key, sealed = bytes(body[5:37]), bytes(body[37:])
            if len(key) != 32 or not noise.DATAGRAM_OVERHEAD <= len(sealed) <= MAX_PAYLOAD:
                return E_BAD_REQUEST, b''
            met, note = c.met.get(accused), ''
        elif kind == REPORT_PLAYER:
            # u64 the accused's XUID (what the game knows a player by), u8 length, the player's words
            xuid, n = struct.unpack_from('>QB', body, 1)
            words = bytes(body[10:])
            if len(words) != n or n > MAX_NOTE or not all(0x20 <= ch < 0x7F for ch in words):
                return E_BAD_REQUEST, b''
            met = next((m for m in reversed(c.met.values()) if m.xuid == xuid), None)
            note = words.decode()
        elif kind == REPORT_CRASH:
            # u64 the accused's XUID, the session's 8-byte id, u8 length and where the game crashed,
            # u8 length and the player's words (none, if the player added none)
            if len(body) < 19:
                return E_BAD_REQUEST, b''
            xuid, = struct.unpack_from('>Q', body, 1)
            sid, n = bytes(body[9:17]), body[17]
            if len(body) < 19 + n:
                return E_BAD_REQUEST, b''
            crash, words = bytes(body[18:18 + n]), bytes(body[19 + n:])
            if (not 0 < n <= MAX_NOTE or len(words) != body[18 + n] or len(words) > MAX_NOTE
                    or not all(0x20 <= ch < 0x7F for ch in crash + words)):
                return E_BAD_REQUEST, b''
            met, note = self.remembered(c.identity, sid, xuid, now), words.decode()
        else:
            return E_BAD_REQUEST, b''
        if met is None:
            # nobody it shared a session with on this connection (or, after a crash, in that match in the last day)
            return E_NOT_MEMBER, b''
        if met.crash_reported if kind == REPORT_CRASH else (met.identity, kind) in c.reported:
            return OK, bytes([REPORT_AGAIN, CHECK_NONE])
        if c.reports >= MAX_REPORTS:
            return E_LIMIT, b''
        c.reports += 1
        if kind == REPORT_CRASH:
            met.crash_reported = True
        else:
            c.reported.add((met.identity, kind))
        self.stats['reports'] += 1
        entry = {'when': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(self.wall())),
                 'kind': {REPORT_FRAMING: 'framing', REPORT_PLAYER: 'player', REPORT_CRASH: 'crash'}[kind],
                 'reporter': {'identity': c.identity, 'name': c.name, 'revision': c.revision},
                 'accused': {'identity': met.identity, 'name': met.name, 'xuid': f'{met.xuid:016X}', 'revision': met.revision},
                 'session': met.sid.hex()}
        check = CHECK_NONE
        if kind == REPORT_PLAYER:
            entry['note'] = note
            entry['checked'] = 'can not be checked'
        elif kind == REPORT_CRASH:
            entry['crash'] = crash.decode()
            if note:
                entry['note'] = note
            entry['met'] = time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(self.wall() - (now - met.when)))
            entry['checked'] = 'the two played that match; the crash itself can not be checked'
        elif c.record is None or not c.record.has(self.digest(sealed), accused, now):
            entry['checked'] = 'not relayed from that player lately'
            check = CHECK_NOT_CONFIRMED
        else:
            try:
                plain = noise.open_datagram(key, noise.ReplayWindow(), sealed)
            except noise.Refused:
                entry['checked'] = 'does not open with the key the report gave'
                check = CHECK_NOT_CONFIRMED
            else:
                problem = framing_problem(plain)
                entry['datagram'] = plain.hex()
                if problem is None:
                    entry['checked'] = 'passes the framing check here'
                    check = CHECK_NOT_CONFIRMED
                else:
                    entry.update(checked='confirmed', problem=problem, fitted_rule=problem == FRAMING_FITTED)
                    check = CHECK_CONFIRMED
        kept = bool(self.reports and self.reports.add(entry))
        if kept and self.notices:
            self.notices.add(entry)
        self.log(f'report from {c.identity[:8]} about {met.identity[:8]}: {entry["kind"]}, {entry["checked"]}; '
                 + ('kept for review' if kept else 'not kept' if self.reports else 'not kept (no --reports-file)'))
        return OK, bytes([REPORT_KEPT if kept else REPORT_NOT_KEPT, check])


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
    ap.add_argument('--reports-file', metavar='FILE',
                    help='keep the reports games send there, for a person to review (tools/reports.py); without it they are '
                         'checked, answered and not kept')
    ap.add_argument('--identities-file', metavar='FILE',
                    help='the new installations let in, and the networks they came from this week (docs/online-protocol.md, '
                         '"New installations"); without it they are kept in memory, and a restart makes every installation solve again')
    ap.add_argument('--work-bits', type=int, default=WORK_BITS, metavar='N',
                    help=f'how hard the puzzle of a new installation is: 2 to the N tries on average (default {WORK_BITS}, about a '
                         'minute of one core); 0 for none, when every installation plays strangers at once and nothing is counted')
    ap.add_argument('--discord-webhook-file', metavar='FILE',
                    help="a file holding a Discord channel's webhook URL, readable by its owner only: a line there for each "
                         'report kept, saying only its kind and whom it is about. No file there: no notices')
    ap.add_argument('--alerts-webhook-file', metavar='FILE',
                    help="a file holding another Discord channel's webhook URL, readable by its owner only: a message there "
                         'when the service starts and when it stops, saying why (--alert-stopped). No file there: no alerts')
    ap.add_argument('--alert-stopped', action='store_true',
                    help="the unit's stop hook (ExecStopPost): send the stop's alert, from systemd's $SERVICE_RESULT, "
                         '$EXIT_CODE and $EXIT_STATUS, through the webhook the last start kept beside --key-file, and stop')
    ap.add_argument('--discord-test', action='store_true',
                    help='send one message through each webhook given (--discord-webhook-file, --alerts-webhook-file), say '
                         'whether Discord took it, and stop')
    ap.add_argument('--verbose', action='store_true', help='log every request')
    args = ap.parse_args()
    state = os.path.dirname(os.path.abspath(args.key_file))
    marker, alert_copy = os.path.join(state, ALERT_MARKER), os.path.join(state, ALERT_COPY)
    if args.alert_stopped:
        # The unit's stop hook. systemd has taken the credential away by now, from root too, so the
        # webhook is the copy the last start kept. It never fails the unit.
        try:
            url = load_webhook(alert_copy)
        except (OSError, ValueError):
            url = None
        text = stop_alert(marker, os.environ)
        if url:
            send_alert(url, text)
        sys.exit(0)
    webhook = alerts = None
    for option in ('discord_webhook_file', 'alerts_webhook_file'):
        path = getattr(args, option)
        if path:
            try:
                url = load_webhook(path)
            except (OSError, ValueError) as e:
                ap.error(f'{path} is not a webhook file this service can use: {e}')
            if option == 'alerts_webhook_file':
                alerts = url
            else:
                webhook = url
    if args.discord_test:
        if not webhook and not alerts:
            ap.error('--discord-test needs --discord-webhook-file or --alerts-webhook-file, and a webhook in it')
        took = True
        if webhook:
            notices = ReportNotices(webhook, print, '')
            ok = notices.send('The session service can post report notices here: a line for each report kept, nothing more.')
            print('Discord took the test notice' if ok else 'Discord did not take the test notice (see the line above)')
            took = took and ok
        if alerts:
            ok = send_alert(alerts, 'The session service can post its alerts here: when it starts, and when it stops and why.')
            print('Discord took the test alert' if ok else 'Discord did not take the test alert (see the line above)')
            took = took and ok
        sys.exit(0 if took else 1)
    if args.alerts_webhook_file:
        keep_alert_copy(alert_copy, alerts)
    if not 0 <= args.work_bits <= 24:
        ap.error('--work-bits is 0 to 24')
    if args.work_bits and argon2id(b'password', b'saltsalt', 8, 1) is None:
        ap.error("the new installations' puzzle needs Argon2id: Python's `cryptography` 44 or later, or argon2-cffi "
                 '(apt install python3-argon2); or --work-bits 0 for no puzzle')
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

    reports = None
    if args.reports_file:
        reports = ReportLog(args.reports_file, lambda text: print(f'[service] {text}', flush=True))
        why = reports.check()
        if why:
            ap.error(f'{args.reports_file} is not a reports file this service can use: {why}')

    newcomers = Newcomers(args.identities_file, lambda text: print(f'[service] {text}', flush=True))
    if args.identities_file:
        why = newcomers.check()
        if why:
            ap.error(f'{args.identities_file} is not a new installations file this service can use: {why}')

    notices = None
    if webhook and reports:
        read_with = (f'`sudo python3 {os.path.join(os.path.dirname(os.path.abspath(__file__)), "reports.py")} '
                     f'{os.path.abspath(args.reports_file)} list --days 1`')
        notices = ReportNotices(webhook, lambda text: print(f'[service] {text}', flush=True), read_with)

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
                                         names=names, reports=reports, work_bits=args.work_bits, newcomers=newcomers,
                                         notices=notices)
    if args.no_matchmaking:
        service.log('matchmaking is off: friend codes only')
    service.log(f'listening on {args.bind}:{sock.getsockname()[1]} (protocol {PROTOCOL})')
    service.log(f'public key: {noise.public_bytes(key).hex()}')
    if alerts:
        text = start_alert(marker)
        threading.Thread(target=send_alert, args=(alerts, text), name='start alert', daemon=True).start()
        service.log('alerts go to a Discord channel when the service starts and stops (--alerts-webhook-file)')
    elif args.alerts_webhook_file:
        service.log(f'no webhook file at {args.alerts_webhook_file}: no alerts when the service starts or stops')
    if notices:
        notices.start()
        service.log('report notices go to a Discord channel (--discord-webhook-file)')
    elif args.discord_webhook_file and not webhook:
        service.log(f'no webhook file at {args.discord_webhook_file}: nobody is told of a report as it comes')
    elif webhook:
        service.log('a webhook and no --reports-file: no report is kept, so none is announced')
    if args.work_bits:
        service.log(f'a new installation plays strangers once it has solved its puzzle ({args.work_bits} bits, '
                    f'{len(newcomers.known_)} installation(s) let in so far)')
    else:
        service.log('no puzzle for new installations (--work-bits 0)')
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
