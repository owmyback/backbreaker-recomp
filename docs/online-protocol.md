# The session service's protocol, version 3

What a game says to the session service and what it hears back (roadmap phase 12, #223;
docs/multiplayer.md has the design and the reasons). The runtime's side is `runtime/online/`, the
service is `tools/session_service.py` with `tools/online_noise.py`, and `tests/` checks both
(docs/testing.md).

Version 1, the LAN proof, had no encryption. In version 2 a game and the service make a handshake
and everything after it is sealed. Version 3 adds bans: a refusal that says so, and a welcome
that says what the game is kept from ("Bans"). What it gives:

- **The game knows it talks to the service.** It is given the service's public key beforehand (a
  setting), and believes nobody who doesn't hold the secret half.
- **The service knows which installation it talks to.** Each has a key of its own; the handshake
  proves the game holds it, and the XUID other players see is a hash of the public half, so nobody
  can claim another installation's.
- **Nobody between them can read, change, make up or send again** a request, a reply or a relayed
  packet.
- **The match traffic is sealed between the two players as well**, with keys the service doesn't
  have ("The players' own keys", below): what it relays it can neither read nor make.

## One socket

A game opens one UDP socket and connects it to the service: every packet it sends goes there, and
the operating system drops whatever arrives from anywhere else. The requests that stand in for
the Xbox LIVE side of the game's session calls and the match's own traffic both travel on it. A
game is never told where another game is. A peer is a **virtual address**, 10.x.y.z, that the
service makes up for each connection; the game's `XNADDR`s, the addresses it sends to and the
ones its packets appear to come from are all made from that one number (`runtime/online/guest.h`).

All numbers are big-endian. A datagram is at most 1400 bytes; the first byte is its type.

## The cryptography

- **The handshake** is `Noise_IK_25519_ChaChaPoly_BLAKE2b`, exactly as the Noise Protocol
  Framework's specification (revision 34) defines it: the pattern WireGuard is built on, with
  published machine-checked proofs. Two messages. The game is the initiator. The prologue both
  sides hash in is the text `backbreaker-recomp online` and the protocol version (u16).
- **Three primitives**, nothing else: X25519, ChaCha20-Poly1305 (RFC 8439) and BLAKE2b. The game
  computes them with Monocypher 4.0.2 (one vendored C file, `runtime/online/monocypher/`), the
  service with OpenSSL (Python's `cryptography` package) and Python's own BLAKE2b. The two share
  no code, so a handshake that succeeds is each one checking the other.
- **A public key that gives an all-zero shared secret** (a point of low order) is refused by
  both sides wherever one could be sent.
- **After the handshake** each direction has its own key. A packet carries its number in the
  clear, and the number is the cipher's nonce: no number is ever used twice with a key, and the
  receiver takes each number once (a window of 256, so packets may arrive out of order). A
  packet's header is authenticated together with what it carries.
- **No key is ever reused across connections.** A connection that is lost is not resumed: the
  game makes a new handshake and is a new client, with a new virtual address.

What checks this: the RFCs' own examples, all of Project Wycheproof's tests for X25519 and
ChaCha20-Poly1305 (834 edge cases), the handshake's published test vector from two other Noise
implementations (cacophony and snow), a third implementation run against the service's
(`noiseprotocol`, where installed), fifty handshakes between the game's code and the service's
with random keys, and the two-copy test, where two games really connect.

## The way in

| | from | type | after the type byte |
|---|---|---|---|
| 1 | game | 1 hello | u16 protocol version, then zeros up to 32 bytes |
| 2 | service | 0x81 cookie | 16 bytes |
| 3 | game | 2 handshake | u16 protocol version, the cookie, the handshake's first message |
| 4 | service | 0x82 answer | the handshake's second message |
| 5 | game | 3 packet | its first packet (a ping) |

- **The cookie** is a keyed hash of the address and port the hello came from, which only the
  service can make; its key changes every 30 seconds and the one before still counts. A
  handshake is only looked at when it brings the cookie of the address it comes from. So the
  service does no key arithmetic and keeps nothing for an address that can't be reached, a flood
  of hellos from made-up addresses costs it one hash each, and no answer of the service's is
  larger than the packet that asked for it (it can't be aimed at someone else to any gain).
- **The first message's payload** (encrypted to the service's key): u16 the revision of the
  game's online code, 16 bytes game tag, 32 bytes the game's public key for the players' own
  encryption (new with every handshake), u8 name length, the name (1 to 15 printable ASCII
  characters).
- **The answer's payload**: a first byte 0 (welcome), then u32 the index the game's packets must
  carry, u32 the game's virtual address, u64 its XUID as the service computed it (the game
  compares it with its own), u8 limits and u16 days: limits bit 0 set means the game is kept
  out of matches with strangers, bit 1 that its name is hidden ("Names" below), for that many
  more days (0xFFFF: for good); bit 2 that the service doesn't know this installation, which
  plays strangers once it has solved its puzzle ("New installations" below). Or a first byte that says why not: 2 the service is full, 3 the
  name (its length or letters, or the word list below), 4 the game's online code is older than
  the service takes, then u16 the revision it wants, 5 too many games are connected from the
  game's address, 6 the game is banned, then u16 the days left (0xFFFF: for good).
  Refusals are encrypted like a welcome: only the service can refuse a game.
- **A game is a client from its first packet**, not from the answer. Someone who recorded a
  handshake can send it again and get an answer, but can't read it; only the game that made the
  handshake can seal a packet with the new key. Until then the service keeps the handshake for
  ten seconds and nothing else happens: in particular an old connection of the same installation
  is only replaced when the new one is proven.
- **The game tag** says which game this is: 8 bytes of a BLAKE2b hash of the executable as the
  game loads it, then 8 bytes of one of the update's archive (`PatchPackedOutputX360.pkh` and
  `.pkd`), each file hashed by itself first (`runtime/online/game_tag.cpp`). Two games with
  different tags don't find or join each other, and a friend code that belongs to the other kind
  is answered with status 7 and the host's tag, so the game can say which half differs. It keeps
  honest games that can't understand each other apart; it proves nothing about a game that was
  changed on purpose (docs/multiplayer.md, "Compatibility check"). A game with files in its mods
  folder doesn't go online at all.
- **The revision** is a number in the game's source (`kRevision`, `runtime/online/online.h`) that is
  raised by the change that fixes a hole, and by one that changes how two games play each other (2:
  sessions step at 60 a second; 3: what the other player sent that stops the game's online update
  ends the match, not the game; 4: the runtime checks the other player's packets before the game
  reads them, and both machines keep 1/30 s a frame in a session). A service started with
  `--min-revision N` tells older games to update (the game logs why and shows UPDATE THE GAME, as it
  does for another protocol version), so a player who hasn't is out of reach of whoever read the
  fix. Games of different revisions never meet: a search doesn't find the other's sessions, it can't
  join or look one up, and resolving its friend code gets status 7 with the host's tag and u16
  revision.
- **Another protocol version**: a hello with one gets type 0x85, u8 reason 1, u16 the service's
  version. This one refusal is not encrypted (there is no handshake across versions); the game
  believes it only while it is not connected, and all it does is leave the game offline.

A game sends its hello, or the handshake it is waiting on, every 250 ms for 3 seconds at the
start; without an answer from the holder of the key it runs as it does offline. A handshake
without an answer for 2 seconds begins again with a new cookie.

## Packets

From a game: type 3, u32 index, u64 number, then sealed: u8 kind and the body. From the service:
type 0x83, u64 number, then sealed: u8 kind and the body. The header is the associated data.

| from | kind | body |
|---|---|---|
| game | 2 request | u32 sequence number, u8 operation, body |
| game | 3 data | u32 destination (a virtual address), payload of at most 1300 bytes: a datagram as the players seal it |
| game | 4 ping | nothing |
| game | 5 goodbye | nothing |
| game | 6 echo | the 4-byte token of the latest pong |
| service | 1 reply | u32 sequence number, u8 status, body of at most 1290 bytes |
| service | 2 data | u32 source (a virtual address), payload |
| service | 3 pong | a 4-byte token |

Whoever is not a client gets no answer to anything, and neither does a packet whose tag is wrong,
whose number was taken before or whose index names nobody.

The index, not the address, says whose packet it is: when a game's router gives it another port
the next packet moves the client there, because only the game could have sealed it.

**The round trip.** Each pong carries a new random token, and the game sends it straight back
(echo). The service takes the time between the two: that is the round trip to that game, and it
keeps the last 8. A token counts once, and only the latest pong's. A game can answer late and so
look slower than it is; it can't look faster, because it doesn't know the token before the pong
has reached it. All traffic between two games goes through the service, so the round trip
between them is the sum of theirs, and that is what a lookup of a session is told (request 7):
the asker's and the host's added up, the fastest and the median. The game's Hosted Games table
draws its QOS bars from it (three green at a few milliseconds, two yellow at 180, one red at
450, as seen). The bits per second in the same answer are not measured.

A game pings every 2 seconds. After 10 seconds without a packet that the service's key sealed it
reports the connection as lost to the game, drops the keys and begins a new handshake. The game
says goodbye when it exits.

Requests go out one at a time, in the order the game made them. One that isn't answered is sent
again every 400 ms with the same sequence number (in a new packet with a new number), eight times,
and then counts as failed. The service answers a repeated sequence number with the reply it gave
before and doesn't run the request a second time.

A reply's status: 0 done, 1 bad request, 2 no such session, 3 the session is full, 4 not a member
of it, 5 not its host, 6 a limit of the service's, 7 the session is another game's (to "resolve a
code" only; the body is that game's tag).

## Requests

A session is an 8-byte id (the first byte is 0xAE, as for a console's online sessions) and a
16-byte key, both made by the service. A game is a member of one session at a time.

| op | name | body | reply |
|---|---|---|---|
| 1 | create | u32 flags, u8 public slots, u8 private slots, u8 number of contexts, then u32 id and u32 value for each | id, key |
| 2 | join | id | the session (below) |
| 3 | leave | id | nothing |
| 4 | search | u32 game mode, u32 game type, u8 most results | u8 count, then that many sessions |
| 5 | search by id | id | the session |
| 6 | set QoS payload | id, u16 length, payload of at most 512 bytes in the game's format (below) | nothing |
| 7 | get QoS payload | id | u16 length, payload, then u16 fastest and u16 median round trip between the asker and the host in ms (0xFFFF: not measured yet) |
| 8 | modify | id, u32 flags, u8 public slots, u8 private slots | nothing |
| 9 | state | id, u8 started (1) or ended (0) | nothing |
| 10 | friend code | id | the session's code, 6 characters |
| 11 | resolve a code | 6 characters, either case | the session; with status 7, the 16-byte tag of the host's game and u16 its revision |
| 12 | a player's key | u32 virtual address of another member of the asker's session | 32 bytes: that member's public key for the players' own encryption |
| 13 | report | u8 what about, then what that needs ("Reports") | u8 kept (0), not kept (1) or reported already (2), u8 what the check found |
| 14 | a new installation's puzzle | nothing (what is it), or u64 an answer ("New installations") | u8 bits, u32 KiB, u8 passes; nothing for an answer taken, or for an installation the service knows; status 6 with u16 days |

A session in a reply: id (8), key (16), u32 the host's virtual address, u64 the host's XUID, u8 open
public slots, u8 open private slots, u8 filled public slots, u8 filled private slots, u32 flags, u8
number of contexts, then u32 id and u32 value for each, then u8 the length of the host's name and
the name (what the game's Hosted Games table shows under HOST).

- **Contexts** are what the host's game set with `XUserSetContext` before it made the session:
  the game mode (0x800B) and the game type (0x800A, ranked or standard) among them. Search matches
  on those two, and every result carries them all, because the joining game takes its own game
  mode and type from the result it joins.
- **Search** returns sessions of the same game tag that are not started, have an open public slot
  and that the asker isn't in, oldest first, 14 at most and no more than fit one reply. A session with only private slots is never
  found: it is joined by its code.
- **Friend codes** are six characters of 31 (no 0, O, 1, I or L), made by the service when the host
  asks; any session can have one, public ones too. Five wrong codes from one address cost nothing.
  Each one after that makes the address wait before any code of its is looked at again: 2
  seconds, then 4, doubling to ten minutes; until then every "resolve" from it is answered with
  status 6, right or wrong, so a wait can't be used to go on guessing. A right code doesn't reset
  the count; an hour without a wrong one does. The count is by address, so people behind one
  address share it. Only a client's requests count, and a client has proved its address, so
  nobody can make another player wait by forging theirs.
- **The QoS payload** is what the host's game hands `XNetQosListen`: the host's and joined players'
  XUIDs and, for a session joined by invitation, its flags and slots. The game reads it from the
  QoS result before it joins (docs/multiplayer.md, "What the menus ask the system for"). The
  service keeps a payload only in the format the game writes, and the runtime checks again what a
  lookup brings before the game sees it (`qos_payload_ok` in the service and
  `runtime/online/qos_payload.h`, the same check, #214): anything else is refused when it is set
  and left out of a lookup.
- Only the host sets the payload, modifies, starts or ends the session and asks for its code.
- **The session ends when its host leaves**, says goodbye or goes silent for 20 seconds: the game
  has no host migration for a player match.

## The relay

A data packet is passed on only when its sender is a member of a session and its destination is
the virtual address of another member of the same session. It then arrives with the sender's
virtual address in place of the destination. Everything else is dropped without an answer: a
destination outside the session, a sender outside it, a real address used as a destination.

## The players' own keys

What the relay carries is sealed by the game that sends it for the game it is addressed to.

- **The keys.** Every game makes an X25519 key pair for each connection to the service and gives
  the public half in its handshake. Before two members of a session exchange match traffic, each
  asks the service for the other's (request 12; answered only between members of one session).
  Both then compute the same secret (their own secret half with the other's public half) and
  from it, with the Noise HKDF over the label `backbreaker-recomp online players` and the two
  public keys (the lower first), two keys: the holder of the lower public key sends with the
  first and receives with the second. A key that gives an all-zero secret, or a game's own key,
  is refused.
- **A datagram** is u64 number, the game's datagram sealed (ChaCha20-Poly1305, the number as the
  nonce and as the associated data), and the 16-byte tag: 24 bytes more than the game's own
  datagram, so 1276 bytes of the game's at most (its largest is 1264). A game counts its numbers
  across all players and never begins again; the receiver takes each number once, as for the
  service's packets, and hands the game a datagram only when it opens.
- **While the key is asked for** (one request and its reply) up to 16 datagrams each way wait;
  the game's first packets to a player are ones it repeats anyway. A player whose key the service
  doesn't give (no member of the session) gets nothing, and is asked about at most once a second.
- **A new connection has new keys**: a game that lost the service and came back has another
  address and another key, and the players it meets ask again.
- **What this does and does not give.** A relay, or anyone who gets into one, sees sealed
  datagrams and who sends them to whom, and can drop them; it can't read a play call, change a
  packet, put one of its own in front of a game or send an old one again. The public keys come
  through the service, though: a service that lies about them (hands each player a key of its
  own) could sit between two players unnoticed. Players trust the service they chose not to do
  that; this layer is what makes relays that are not the service (more of them, run by others)
  possible without trusting those.

The service's limits:
- from one game: 480 data packets a second with 960 at once (the game sends 60 to 180), and 20
  requests a second with 60 at once;
- from one address: 5 handshakes a second with 10 at once, 4 handshakes waiting for their first
  packet, and 8 games connected (`--max-per-address`), so one computer can't fill the service. A
  ninth is told so (refusal 5); the same installation connecting again is no new game;
- from everyone together: 100 handshakes a second with 200 at once, 512 waiting for their first
  packet, and 256 games (`--max-games`). A handshake over a rate or a limit gets no answer and
  no work is done for it: a crowd of addresses can keep new games out for as long as it lasts,
  and can't take the processor from the matches being played;
- names, payloads and replies capped as in the tables.

Nothing a packet holds may make the service fail: three tests send it thousands of made-up
packets (from strangers, inside a real handshake, and from a connected game with every kind,
request and length) and check its tables afterwards. If one ever does, the loop logs it, drops
that packet and goes on.

## What the service knows

Each game's real address and port (it has to answer them), its public key and the XUID made from
it, its name, the session it is in, and how much match traffic goes between whom, but not what
is in it. It keeps them in memory while the game is connected and writes names, virtual
addresses, session ids and each game's identity (a hash of its public key, what a ban names:
"Bans") to its log; it never writes a real address or a key anywhere. Its own
secret key is in a file only its owner can read (`--key-file`; the service refuses a key file
that others can read). Once a minute, when there was anything to count, it logs a line of
numbers and no names: games and sessions, hellos, handshakes welcomed, refused and ignored,
packets relayed and dropped, packets that named no game or did not open, requests over a
game's rate, reports, and new installations let in. That line is where a flood shows. The ban
list and the names word list, if there are any, are the only other files it reads ("Bans",
"Names"), and the reports file and the new installations file the only other ones it writes
("Reports", "New installations").

For each game it remembers, while the game is connected, a keyed hash of each of the last 1024
datagrams relayed to it, who sent each and when (the key is made at each start, and the hashes
open nothing), and the players it shared a session with: what a report needs ("Reports").

## Bans

Who is banned is decided by a person (docs/multiplayer.md, "Moderation"); the service enforces
it. With `--ban-file FILE` it reads the list at the start, and again within a second whenever
the file changes. The format, one ban to a line (`#` begins a comment):

    # identity                       scope     added      until      reason
    5e1d0c9b8a7f6e5d4c3b2a1908f7e6d5 name      2026-12-03 2027-01-03 name
    3f0c9d2a51e7b6480d1f2c3b4a596877 strangers 2026-12-03 2027-01-03 framing
    a1b2c3d4e5f60718293a4b5c6d7e8f90 all       2026-12-03 never      conduct

- **identity**: 16 bytes of BLAKE2b over `bb-online identity` and the game's public key, as
  32 lowercase hexadecimal digits. Not the XUID: 48 bits are few enough that someone could make
  a key with another player's XUID, and a ban for what they did would hit that player too.
- **scope**: `name` hides the name the game gave ("Names" below); it plays as before.
  `strangers` keeps the game out of Quick Match and the list both ways: its searches
  find nothing, nobody's search finds its sessions, and none of them is listed. Friend codes
  still work, to and from it. `all`: the service doesn't take the game at all (refusal 6).
- **added**, **until**: days, UTC. The ban ends as `until` begins; `never` for one without an end.
  A game is told how many days are left, the last one counted.
- **reason**: one word (lowercase letters, digits, `-`). Nothing else goes in the file: no
  names, addresses or notes.

A change reaches the games already connected: one banned altogether is dropped (it is refused
with the reason when it tries again), and a ban from strangers or of its name starts or ends at
once, without ending a match (its own player is told at its next connection). Once a
minute the service also checks again for bans that ended.

A ban never lapses because the file went wrong: if it is gone, can't be read, can be written by
others than its owner, or has a line that is not a ban, the service keeps the list it had and
says so in its log. At the start, such a file stops the service.

`tools/ban.py` is the way to change it:

    tools/ban.py FILE add GAME --reason WORD (--days N | --for-good) [--strangers | --name]
    tools/ban.py FILE remove GAME
    tools/ban.py FILE list [--all]
    tools/ban.py FILE prune

`GAME` is the identity, or the game's public key (64 hexadecimal digits). `--days N` runs to the
end of the Nth day after today. The tool takes a lock (`FILE.lock`), writes the file whole or not
at all, keeps it readable by the service and writable by its owner only, and refuses to touch a
file with a line that is not a ban.

## Names

The name a game gives in its handshake is what the service shows others: the HOST column of the
game's Hosted Games table, a friend code's result and the "who's hosting" list. What one game
sends the other in a match is sealed between them, so not the service's to check; the runtime
gives the game the same name (XamUserGetName). The service takes 1 to 15 printable ASCII
characters, and with `--names-file FILE` holds them up against a word list, read at the start and
again within a second whenever the file changes, with the ban file's rules (gone, unreadable,
writable by others or with a line that is no entry: the list read before stays, and at the start
such a file stops the service). A name it refuses gets refusal 3. The log names neither the word
nor the name.

A game without a name (its player hasn't chosen one yet) gives `Player` and four digits, the
name it would be shown under if its own were hidden (below), and its player is asked for one. A
game whose name gets refusal 3 at its start connects again at once under that name, and its
player is asked for another. A change of name is a new handshake under the new name, so the
service checks it the same way: the new connection replaces the old one when it is made, as
any new connection from the same identity does, and refusal 3 leaves the old one up (the
game makes it again under the old name). The game changes its name only outside a session,
since the old connection's session ends with it. The game reads its name and address again for
each match it searches for or hosts, so the new connection's address is no problem for it.
Which name the game asks for, and how: docs/runtime.md, "The online name".

One entry to a line, lowercase letters only (`#` begins a comment):

    # a word: refused when it is one of the name's words
    grumble
    # * and a word: refused anywhere in the name, for words no innocent one contains
    *snarf

A name's words are read with the digits and signs that stand in for letters as those letters
(`0` o, `1` i, `3` e, `4` a, `5` s, `7` t, `8` b, `@` a, `$` s, `!` and `|` i), split at anything
that is not a letter and where a lowercase letter meets a capital: `BigGrumble`, `big_grumble` and
`GRUMBL3` all have the word "grumble"; "grumbler" doesn't. A `*` entry is looked for in the
name's letters run together, lowercase, a repeated letter counted once: `S.N.A.R.F` and
`snnaarf` have it. The list is the public instance's own, kept on its server and not in the
repository; these two are made up.

The list is only checked when a game connects. A name that gets past it, or that is reported, is
hidden with a ban of scope `name`: the game keeps playing, and others see `Player` and four
digits in its place, the last four of the XUID's lower 48 bits as a decimal number, which the
game works out too, so its own player sees the same name and is told why (limits bit 1). The
service's log still has the name the game gave, for whoever reviews.

## New installations

A game's identity is a key it makes for itself, so a new one costs nothing: deleting one file
gives a player a new identity, and a banned one a way back. So an installation the service doesn't
know (welcome limits bit 2) plays friends by friend code at once, and strangers (Quick Match, the
hosting list: no search finds it and nobody finds its matches) once it has solved a puzzle that
costs about a minute of one core. Its runtime does that once, on a thread of its own at a low
priority, while its player is in the menus (`runtime/online/client.cpp`, solvePuzzle).

**The puzzle**: request 14 with nothing gives u8 bits, u32 memory in KiB and u8 passes (11, 65536
and 1 by default: `--work-bits`). A try is Argon2id (RFC 9106, version 0x13, one lane, 32 bytes)
of the 14 bytes `bb-online work`, the game's public key and a u64 number (big-endian), salted
with the service's public key; it solves the puzzle when its hash starts with that many zero
bits (2048 tries on average). Argon2id needs its memory for every try, so a graphics card
makes identities little faster than a processor. The answer is that u64: bound to the game's key
and this service's, it is good for nothing else. The service checks it with one try of its own,
at most two a second for everyone together (eight at once; status 3 past that: the game asks
again a few seconds later) and four wrong answers a connection (status 1).

**A limit for each network**: at most 5 new installations are let in from one network a week
(an IPv4 address's /24, an IPv6 address's /56: a household's, usually), and a network that a
banned installation came from (scope `all` or `strangers`) lets in no new one for 30 days after
the banned one last tried. Past either the answer is refused with status 6 and u16 the days
until it may be taken, and the player is told on the screen; friend codes work meanwhile.
Installations the service knows play on whatever their network does.

With `--identities-file FILE` the service keeps there (JSON, readable by its owner only,
written whole) the identities of the installations it let in and the day of each, the
networks new ones came from for a week, and the closed networks for their 30 days; without it
the same is kept in memory, and a restart makes every installation solve again. `--work-bits 0`
turns all of this off: every installation plays strangers at once, and nothing is counted. The
service needs Argon2id for it: Python's `cryptography` 44 or later, or argon2-cffi (Debian and
Ubuntu's `python3-argon2`); it says so and doesn't start without one, unless `--work-bits 0`.

## Reports

No report bans anyone: each is kept for a person to review (docs/multiplayer.md, "Moderation"),
and with `--reports-file FILE` the service adds it to that file, one JSON object to a line,
readable by its owner only; it stops adding at 64 MiB. Without the option a report is checked and
answered and not kept. A game reports only a player it shared a session with on this connection
(status 4 otherwise), each player once for each kind of report (reply 2 after that), and at most
8 times a connection (status 6). A report after a crash is the exception: it comes from the next
start, on a new connection, and names one match (below). `tools/reports.py FILE summary|list|prune` is how they are read
and pruned; `prune` takes the lock the service takes to add one.

**Report notices.** With `--discord-webhook-file FILE` as well (a file holding a Discord
channel's webhook URL, `https://discord.com/api/webhooks/ID/TOKEN`, that its group and others
can't write or read), each report kept puts a line in that channel: that a report came, its kind,
and the accused's name (in a code span, mentioning nobody) and the first 8 characters of its
identity, then the `reports.py` command that reads them. The player's words, the reporter, the
match and the full identities stay in the file on the server. The notices go from a thread of
their own, at most one message every 5 seconds: reports that come meanwhile go in the next one,
which names 5 and counts the rest. If Discord doesn't take one (asked to wait, it waits up to a
minute, twice), the service logs that once and keeps the report all the same. No file there: no
notices. `--discord-test` sends one test notice through the file's webhook and says whether
Discord took it.

**Server alerts.** With `--alerts-webhook-file FILE` (another channel's webhook, the same kind
of file) the service posts in that channel when it starts, saying so if its last run never
stopped (a marker it leaves beside its key while it runs is still there: the machine went down).
The unit's stop hook (`--alert-stopped`, its `ExecStopPost`) posts when it stops, and why, from
what systemd tells it: stopped by someone, an error and its exit status, a crash or a kill and
the signal, out of memory. systemd takes a unit's credentials away before its stop hook runs, so
each start keeps a copy of the webhook beside the key, readable by the service's user alone, and
removes it when it is given none. `--discord-test` tests this webhook too.

**Outside watch.** A machine that goes down whole is only reported once it is back (the start
alert). `tools/outside_watch.py` asks from elsewhere whether the service answers: a hello with
protocol version 0, which a running service of any version refuses at once, keeping nothing for
it and logging nothing. Run as an AWS Lambda function every two minutes, it posts in the alerts
channel when two checks in a row get no answer, and again at the first answer after that. It
reads the webhook from an SSM SecureString parameter and keeps its state in another; its role
may read those two, write the second, and write its own log, nothing else. Put it in another
region than the service, so one outage doesn't take both, and open the service's port to every
address (the function's isn't known in advance). Give it the service's name, not its address
(the project's watches `play.owmybackbreaker.com`), so a broken DNS record alerts too: each check
looks the name up. `python3 -I tools/outside_watch.py HOST` asks once, by hand.

    aws ssm put-parameter --name /backbreaker/outside-watch/alerts-webhook --type SecureString \
        --value file://WEBHOOK_FILE
    aws lambda create-function --function-name bb-outside-watch --runtime python3.13 \
        --handler outside_watch.handler --zip-file fileb://outside_watch.zip --timeout 30 \
        --role ROLE_ARN --environment "Variables={BB_WATCH_HOST=HOST,BB_WATCH_PORT=31000,\
    BB_WATCH_WEBHOOK_PARAM=/backbreaker/outside-watch/alerts-webhook,\
    BB_WATCH_STATE_PARAM=/backbreaker/outside-watch/state}"
    aws events put-rule --name bb-outside-watch --schedule-expression "rate(2 minutes)"
    aws lambda add-permission --function-name bb-outside-watch --statement-id events \
        --action lambda:InvokeFunction --principal events.amazonaws.com --source-arn RULE_ARN
    aws events put-targets --rule bb-outside-watch --targets Id=watch,Arn=FUNCTION_ARN

**A datagram (1)**: u32 the accused's virtual address, the 32-byte key the game opened it with,
then the datagram as the relay delivered it (its number, the sealed body and the tag). A game's
runtime sends one when a datagram from another player opens with the key the two share and is
not in the game's framing (`runtime/online/datagram_check.h`): only that player could have
sealed it, and the runtime drops it before the game sees it. The service confirms it when the
three hold:
1. its record has those very bytes, relayed to the reporter from the accused in the last 30
   seconds (a reporter has the accused's key too and could seal anything with it, but what it
   seals itself was never relayed from the accused);
2. they open with the key given (no other key opens bytes the accused sealed);
3. what is inside fails the same check, held here in Python (`framing_problem`; a test holds the
   two to each other, and the matches recorded so far pass both).
The kept report says which held, which rule the datagram broke (one is fitted to the traffic
seen rather than enforced by the game itself, and says so), and the datagram as it opened. The
key opens what the accused sent the reporter on that connection and nothing else; the service
does not keep it, and it keeps no other datagram.

**A player (2)**: u64 the accused's XUID (what the game knows a player by), u8 a length and that
many printable ASCII characters (120 at most): the reporting player's own words. Sent from the
game's Player Review (`XamShowPlayerReviewUI`, a Feedback button on what looks like the online
results screen), where the runtime asks the player what happened. It can't be checked: it counts
when several players report the same one, and a person decides.

**After a crash (3)**: u64 the accused's XUID, the match's 8-byte session id, u8 a length and
that many printable ASCII characters saying where the reporter's game crashed (1 to 120), then u8
a length and the player's own words (0 to 120). A game that crashes in a match with another
player leaves a note in its logs folder (`runtime/online/crash_note.h`): the signal or exception,
the guest address of the fault, the crashing guest thread's link register and the build. In a match,
what the other player sent that makes the game's online update fault in guest memory, or keeps its
comms update going for 5 s, ends the match rather than the game (`runtime/online/peer_guards.h`):
the note then begins "match ended:" and says where the update stopped, and the player is asked as
soon as the game is out of the session ("AN ONLINE MATCH WAS ENDED"). A comms update that is stuck
outside a match, or can't be ended within 5 s more, stops the game, with a note that says so; a
run keeps its first note. A crash note is asked about at the next start, saying that most crashes
are the game's own bugs; Done sends it, Cancel sends nothing, and the note is removed either way (it
stays only when the service did not answer). For this the service remembers, in memory, each
installation's last 8 matches for a day (its identity, the other player's, their XUIDs, names and
revisions, the session id and when they met), for at most 4096 installations, the one longest
unheard of forgotten first. It checks that the reporter played that match with that player in the
last day (status 4 otherwise) and takes one report after a crash a match (reply 2 after that); where
the game crashed can't be checked. A note older than a day is removed without asking.

A kept report holds the time (UTC), its kind, the reporter's and the accused's identities, names
and revisions, the accused's XUID, the session's id, what the check found and, by kind, the
datagram, the player's words, or where the game crashed with when the two met and the player's
words if any. Never an address.

## The "who's hosting" list

With `--list-file FILE` the service writes the open public matches to that file every five
seconds, as JSON, whole or not at all (it writes `FILE.part` and renames it). It is the only thing
the service gives to anyone who is not a game with a handshake behind it, and the service still
listens to nothing but its UDP socket: a web server serves the file.

    {"updated":1796235794,"protocol":3,"matchmaking":true,"online":1,"playing":0,
     "matches":[{"host":"Hosty","ranked":false,"players":1,"slots":2,"minutes":0,"code":"DAMMGP"}]}

- `updated` is the time it was written (Unix seconds): a reader that sees an old one knows the
  service is down. `online` is the number of games connected, `playing` the number of matches
  that have started.
- `matches` are the sessions a search could find: public, with an open slot, not started; the
  oldest first, 100 at most. `host` is the name the host's player typed (printable ASCII, 15
  characters at most: a page must still put it in as text, never as HTML), `minutes` how long
  the session has existed, `code` its friend code once the host's game has asked for one.
- What is never in it: a real or virtual address, an XUID, a session's id or key, a game's tag
  or keys, a private match or its code, and who is in a match that has started.
- `matchmaking` is false when the service runs with `--no-matchmaking`: then no search finds a
  session and `matches` is empty, while friend codes work as before.

`tools/hosting_page` is a page for it: `index.html`, `hosting.css` and `hosting.js`, to be served
from one folder with the list as `hosting.json` beside them. It reads the list every ten seconds,
loads nothing from anywhere else (its Content-Security-Policy allows only its own folder), and
says so when the list is more than a minute old.

## Running it

    pip install cryptography          # or the system's python3-cryptography
    tools/session_service.py [--bind ADDRESS] [--port N] [--key-file FILE] [--min-revision N]
                             [--list-file FILE] [--no-matchmaking] [--max-games N]
                             [--max-per-address N] [--ban-file FILE] [--names-file FILE]
                             [--reports-file FILE] [--identities-file FILE] [--work-bits N]
                             [--discord-webhook-file FILE] [--alerts-webhook-file FILE]
                             [--discord-test] [--alert-stopped] [--verbose]

It listens on 127.0.0.1, port 31000, unless told otherwise, makes its key on the first run
(`session_service.key` in the current folder) and prints the public half:

    [service] public key: 5f1c...

A game uses it when started with `--online HOST[:PORT] --online-key THAT_KEY` (and
`--online-name NAME`, `--online-join CODE`), or with `online=1`, `online_server` and
`online_server_key` in its settings; `online=1` alone is the project's service (below).
docs/testing.md has the two-copy test.

## A public instance

The project's service runs on a rented Amazon Lightsail server, and docs/privacy.md tells players
what it keeps and for how long. Its name, `play.owmybackbreaker.com`, and its public key are built
into the game (`runtime/settings.h`, `kProjectServer`): `online=1` with no `online_server` connects
there. The name has an IPv4 address only, as the service does, and a five-minute TTL, so moving the
service to another server is a change to that record, and every game follows it at its next start
(a game looks the name up once, when it starts).

It runs from the files in `packaging/service` (docs/test-match.md puts them on a rented server):

- **`backbreaker-session.service`**, a systemd unit. The service runs as a user that exists only
  while it runs, with no privileges and no way to get any, sees the system read-only and nobody's
  home, writes to two directories (its key in `/var/lib/backbreaker-session`, the list in
  `/run/backbreaker-session`), reads its ban list from the first (root writes it with
  `ban.py`), gets the moderators' Discord webhook as a systemd credential if root put one in
  `/etc/credstore`, may open IPv4 sockets only and bind its one UDP port only, is
  limited to 512 MB, 16 tasks and one processor, and may not make memory that is both writable
  and executable. `systemd-analyze security` rates it 1.2 ("OK"). It needs
  `session_service.py`, `online_noise.py` and `ban.py` in `/opt/backbreaker-session` and
  Python's `cryptography` package. The service itself refuses to start as root. It runs with Quick
  Match open and `--min-revision 4`, so strangers meet only on games that check the other player's
  packets and end a match rather than the game on what they sent (`MIN_REVISION`, raised with each
  release that raises `kRevision` for a hole); `MATCHMAKING=--no-matchmaking` in a drop-in switches
  Quick Match off.
- **`nftables.conf`**: everything closed but the game's port, the page and SSH, and at most 400
  packets a second from one address to the game's port; an address over that is dropped for a
  minute before its packets reach the service.
- **`Caddyfile`** for the "who's hosting" page: the three files of `tools/hosting_page`, the
  list from where the service writes it, the page's Content-Security-Policy as a header too, and
  no request log. The project's page is https://play.owmybackbreaker.com/.

Tried: the unit file with `systemd-analyze verify`; the service under its system-call filter,
memory rule and address-family rule as a user unit, with a whole handshake against it (16 MB of
memory at rest); the firewall rules with `nft -c`; the unit as a system service on Ubuntu 24.04
(systemd 255, Python 3.12, its `python3-cryptography` 41) in a container with systemd as its init,
installed as docs/test-match.md says: it starts as its own user, a game connects, `ban.py` writes
the list in the private state directory and the service reads it, and the drop-in that turns
matchmaking on comes and goes (2026-12-03). The container had to be let make mount namespaces
and use the host's message queues, which a virtual machine can. The same day it ran on a Lightsail
instance for the first test match between two players (docs/test-match.md), games connecting to
it over the internet. On that instance (2026-12-04), a unit with the service's sandbox reached
Discord's API over HTTPS and got its credential. The Caddyfile, in an Ubuntu 24.04 container with
Ubuntu's Caddy 2.6.2 and with Caddy's own 2.11.9 (2026-12-06): it validates with the real name;
served over plain HTTP it gives the page's three files and the list and nothing else (a path that
climbs out of the folder, encoded or not, is a 404), every header above, no `Server`, and the list
uncached; the page shows a name written as HTML as text. Not tried: the firewall under a real
flood.

What stays true whatever is configured: the service is one Python process, and a flood of
packets large enough fills its one processor or the machine's line. That stops online play
while it lasts; it gives nobody a player's address, a key, or a way into a game. Friend codes
and matches in progress need the service too. A second instance, or a rewrite of the relay's
loop in a compiled language, is the answer if that ever happens in practice, and the protocol
doesn't change for either.

To update a running instance: stop it (connected games notice within ten seconds, try again by
themselves and, when the new one answers, have to make their sessions anew), replace the three
files, start it. The key file stays; a new key would be a new service to every game.
