# The session service's protocol, version 1 (the LAN proof)

What a game says to the session service and what it hears back (roadmap phase 12, #223;
docs/multiplayer.md has the design and the reasons). The runtime's side is `runtime/online/`, the
service is `tools/session_service.py`, and `tests/test_session_service.py` tests the service's rules
without a game.

**Version 1 has no encryption and no authentication.** It is the "plain sockets" step of the order
of work: for two copies on one computer or one home network, with the service run by one of the
players. Nothing in it should face the internet. Encryption between a game and the service and end
to end between the players (docs/multiplayer.md, "Security", threat 2) comes with internet play and
will change the framing below, with a new version number.

## One socket

A game opens one UDP socket and connects it to the service: every packet it sends goes there, and
the operating system drops whatever arrives from anywhere else. The requests that stand in for
the Xbox LIVE side of the game's session calls and the match's own traffic both travel on it. A
game is never told where another game is. A peer is a **virtual address**, 10.x.y.z, that the
service makes up when a game says hello; the game's `XNADDR`s, the addresses it sends to and the
ones its packets appear to come from are all made from that one number (`runtime/online/guest.h`).

All numbers are big-endian. A datagram is at most 1400 bytes; the first byte is its type.

## From a game

| type | name | after the type byte |
|---|---|---|
| 1 | hello | u16 protocol version, 16 bytes game tag, u64 XUID, u8 name length, name (1 to 15 printable ASCII characters) |
| 2 | request | u32 sequence number, u8 operation, body |
| 3 | data | u32 destination (a virtual address), payload of at most 1300 bytes |
| 4 | ping | nothing |
| 5 | goodbye | nothing |

The game tag says which executable this is (`BB-TU2`, padded with zeros): two games with different
tags don't find or join each other. It becomes a hash of the executable and its update
(docs/multiplayer.md, "Compatibility check").

A game says hello every 250 ms until it is welcomed, for 3 seconds at most; without an answer it
runs as it does offline. It then pings every 2 seconds. After 10 seconds without hearing anything
it reports the connection as lost to the game and says hello again until it is welcomed.

Requests go out one at a time, in the order the game made them. One that isn't answered is sent
again every 400 ms with the same sequence number, eight times, and then counts as failed. The
service answers a repeated sequence number with the reply it gave before and doesn't run the
request a second time.

## From the service

| type | name | after the type byte |
|---|---|---|
| 0x81 | welcome | u16 protocol version, u32 the game's virtual address |
| 0x82 | reply | u32 sequence number, u8 status, body |
| 0x83 | data | u32 source (a virtual address), payload |
| 0x84 | pong | nothing |
| 0x85 | refused | u8 reason (1 another protocol version, 2 the service is full, 3 the name), u16 the service's protocol version |

Whoever hasn't said hello gets no answer to anything, so the service can't be made to send packets
to a forged source address beyond one short answer to a hello.

A reply's status: 0 done, 1 bad request, 2 no such session, 3 the session is full, 4 not a member
of it, 5 not its host, 6 a limit of the service's.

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
| 6 | set QoS payload | id, u16 length, payload of at most 512 bytes | nothing |
| 7 | get QoS payload | id | u16 length, payload |
| 8 | modify | id, u32 flags, u8 public slots, u8 private slots | nothing |
| 9 | state | id, u8 started (1) or ended (0) | nothing |
| 10 | friend code | id | the session's code, 6 characters |
| 11 | resolve a code | 6 characters, either case | the session |

A session in a reply: id (8), key (16), u32 the host's virtual address, u64 the host's XUID, u8 open
public slots, u8 open private slots, u8 filled public slots, u8 filled private slots, u32 flags, u8
number of contexts, then u32 id and u32 value for each.

- **Contexts** are what the host's game set with `XUserSetContext` before it made the session:
  the game mode (0x800B) and the game type (0x800A, ranked or standard) among them. Search matches
  on those two, and every result carries them all, because the joining game takes its own game
  mode and type from the result it joins.
- **Search** returns sessions of the same game tag that are not started, have an open public slot
  and that the asker isn't in, oldest first, 14 at most. A session with only private slots is never
  found: it is joined by its code.
- **Friend codes** are six characters of 31 (no 0, O, 1, I or L), made by the service when the host
  asks; any session can have one, public ones too. Five wrong codes from one address cost nothing.
  Each one after that makes the address wait before any code of its is looked at again: 2
  seconds, then 4, doubling to ten minutes; until then every "resolve" from it is answered with
  status 6, right or wrong, so a wait can't be used to go on guessing. A right code doesn't reset
  the count; an hour without a wrong one does. The count is by address, so people behind one
  address share it, and until a game has to prove its address (the encrypted handshake of the
  next version) someone who forges a player's address can make that player wait.
- **The QoS payload** is what the host's game hands `XNetQosListen`: the host's and joined players'
  XUIDs and, for a session joined by invitation, its flags and slots. The game reads it from the
  QoS result before it joins (docs/multiplayer.md, "What the menus ask the system for").
- Only the host sets the payload, modifies, starts or ends the session and asks for its code.
- **The session ends when its host leaves**, says goodbye or goes silent for 20 seconds: the game
  has no host migration for a player match.

## The relay

A data packet is passed on only when its sender is a member of a session and its destination is
the virtual address of another member of the same session. It then arrives with the sender's
virtual address in place of the destination. Everything else is dropped without an answer: a
destination outside the session, a sender outside it, a real address used as a destination.

The service's limits: 240 data packets a second from one game with 480 at once (the game sends 30
to 60), 20 requests a second with 60 at once, 5 hellos a second from one address, 256 games, and
names and payloads capped as in the tables.

## What the service knows

Each game's real address and port (it has to answer them), its XUID, its name and the session it is
in. It keeps them in memory while the game is connected and writes names, virtual addresses and
session ids to its log; it never writes a real address anywhere.

## Running it

    tools/session_service.py [--bind ADDRESS] [--port N] [--verbose]

It listens on 127.0.0.1, port 31000, unless told otherwise. A game built with `-DBB_ONLINE=ON`
(no release is) and started with `--online HOST[:PORT]` (and `--online-name NAME`,
`--online-join CODE`) uses it. docs/testing.md has the two-copy test.
