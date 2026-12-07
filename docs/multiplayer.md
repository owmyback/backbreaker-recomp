# Online multiplayer: feasibility and security - 2026-11-15

Research for roadmap phase 12, the last phase. Of what it describes, the LAN proof exists (below,
"The LAN proof"): two copies on one computer play a match through a local session service,
encrypted since 2026-12-02 (a game to the service, and the two players through the relay).
Nothing here is released, and nothing reaches the internet.

**Reviewed 2026-12-01.** Since this was written the game got a Windows build (#182) and can be
built from Title Update 2 ([`title-update.md`](title-update.md)). What the review changed:
- **Online play is for the Title Update 2 build only.** The update changed the network messages
  (below), so the two versions can't be mixed and one has to be chosen. The research is done on
  that executable, and the disc's build refuses online play with a message saying why.
- **Security:** three more things between the game and the host that have to change before any
  networking (#210, #211, #212), an issue for the sandbox, on both systems (#213), and fuzzing of
  the game's own packet handlers (#214). See "Security", threat 1.
- **The compatibility check** covers more than the executable.

**Decided 2026-12-01** (the maintainer; #223 has them with what is still open):
- **The game's own online menus stay**, with the service behind them, and there are three ways to
  find a match: a friend code, quick match as the original had, and a "who's hosting" list
  outside the game.
- **One public session service, run by the project.**
- **Players' IP addresses are hidden from each other**: all match traffic goes through a relay the
  project runs. No direct connection between players, so no hole punching and no UPnP.
- Left out at first: ranked matches and leaderboards, voice chat, mods online.

**Researched 2026-12-01** (#108 and #109, on the Title Update 2 build; the functions, tables and
log excerpts are in the two issues). The short version:
- **One machine decides the match.** The host runs the AI and sends every player's and the
  ball's state each frame; the other side sends only its controller and plays back what it
  receives. See "How a match is played over the network".
- **The online menus work as far as one player can get.** With the profile reported as signed in
  to LIVE, Quick Match searches, finds nothing, hosts a session and waits in the pregame lobby
  for a second player. See "What the menus ask the system for".
- **The game uses one UDP socket**, port 1000, for all match traffic, and only ever sends to
  addresses XNet handed it. See "Where the game sends".

## What the game already has

Checked in the decrypted executable (`strings -n 5 game/extracted/default.pe`), the import list
(`runtime/generated/imports.cpp`) and period sources (end of this file).

- **Online modes.** Exhibition ("11v11") and Tackle Alley, as player matches and as ranked matches
  rated with TrueSkill (`Stats_Exhibition_Ranked_TrueSkill`, `Stats_TackleAlley_Ranked_TrueSkill`),
  plus leaderboards ("11v11 Ranked Leaderboard"), invites, a pregame lobby (`PregameLobby.xui`:
  choose side, select team, ready) and voice chat (XHV2: `RegisterRemoteTalker`,
  `SubmitIncomingChatData`). The publisher's fact sheet advertised competitive and co-op play
  online, live and split-screen; reviews list 1-2 players offline and 2 online.
- **A list of hosted games.** `AvailableMatches_HostedGames_Table`, `C_11v11_HostedGamesTable`,
  `C_TackleAlley_HostedGamesTable`. The game browser the project wants already exists inside the
  game: a session service only has to fill it with search results.
- **Its own network layer.** NaturalMotion's `NmgComms` (`comms_session.cpp`, `comms_packet.cpp`)
  sits on the system APIs. Its command names show the whole Xbox LIVE flow it relies on: session
  create, search, search by ID, join, modify, start, end and delete; arbitration registration;
  QoS; stats posting and reads; friends; remote gamer pictures and profile settings; title
  storage upload/download; string verification; marketplace offers; party invitations.
- **One host, clients join it.** Session packets go host <-> client
  (`ClientToHost_JoinRequest`, `HostToClient_Register`, `HostToClient_SessionStart`,
  `HostToClient_DropPlayers`, `RelayedUserDetails`, `VoiceData`, `ACKs`). Game packets cover the
  pregame lobby, coin toss, play selection, audibles, penalties, pauses, timeouts and replays.
- **In-match traffic is host-authoritative** (confirmed, #108). The `kGameMessage_*` names
  (`Sync_Ai`, `Sync_Match`, `Sync_Referee`, `Sync_Team`, `Player_Standard`, `Ball_Standard`,
  `Camera_Update`, `AudioEvent` ...) are not an internal message bus: they are the 61 messages
  the host puts into each frame it sends, and only the client reads them. The next section has
  the model.
- **Title Update 2 has another message set.** The same search in `game/extracted/tu2/default.pe`:
  the disc's `kGameMessage_PlayMusic`, `_PlaySound`, `_PlaySpeech` and `_StopMusic` are gone and
  `kGameMessage_AudioEvent` is new; the other names, and all the session packet types
  (`kNmgCommsPacketType_*`), are in both. So the two versions can't be assumed to understand each
  other, whatever else the update changed in the network code (open question 5).
- **No system link.** No "system link" text in the executable (ASCII or UTF-16) or the disc's
  loose files, and no source mentions it. (The packed archives may be compressed, so that part of
  the search is weaker.) The session the game creates is a LIVE one in every case found
  (`XSessionCreate` flags 0x42F for a player match, 0x43F for a ranked one: presence, stats,
  matchmaking, peer network, and arbitration when ranked; never the system-link combination).
  Without system link, LAN tunneling like XLink Kai has nothing to carry, and the Xbox LIVE side
  has to be stood in for. Xenia netplay's list marks the game "Systemlink: working with issues"
  all the same (see "Xenia netplay" below); what was tested there isn't said.
- **Imports the online part uses.** Sockets (`NetDll_socket`, `bind`, `connect`, `listen`,
  `accept`, `send`, `recv`, `select`, `WSASendTo`, `WSARecvFrom` ...); XNet
  (`XNetGetTitleXnAddr`, `XNetXnAddrToInAddr`, `XNetInAddrToXnAddr`, `XNetXnAddrToMachineId`,
  `XNetQosListen` / `Lookup` / `Release`, `XNetDnsLookup`); session handles
  (`XamSessionCreateHandle`, `XamSessionRefObjByHandle`); the XSession and stats calls, which go
  through `XMsgStartIORequest` / `XMsgInProcessCall`; sign-in and privileges
  (`XamUserGetSigninState`, `XamUserCheckPrivilege`, `XamUserGetMembershipTierFromXUID`,
  `XamUserGetOnlineCountryFromXUID`, `XamUserAreUsersFriends`); Guide screens (friends, gamer
  card, player review, sign-in, keyboard); voice (`XamVoiceCreate`, `XamVoiceSubmitPacket`,
  `XamVoiceHeadsetPresent`).

Why the topology matters: every player builds the executable from their own disc. In a lockstep
game both machines run the simulation and must agree bit for bit, so any floating-point difference
between two builds would desync the match. Euphoria and PhysX are float-heavy, and
docs/feasibility.md already flags them. A host-authoritative game only needs both sides to agree on
the packet layouts, and they do when both run the same game executable.

When this was written each player compiled with their own compiler. The installer now compiles
with the compiler and the arguments the release carries (docs/runtime.md), so two players on the
same release and the same system get the same code. What a lockstep game would still trip over is
Linux against Windows (each package has its own compiler, and the C libraries differ: glibc, and
UCRT with llvm-mingw) and two different releases of this project.

The game turned out to be host-authoritative (#108, next section), so none of that applies: both
sides need the same game executable and nothing more.

## How a match is played over the network

Read from the Title Update 2 code and checked with a traced offline match (#108). Addresses are
that build's.

- **Two flags say what this machine is**: host (the byte at `0x82B7FF00`) and client
  (`0x82B7A88B`). The game sets them when it hosts (`sub_822F9618`, which calls
  `NmgComms::CreateSession`) or joins (`sub_822F9690`, `NmgComms::JoinSession`), and 180 and 157
  functions read them.
- **The match runs in fixed steps** (`sub_82278BC8`). Offline a step is `sub_822758B8`. With
  either flag set it is `sub_82275908`, which does different work on the two sides:
  - **The host simulates.** It updates the players, the block groups, the ball, the AI, the
    get-up system and the referee, and records the frame: the game messages of that frame (up to
    256 bytes) and the state of all 22 players (up to 300 bytes each). After its steps it sends
    the frames it hasn't sent yet to each client (`sub_822FAF08`, packet type 5; a player's state
    is sent as the difference from the frame before).
  - **The client plays back.** It takes one step for each frame that has arrived (none while
    nothing has; two at a time when four or five wait; all of them beyond that). A step reads the
    frame's game messages (`sub_82301960`), applies the players' and the ball's state, and
    updates the players, the ball and the referee. It never updates the AI, the block groups or
    the get-up system. Its physics step does run (`sub_82274398`, the same as the host's, with
    one more call on the client, `sub_822FC098`), on players and a ball whose state the host
    sets again every frame.
- **The client sends its controllers**, once per rendered frame (`sub_822FE0A0`, packet type 7).
  The host copies them into that machine's controller object (`sub_822FE208`) and its own
  simulation reads them like a local pad.
- **No frame number and no input delay** in either packet, which a lockstep game would need.
- **Offline none of it runs.** In a traced Exhibition match the offline step ran and the network
  step, the frame recorder, both senders and the packet allocators were never called; the UDP
  socket exists from startup but nothing is read from it or sent on it until a session exists.

What follows from that: the two machines don't have to compute the same thing, only to read each
other's packets, and the packet layouts come from the game's executable. So a Linux and a Windows
build, or two releases of this project, can play each other: tried with two instances (the LAN
proof), and since then in whole matches over the public service (a PC against a Steam Deck,
and two homes far apart). What a player's 300 bytes hold isn't decoded: the client still runs
each player's own update and its physics from the host's state, so the two screens can differ in
detail (how a body falls, say) without the match diverging.

They do have to take their steps at the same rate, which on the console was always 30 a second:
the host sends a frame for each step and the client plays one back for each of its own. In the
first match between two people (a PC at 60 fps hosting a Steam Deck at 30) the client fell behind
and then caught up in jumps, as the rules above for frames that wait say it would. So online
sessions take the same number of gameplay steps a second on both machines whatever the players
chose: from the moment a session is made or joined (the lobby, then the match) until it is
deleted, the runtime sets the game's tick for it, and the player's own comes back after
(`runtime/frame_rate.cpp`). That was 30, the console's rate, until 2026-12-04; it is 60 since,
because a match at 30 felt slow beside the game at 60 offline (the player switch's camera, for
one, moves once a step: it lasts the same 1.3 seconds at either rate, but at 30 it moves 30 times
a second). The screen keeps the player's rate: at 30 each frame takes two steps, at full speed.
The log says so when the player chose 30: `[game] gameplay steps at 60 a second while in an online
session`. A machine that can't keep 60 steps a second falls behind, and a slow host slows the match
for both: in a session a frame counts as at most 1/30 s on both machines, as on the console, so it
is never more than two steps (docs/runtime.md, "Below 30 fps"). Games that step at different rates
can't play each other: the session service only lets games of the same online revision meet
(`kRevision`: 2 since the change, 3 and 4 since later fixes; docs/online-protocol.md, "The way in"),
and a friend code of the other kind says so.

The client's rule also keeps it behind the host on purpose: the count of frames waiting is the word
at `0x82B7E514`, and with two or three waiting it still plays only one. Once a hiccup has left two
or more waiting, the client stays one or two frames (33 or 67 ms) behind for the rest of the match.
On one machine with no network between the two games, two waited at every step, so the client
played each frame 1/30 s after it arrived; over the relay between two homes the joining player said
the match felt slow (its game kept 30 fps at full speed, and the host was 42 ms away). So the
joining game takes two steps while two or three wait as well, and settles at none behind
(`runtime/online/playback.cpp`). What that costs: a frame of the host's that comes late holds the
match for a step, which a frame in reserve would have hidden, and the next step catches up. Two
games on one PC, both at 60, held a step up to once a second that way. So after a step that found
nothing waiting the joining game keeps 1/30 s of frames in reserve (one frame at 30 steps a
second, two at 60; the game's rule keeps up to two), and tries none again after 30 seconds without
a late frame: at most one held step every 30 seconds, and never more than 1/30 s behind (in the
same test at 30 steps, a late frame about every 30 seconds kept the reserve on, and the client 25
to 32 ms behind). `--online-catch-up 0` keeps the game's own rule.
The game's step can't simply be told to take more: its loop pops a frame for each step whether one
is there or not, and the pop ends the game (a write to address 0) when the count goes below none.
So the runtime calls the step a second time, and each call takes its steps from the count as it is
then. Every 30 seconds of a match the joining game's log has `[online] the host's frames waiting at
each step` and how far behind that left it on average.

## The game's packets

All match traffic is one UDP socket (below). A datagram is the console's VDP layout: a 16-bit
length of the game data, the game data, then voice data to the datagram's end. The game data is a
marker byte (0x55 plain, 0xAA compressed with the game's own packer, `sub_82670D20`) and up to
five packets, each an 8-byte header (a sequence number, a reliable bit, a bit that says whether
the comms layer or the game handles it, a 5-bit type, the data length up to 1173 bytes, a count of
acknowledgements) with its data. `sub_826717F8` receives (into a 1264-byte buffer),
`NmgCommsSession::ProcessIncomingPackets` (`sub_82676AF8`) finds the sending machine and queues
the packets, `sub_82676880` handles the comms layer's own types, and the game takes the rest in
`sub_822FDA28`.

The comms layer's types (`kNmgCommsPacketType_*`; host and client handle different ones):

| Type | Name | Who handles it | Handler |
|---:|---|---|---|
| 0 | ClientToHost_JoinRequest | host, from a machine it doesn't know yet | `sub_82676088` |
| 1 | HostToClientJoinResponse | client, before it is in | `sub_82676200` |
| 2 | HostToClient_ClientJoined | client | `sub_82667A10` (a new machine from the packet) |
| 3 | HostToClient_ClientLeaving | client | `sub_82676630` |
| 4 | HostToClient_HostLeaving | client | inline: drops the host |
| 5 | ClientToHost_LeaveRequest | host | `sub_82675EC8`, then drops the machine |
| 6 | VoiceData | - | none: voice is the datagram's tail (`sub_826764A0`) |
| 7 | ACKs | both | in the header (`sub_8266F720`) |
| 8 | Idle | both | none |
| 9 | UserDetails | host | `sub_82676368` (passes them on as type 10) |
| 10 | RelayedUserDetails | client | `sub_82676458` |
| 11, 12, 13 | DataStream_Request, _Response, _Data | both | `sub_82676530`, `sub_826765B0`, `sub_82676720` |
| 14 | HostToClient_Register | client | `sub_826762E8` (ranked: arbitration) |
| 15 | ClientToHost_Registered | host | inline: counts |
| 16 | HostToClient_DropPlayers | client | inline: a flag |
| 17 | ClientToHost_RemovedDroppedPlayers | host | inline: counts |
| 18 | HostToClient_SessionStart | client | `sub_82676038` |

The game's types:

| Type | From | What | Handler |
|---:|---|---|---|
| 1 | both | a list of packet messages (`kPacketMessage_*`, 47 of them: match setup, pregame lobby, coin toss, play selection, audibles, depth chart, pause, timeouts, replay) | `sub_82304BC0` |
| 2 | host | pregame lobby: its four places | `sub_822FE590` |
| 5 | host | frames: game messages (`kGameMessage_*`, 61) and 22 player states | `sub_822FD6F0`, `sub_822FCB18`; the messages `sub_82301960` |
| 6 | host | the match stage | `sub_822FE668` |
| 7 | client | controllers | `sub_822FE208` |
| 8, 9 | host | match statistics | `sub_822FE388`, `sub_822FE4D0` |

The handler of each packet message and each game message is listed in #108.

**What the runtime lets through** (#214, `runtime/online/packet_check.h`). Before the game reads a
datagram from the other player, the runtime checks the game's framing, unpacks packed game data
itself and hands the game the plain datagram (so the game's own zlib never reads a stream a peer
made), and checks each packet against what the other side's game sends: the types above, by the
side that receives them (as the game's two flags say), with the reliable bit each is sent with and
the lengths its sender makes. A datagram that fails any of it is dropped whole, and the log says
why. The rules come from the senders, and every datagram of the matches recorded so far passes
them (135,331 by 2026-12-06): none of those carried voice, left bytes after its last packet or
unpacked to more than 975 bytes. What the game's own packets carry, the packet messages and the
frames' game messages, isn't checked yet.

**The LAN proof, 2026-12-02** (order of work, step 2): two copies of the Title Update 2 build,
started with `--online`, find each other through a local session service, by Quick Match or by a
friend code, and play: pregame lobby, team select, coin toss, kickoff and downs, all traffic
through the service's relay. See "The LAN proof".

## What the menus ask the system for

From runs of the Title Update 2 build with the profile reported as signed in to LIVE (a local
experiment, not in the repository), with every system call and the game's own debug text logged
(#109 has the excerpts). The debug text is still in the game: its print function was compiled to
nothing, but every call still passes its format string.

**What gates the menu.** Choosing Xbox LIVE on the main menu asks for two things: the profile's
sign-in state is 2, signed in to LIVE (`XamUserGetSigninState`, read again on every sign-in
notification), or the game says it is not connected to LIVE; and the privilege to play
multiplayer (`XamUserCheckPrivilege` 254), or it says the profile lacks it. Beyond the menu, the
game's own "am I online" test (`sub_8266C2C8`) wants three things: that sign-in state, a
`XN_LIVE_CONNECTIONCHANGED` notification that said "connection established" (0x001510F0), and an
active link from `XNetGetEthernetLinkStatus`. And `XNetGetTitleXnAddr` has to answer with the
"online" bit (0x80): `sub_8266AA88` takes any other answer as having no address.

**At startup, offline too**: `XNetStartup`, `WSAStartup`, the UDP socket (below), two notification
listeners, the voice engine (`XHV2CreateEngine`), and a presence context
(`XUserSetContext` 0x8001).

**Xbox LIVE, Exhibition, Player Match, Quick Match:**
1. `XUserSetContext`: game mode (0x800B) 0, game type (0x800A) 1 = standard (0 = ranked).
2. `XSessionSearchEx` (message 0x000B001C): matchmaking query 0, up to 14 results, the two
   contexts, no properties. For each result the game would call `XNetQosLookup` and read contexts
   and properties out of the host's QoS payload.
3. Nothing found, so it hosts: `XamVoiceCreate` (its local talker), `XUserCheckPrivilege` 252
   (communications; asked again every frame while in a session), `XNetGetEthernetLinkStatus`,
   `XNetGetTitleXnAddr`, `XNetXnAddrToMachineId`, `XUserGetXUID`.
4. `XamSessionCreateHandle`, `XamSessionRefObjByHandle`, then `XSessionCreate` (0x000B0010):
   flags 0x42F (host, presence, stats, matchmaking, peer network, no joining in progress), two
   public slots, no private ones, and it expects the session's ID, key and host address and a
   nonce back.
5. `XNetQosListen` with a payload of 63 bytes (71 once the lobby is up) and 32000 bits per second.
6. `XSessionJoinLocal` for its own player.
7. More contexts (the match's settings, presence "in a lobby"), `XamReadTileToTexture` (its
   gamer picture) and `XUserReadStats` (0x000B0021) for the lobby.
8. From then on it reads the socket every frame.

That is where one machine stops: the pregame lobby, "Players 1/2", waiting for a second machine.
In the lobby, Invite Friends opens the friends screen (`XamShowFriendsUI`), Options changes stadium
and settings and publishes the session again, and Leave Session asks first.

**The machine that joins** (seen in the LAN proof), with a search that found a session:
1. `XNetQosLookup` for each result, and from the answer the host's payload: the XUIDs of the host's
   and the joined machines' players.
2. It joins the first result after sorting by ping. The game mode and type it then publishes with
   `XUserSetContextEx` are the ones in that search result's own contexts (`XSESSION_SEARCHRESULT`'s
   context list), not the ones it searched with: a result without them ends in "remember to set
   the user contexts X_CONTEXT_GAME_TYPE and X_CONTEXT_GAME_MODE", and the game deletes the session
   it had started to make and returns to the menu.
3. `XSessionCreate` without the host flag and with the result's session ID, key and host address:
   the console's way of joining.
4. A join request of 65 bytes on the socket, to the host's address from the result, port 1000. The
   host answers with 65 or 66 bytes, and both sides then call `XSessionJoinLocal` for their own
   player and `XSessionJoinRemote` for the other's. The host learns the other machine from where
   the request came from, and asks `XNetInAddrToXnAddr` about it.
5. The lobby shows "Players 2/2" on both. Each asks for the other's gamer picture
   (`XamReadTileToTextureEx`, looked up by ordinal in `xam.xex`, with `XamParseGamerTileKey` and
   `XamReadTileToTexture` as the older way) and stats (`XUserReadStats`, which fails here: won,
   lost and rank show "-"), and whether the other is muted (`XMsgInProcessCall`, app 0xFC, message
   0x0005800E).
6. Each picks a side, then a team, then confirms; the host calls `XSessionStart` (so does the
   other machine, on its own session object), publishes its QoS payload again, and the match loads.
   A custom team (LT at team select swaps to the CUSTOM group) has its names checked first by
   `XStringVerify`, 119 strings for one team, which the runtime answers as all fine
   (`runtime/kernel/string_verify.cpp`): it is LIVE's string service, which isn't there.

**The other choices:**
- **Create Match** asks for the stadium, the time and weather and the match options, among them
  Availability: public or private. A private session gets private slots instead of public ones
  (`sub_826730B8`), which is what a friend code needs.
- **Custom Match** filters by game style and quarter length, runs the same search and, with
  nothing found, offers to search again or to create a match. The game's own list of hosted
  games (`AvailableMatches.xui`, the Hosted Games table) is the screen for a search with
  results, so it is reachable, behind Custom Match, and a session service that answers the
  search fills it. Seen 2026-12-02 with a second copy hosting: AVAILABLE MATCHES, a table with
  HOST, RANK, QTR LENGTH and QOS, the lobby's game type, stadium and condition beside it, and
  Join on A. The host's name is the result's `X_PROPERTY_GAMER_HOSTNAME` (0x40008109, a wide
  string; `sub_826783E8` looks for it), the rest is from the host's QoS payload. View Gamer
  Card (Y) is `XamShowGamerCardUIForXUID`.
- **Ranked Match** is the same with game type 0 and flags 0x43F (arbitration added). Starting a
  ranked session runs the arbitration steps first (`sub_82672B48`: `XSessionArbitrationRegister`
  on the host, then on each client); starting a player match does not.
- **Leaderboards** creates a stats enumerator (`XamUserCreateStatsEnumerator`) and enumerates.

The message numbers are named after the netplay fork of Xenia Canary's `xgi_app.cc`, the flags
after its `xsession.h` (Sources).

## Where the game sends

- **One socket for the match**: UDP with the console's VDP protocol (254), exclusive use of its
  address, bound to port 1000, non-blocking (`sub_82676D10`, at startup). The game sends to a
  machine's address and nothing else, and a machine's address has two origins only:
  `XNetXnAddrToInAddr` of an `XNADDR` (the host's, from a search result or an invitation, when
  joining; another client's, as the host passed it on), always to port 1000; or, on the host, the
  address and port a join request came from. There is no name lookup and no fixed address on
  this socket.
- **Three more sockets are debugging tools of the middleware**, not the game: PhysX's remote
  debugger connects by TCP to "localhost", port 5425, when a match loads (the only caller of
  `XNetDnsLookup` and `inet_addr`; the lookup fails here and it tries 255.255.255.255); Euphoria's
  bSpy debugger listens on TCP port 27014; FMOD's profiler would listen on TCP port 9264.

So the rule under "Security" fits what the game does: the match socket reaches the session's
peers and no one else, and the other three never become real sockets.

## What a peer supplies

Everything here is read by the game's own code from bytes another player (or the service) chose.
#214 starts from this list.
- **Every datagram**: its length field, the marker, the packed data when compressed, each
  packet's header and acknowledgement list.
- **Joining**: the join request carries the client's `XNADDR`, a machine ID and its users (for
  each: flags, the XUID, a 32-byte name and more); the host's answers carry the other machines
  and their users the same way.
- **A team.** In the pregame lobby each side sends its team over the data stream (types 11-13):
  packed data that the receiver unpacks and writes into its team database, with the logo
  (`PregameLobbyScene::ReceivedTeamCallback`, `sub_821D77F8`). This is how a custom team reaches
  the other machine.
- **In the lobby and the match**: the 47 packet messages, the frames (61 game messages, 22 player
  states, three frames at most in a packet), the stage, the controllers, the statistics.
- **Voice**: the tail of every datagram goes to the voice engine (`SubmitIncomingChatData`).
- **From the session service** rather than from the peer directly: the search results, the QoS
  payload the game reads contexts and properties from, the session's addresses and key, gamer
  pictures and profile settings of the other player.

## Xenia netplay

Backbreaker (title ID 464F07DA) is on the compatibility list of Xenia Canary's netplay fork (read
2026-12-01): "Tested Locally: working" (confirmed on a local server, not yet on a public one) and
"Systemlink: working with issues", with no notes and no title update named. The list adds a game
"when two or more players can connect to each other and enter in-game together". So the game's
own online play runs when these calls are answered, and the fork's session code shows which
answers it needs.

## Ways to play together

| Option | What it needs | Notes |
|--------|---------------|-------|
| 1. Local multiplayer | Two to four controllers (phase 5) | Check Exhibition with two pads. Nothing new to build. |
| 2. Streamed local play (Steam Remote Play Together, Parsec, Sunshine/Moonlight) | Option 1 plus a third-party streamer | The remote player sees the host's screen and sends their pad. No game packets at all, and only the host needs the game. Latency is the stream's. |
| 3. Native online through the game's own Xbox LIVE modes | Runtime networking plus a session service (below) | The real thing: each player runs their own copy. This is phase 12. |
| 4. LAN tunneling (XLink Kai) | System link | Not possible: the game has no system link. |
| 5. New netcode (rollback etc.) | Replacing the game's network layer | Out of scope. |

Recommendation: write up option 2 as soon as option 1 is verified, since it costs nothing, and
build option 3 at the end.

## Native online: what has to be built

1. **One real socket** in `xnet.cpp`: the game's VDP socket on port 1000 (the console's
   game-data-plus-voice UDP) becomes the connection to the relay, with its header kept. The game
   reads it with `WSARecvFrom` every frame, without blocking, and writes with `WSASendTo`. The
   three debugging sockets of the middleware stay as they are, connected to nothing ("Where the
   game sends").
2. **XNet addressing.** On the console, an `XNADDR` and the IN_ADDR that `XNetXnAddrToInAddr`
   returns are addresses of secure associations that the system maps to real peers. The runtime
   does that mapping: each peer gets a virtual address, and the socket layer sends what the game
   addresses to it to the relay, marked for that peer (the game never has a peer's real address,
   and neither does the player's computer). The calls to answer: `XNetGetTitleXnAddr`,
   `XNetXnAddrToInAddr`, `XNetInAddrToXnAddr` (asked for every datagram that arrives),
   `XNetXnAddrToMachineId` and `XNetInAddrToString`. A host also learns a client's address from
   where its join request came from, so that has to be the client's virtual address too.
3. **XSession and QoS.** The messages behind `XMsgStartIORequest` (create, search, search by ID,
   join/leave local and remote, modify, start, end, delete, get details; arbitration register
   only for ranked matches) become calls to the session service, with `XamSessionCreateHandle`
   and `XamSessionRefObjByHandle` for the session object. A QoS lookup returns the host's
   published payload (the game parses it: "found [%u] contexts in QoS payload") and a measured
   ping; `XNetQosListen` is how the host publishes it. The order the game calls them in is under
   "What the menus ask the system for".
4. **Online sign-in.** The local profile signed in to LIVE (sign-in state 2), the "connection
   established" notification, an active link, an online XUID, the multiplayer and communication
   privileges (254 and 252) granted, a gamertag taken from settings. That is all the menu's gate
   asks for.
5. **Services that correctly answer "nothing"**: marketplace, title storage, friends. String
   verification accepts names (or runs a local word filter).
6. **Later**: voice (XHV2 to SDL3 capture and playback), stats and leaderboards, friends and
   gamer cards through phase 11's overlay, invites.

### The session service and the relay

One public service that the project runs (decided 2026-12-01; #223). It does two jobs.

Sessions:
- hosts register a session (mode, slots, properties, QoS payload) and send heartbeats; a session
  without heartbeats expires
- search returns open public sessions of the same game version and mode: that is quick match
- join by ID, for friend codes and the list below
- keys for a session's members (see Security, threat 2)

The relay:
- each player connects out to it, and it forwards packets between the members of one session and
  to no one else; it never tells one member another's address
- the traffic is encrypted and authenticated end to end between the players, so the relay passes
  packets along and can neither read nor change them. The players' keys reach each other through
  the session service, so this holds against a relay machine and against anyone on the network,
  not against the session service itself handing out false keys
- size and rate limits per session

With a relay there is nothing to set up between two players' networks: no rendezvous for hole
punching, no UPnP. The price is one more hop for every packet, so where the relay runs decides
the delay, and a service that is down means no online play.

Xenia Canary's netplay fork has a session service for Xenia (Xenia Web Services, a self-hostable
REST API) and direct connections with UPnP port forwarding, which it ships turned off for security
reasons. It is the first thing to read for the session calls; check its license before reusing any
code.

### Finding a match

Three ways (decided 2026-12-01):
1. **A friend code.** The host gets a short code for its session, which is then private: search
   doesn't return it and the list doesn't show it. The friend enters the code, the game resolves
   it to the session and joins through its own invite path
   (`INVITATION_HANDLER_STATE_SEARCH_FOR_SESSION`, search by ID, join, then the pregame lobby),
   the way an accepted invite works on the console. It works with two players and no one else
   online, which is why it comes first.
2. **Quick match**, the original's menu option: the game asks who is hosting and joins, or hosts
   and waits. The service answers the question.
3. **A "who's hosting" list**, in two places. In the game it is the game's own Hosted Games
   table, behind Custom Match (#109): the service's search fills it, and Join is the game's.
   Outside the game it is a web page that shows the open public sessions without any address,
   each with its friend code: a player sees that someone is hosting before starting the game,
   and joins from the game's table or with the code.

### Compatibility check

On join, both sides compare what decides whether their games understand each other. A mismatch is
refused with a message saying which part differs.
- **The runtime's network protocol version.**
- **The game's executable.** Online play is for Title Update 2, so this is the hash of
  `default.xex` and of the update's patch, `default.xexp` (the installer already checks both
  against known SHA-256 values). A different region's disc can change the game's packets too. The
  disc's build doesn't offer online play.
- **The update's archive** (`PatchPackedOutputX360`), which holds the plays both sides select from.
- **The mods folder.** A mod can replace plays, playbooks and other files a match is played from
  (docs/modding.md), and the two sides would then not have the same play behind a number.
  Decided 2026-12-02: no online play with mods to start with. A game with files in its mods
  folder stays offline; comparing a hash of what the two sides' mods replace can come later.
- **This project's release** is only shown, for bug reports: one side simulates (#108), so two
  releases, or Linux and Windows, don't have to compute the same thing.

## The LAN proof

Step 2 of the order of work, done 2026-12-02 on the Title Update 2 build: two copies on one
computer (two Linux builds; the Windows build under Proton joining a Linux host), each started
with `--online 127.0.0.1:PORT`, and `tools/session_service.py` between them.
`scripts/online_test.sh` runs it both ways. By Quick Match: the first copy's search finds
nothing and it hosts, the second's finds that session and joins. By friend code (`--code`): the
first copy creates a private match, the second is started with its code. Either way they go
through the lobby, team select and the coin toss to the kickoff and play downs, the host
simulating and the other side sending its controller (#108).

A whole match was played that way, by scripted button presses on both sides, with quarters of one
minute: four quarters, overtime at 0-0, the final whistle, and from the lobby a second match. At
the end the host's game writes statistics (`XSessionWriteStats`, twice; accepted and dropped: no
leaderboards), calls `XSessionEnd` and saves. In those 23 minutes the relay passed 106,069
packets, 5.7 MB, none larger than 1,192 bytes, and dropped none: about 80 packets and 4 KB a
second for the two players together.

People have played whole matches too: on 2026-12-03 two players in homes far apart played two
through the project's session service, with one-minute quarters, to the end: 16 and 14 minutes,
the relay passing about 9,500 packets a minute and dropping none while they played.

What exists (`docs/online-protocol.md` has the protocol, docs/runtime.md the runtime's side):
- **One UDP socket per game, connected to the service.** The game's own socket (VDP, port 1000)
  is not a host socket at all: what the game sends on it goes into that connection, addressed to
  a peer's virtual address, and what the relay passes on comes out of the game's `WSARecvFrom`.
  The middleware's three debugging sockets stay connected to nothing.
- **Virtual addresses.** The service gives each game a 10.x.y.z address when it connects. Every
  `XNADDR`, every address the game sends to and every sender it sees is made from those; no
  message of the service's carries a real address, and a test checks that.
- **The session calls** (`runtime/kernel/xsession.cpp`): create (hosting or joining), search,
  search by ID, join and leave (local and remote), modify, start, end, delete and get details, as
  requests to the service, completed the way the console completes them (overlapped). QoS: the
  host's payload is kept by the service, and a lookup returns it with a made-up ping of 30 ms.
- **A pending call can be cancelled** (`XCancelOverlapped`): it completes as aborted, and the
  reply, when it comes, writes nothing into memory the game may have freed.
- **Sign-in**: with a connection to the service the profile counts as signed in to LIVE (state 2,
  an online XUID made from this installation's identity file, the name the player chose), the
  link is up, and the "connection established" notification is sent; when the service stops
  answering, "connection lost".
- **Friend codes.** Every hosted session, public or private (Create Match, Availability: private),
  gets a six-character code from the service, which the host's log shows. A game started with
  `--online-join CODE` asks the service which session that is and tells the game it accepted an
  invitation to it (`XN_LIVE_INVITE_ACCEPTED`, then the game's `XInviteGetAcceptedInfo`): the
  game's own invitation handler does the rest, from the title screen to the lobby, with no menu
  in between. No search returns a private session. Where the host reads the code and where the
  friend types it, other than the log and the command line, is #223's first open decision.
- **What answers "no"**: voice (`XamVoiceCreate` fails, and the game goes on without a talker),
  gamer pictures, stats, ranked sessions, and any module or function the game looks up by name
  or ordinal.
- **Not for the disc's build**, and not where the 4 GB after the guest's window could not be kept
  inaccessible (#212): both say why in the log and stay offline.
- **In every build, off until the player turns it on** (2026-12-05; before then only builds
  configured with `-DBB_ONLINE=ON` had it, and the installer's builds passed OFF, while the
  encryption and the rest of "Security" were not in place). `online=1` (RecompLauncher's Online
  Play) connects to the project's service, `play.owmybackbreaker.com`, whose public key is built
  in (`runtime/settings.h`, `kProjectServer`); `online_server` and `online_server_key` name
  another. A build configured with `-DBB_ONLINE=OFF` answers `--online` and `online=1` with a
  line that says so and opens no socket.
- **Encrypted between a game and the service** (protocol version 2, 2026-12-02;
  docs/online-protocol.md). The game is given the service's public key and believes nobody else;
  each installation has a key of its own in `online_identity`, the handshake proves it holds it,
  and the XUID is a hash of the public half, so nobody can claim another installation's. Every
  packet after the handshake is sealed and numbered: one that was changed, made up or sent again
  is dropped unread. A game has to prove its address before the service does any work for it. A
  service can be told to take no game whose online code is older than a given revision
  (addition 4 of threat 9). Run: both ways by `scripts/online_test.sh`, the Windows build's
  handshake under Proton, and a wrong key, a missing key and a service that wants a newer game,
  which each leave the game offline with a line that says why.
- **The compatibility check** (the same day; "Compatibility check" above). A game's tag at the
  service is a hash of its executable and of the update's archive, in two halves; sessions of
  another tag are not found, a friend code for one says which half differs, and a game with
  files in its mods folder stays offline with a line that says why. This project's release is
  not part of it: the service's revision gate is what keeps old online code out.
- **Friend codes on screen** (the same day; docs/runtime.md, "Online play"). The host presses the
  lobby's Invite Friends (X): its game shows the code at the top of the picture and puts it on
  the clipboard. The friend presses F2, or holds View and presses Y (since 2026-12-04; it was
  the Guide button, which Steam takes too), types the code into the panel the game's own keyboard requests use, on a
  keyboard or with the controller, and a notice says how it went. That works with the game
  already running: the invitation reaches a game at its main menu the same way as one that was
  started with the code. A code is six characters of 31 (887 million); after five wrong ones an
  address waits between tries, 2 seconds doubling to ten minutes (docs/online-protocol.md).
- **The online name** (2026-12-04; docs/runtime.md, "The online name"). The first online start
  asks the player for the name other players see, in the same panel as a friend code, and
  `settings.ini` keeps it. Until then, or after Cancel, the player is `Player` and four digits. A
  name the service's word list refuses asks again, saying it isn't allowed. At the menus F3, or
  View held with X pressed, changes it: the game connects again under the new name, which the
  service checks as at the start. RecompLauncher gives a game no account name, so the game can't
  take one from it.
- **Sealed between the players** (the same day). The match traffic the service relays is sealed
  by one game for the other with keys made from a key pair each game makes per connection; the
  service passes the public halves between members of a session and holds no secret. A relay
  can't read, change, make or repeat a match packet; what a game's packet handlers are given is
  only what the other player's game sealed. The limit: the public keys come through the
  service, so this guards against a relay and the network, not against the service itself
  (docs/online-protocol.md, "The players' own keys"). Run against a relay that repeats every
  match packet, changes one in seven and adds its own (`scripts/online_test.sh --tamper`): both
  games drop all of it and the match goes on.

- **The "who's hosting" list** (the same day). In the game: Custom Match, Search, and the game's
  own Hosted Games table lists the open public matches of the same game with their hosts' names
  (the service now sends a host's name with each session, and the runtime hands it to the game
  as the property its table reads); A joins. View Gamer Card there says that there are none.
  Outside the game: the service writes the list to a file every five seconds (`--list-file`),
  and `tools/hosting_page` is a page that shows it: host's name, players, how long, friend
  code. The file has no address, XUID, session id or key in it, nothing of a private match, and
  of a match being played only that there is one. Run: `scripts/online_test.sh --list` (the
  first copy is listed in the file, the second finds it in the table and joins, and they play),
  and the page in a browser with a made-up list. The page has been at
  https://play.owmybackbreaker.com/ since 2026-12-06, and a name on it is one the service took
  (its word list, "Names").
- **Matchmaking can be switched off** at the service (`--no-matchmaking`): no search finds a
  match and the list is empty, so nobody meets a stranger, and friend codes go on working. For
  the day a hole in the game's own network code is known and not yet fixed.

- **A measured ping** (the same day; docs/online-protocol.md, "The round trip"). The service
  times each game (a token in every pong, sent straight back), and a lookup of a session is told
  the asker's round trip and the host's added up: the delay between the two players through the
  relay. The game's table draws its QOS bars from it: three green at a few milliseconds, two
  yellow at 180, one red at 450 (seen by having a test service report those numbers). Measured for real: two copies
  on one computer get 0 ms, and with a proxy between them and the service that holds every
  packet for 40 ms in each direction, 160 ms, which is the sum it should be. A game can make
  itself look slower, not faster.
- **The service, hardened as far as code goes** (the same day; docs/online-protocol.md, the
  limits and "A public instance"). One address can't fill it (8 games, 4 unfinished handshakes),
  handshakes from everyone together have a rate so that a crowd can't take the processor from
  the matches being played, it refuses to run as root or with a key others can read, logs a
  line of numbers a minute to watch it by, and three tests throw made-up packets at it. With it
  come a systemd unit that shuts it in, firewall rules and a web server's configuration for the
  list's page.

What it does not have yet, all of it step 3:
- **A public instance.** Where it runs, who has access, what it may cost and what is published
  about the data it holds are the maintainer's to decide (#223, "To decide"). It is still one
  Python process: a flood large enough stops online play while it lasts, and gives nobody
  anything else.
- **Names** are whatever a player typed, in the table and on the list's page: no filter, no
  reporting, no blocking yet (#223, "To decide").

What the game does by itself when things go wrong, as run:
- **The other player's game disappears in a match** (it was ended, no goodbye): the host's game
  notices by itself within about fifteen seconds, takes the player out of its session (`XSessionLeaveRemote`), ends and
  deletes the session and returns to the menus. The service forgets a silent game after 20
  seconds.
- **The service stops answering**: after 10 seconds the runtime tells the game the connection is
  lost, and both games show "The connection to Xbox LIVE has been lost. You are being returned to
  the title screen".
- **Ranked Match**: a session with the arbitration flag is refused at `XSessionCreate`, and the
  game shows "Failed to host session" and stays in the menu.
- **Something the other player sent stops the game's online update** (a message it can't take,
  or an update that goes round without end): the match ends, not the game
  (`runtime/online/peer_guards.h`). The game drops that message, lets go of the locks the update
  took, cuts the other player off and marks their connection for the game's own comms layer to
  end. Both games then find the other gone and return to the menus, and the one whose update was
  stopped asks its player, once out of the session, whether to report it (a report after a crash,
  docs/online-protocol.md). `scripts/online_test.sh --fault` and `--hang` run both cases.

Decided 2026-12-02 (the maintainer, on the condition that each is done securely; see threat 9
under "Security" for what that condition adds):
- **One UDP protocol for the requests and the relay**, not HTTPS as this document first said
  (unless the encryption chosen below is TLS over TCP). The
  game then holds no TLS stack, HTTP client or certificate store, and has one socket, opened
  before the game starts, so the sandbox (#213) can forbid every new socket. The service's key is
  pinned in the build. The "who's hosting" list gets its own read-only HTTPS endpoint, on the
  service's side only.
- **Encryption: a Noise handshake** (decided the same day, after TLS was weighed: "go with
  Noise"). TLS would have replaced only the handshake with the service, at the price of a large
  library with a certificate parser inside the game and a second socket for the sandbox; the
  sealing of each UDP packet and the players' own keys would have been this project's code either
  way. The handshake is `Noise_IK_25519_ChaChaPoly_BLAKE2b` unchanged (WireGuard's pattern), on
  Monocypher in the game. The maintainer's concern that Monocypher's last outside audit is from
  2020 (libsodium's is from 2017) is answered by not relying on it: the vendored copy is held to
  the RFCs' vectors and Project Wycheproof's in every CI run, only three primitives of it are
  used, behind one file (`runtime/online/crypto.cpp`) that another library could replace, and
  the service computes the same handshake with OpenSSL, so each connection checks one against
  the other. **Built** (docs/online-protocol.md, version 2): between a game and the service, and
  between the two players through the relay, with keys the relay doesn't have.
- **The service stays in Python** while the protocol changes, with one package for the ciphers;
  a rewrite (Go) is decided with the hosting. Never C++: it faces the internet.
- **Settings**: `online` (off unless the player turns it on, since on means every start contacts
  the service), `online_name`, `online_server` and the server's key, so a group can run its own.
  The flags stay for tests. All four exist (docs/runtime.md): the key is `online_server_key`.
- **Friend codes**: the host's lobby button "Invite Friends" shows the code and copies it; the
  friend types it in the overlay with the on-screen keyboard, so a controller is enough. Every
  hosted match gets a code, public ones too. A launcher field or a join link comes with the list.

## Security

On the console, only signed, unmodified consoles could send a game packets: XNet encrypted and
authenticated all title traffic, and Xbox LIVE vouched for each console. The game's packet code was
written for that, so we can't assume it checks what it reads. Here, anyone who can reach the
socket can send it anything. Threats, most severe first:

### 1. A malicious peer taking over your computer

The path: a crafted packet, then a memory bug in the game's own parser (packets, voice data, QoS
payloads, profile and gamer-picture data), then control of the guest, then control of the host
process.

What already contains it:
- Guest loads and stores are base + 32-bit address, so they stay inside the 4 GB guest window.
- There is no JIT. Guest code can't create new code, only reuse existing functions.
- An indirect call only reaches a recompiled function, an import or the runtime's report of a bad
  call (#210, done). The target is checked to be an instruction of the game's code before the
  table of host functions is read (`PPC_CALL_INDIRECT_CHECKED` in `runtime/ppc_hooks.h`, used by
  every `bctr`/`bctrl` and by the runtime where it calls a guest address: a thread's start
  routine, the graphics interrupt and audio callbacks). Before, the slot was taken from the
  target's address unchecked: a function pointer or vtable changed in guest memory, which is what
  a heap overflow usually gives, could point it into the guest heap or outside the window, and the
  host called whatever 8 bytes were there, without the table ever being written.
- The table those calls read is not in guest memory (#111, done). It is host memory outside the
  4 GB window, where no guest load or store reaches, and read-only once it is built
  (`runtime/function_table.cpp`). Before, XenonRecomp's table of host function pointers sat
  inside guest memory after the image (0x82E20000-0x83EE7D90 in the disc's build,
  0x82E30000-0x83F0ED90 in Title Update 2's), mapped read-write like the rest of the window: a
  guest write there sent the next indirect call anywhere in the host process, and a guest read
  gave away host code addresses, which defeats ASLR.
- Nothing else can be mapped straight after the window (#212, done). `mem::init` reserves 4 GB of
  inaccessible address space after the 4 GB window, so host code that runs past the window's end
  with a guest address and a guest length (both 32 bits, so by 4 GB at most) faults there, or gets
  `EFAULT` from a system call, instead of reading or writing whatever the host had put next. It
  is the net under #113's checks, not a replacement: an overrun is a crash, not a clean error,
  and offsets below the window aren't covered. Where the address space is limited so that the
  guard can't be reserved, the game runs without it and the log says so; online play will have
  to refuse to start in that case.
- A handle or a guest pointer is only used as the kind of object it names (#211, done). The guest
  chooses the number, so it can hand an import any object. Every kind has its own tag now (files
  and enumerators shared one), and one lookup, `kernel::objectAs<T>`, is the only way from a
  looked-up object to a kind. Before, `NtSetEvent`, `NtClearEvent`, `NtPulseEvent`,
  `NtReleaseSemaphore` and the `Ke*` event calls cast whatever they were given: a thread's
  address passed to `KeSetEvent` wrote the event's flag into the host `Thread` object, over part
  of a pointer it holds. Now the call answers `STATUS_OBJECT_TYPE_MISMATCH` (or does nothing, for
  a `Ke*` call) and the object stays as it was.
- A guest path stays inside the host folder its mount stands for (#112, done;
  `runtime/kernel/guest_path.h`). `..` stops at the mount's root. A component that could mean
  something other than one file or folder to the host refuses the whole path: a drive name
  (`D:`), a data stream (`file:stream`), a Windows device (`NUL`, `COM1`), a name Windows would
  change (`save.`). And a link in a mount's folder that leads out of it is not followed. The
  names of saved content, which become folders that are created and removed, go through the same
  test. Before, `..` became the parent folder with no check, so `cache:\..\..\x` or the same
  through an open save's mount read, created or overwrote any file the player could. The mods
  folder is the exception for links: it is the player's own and only read (`docs/modding.md`).
- Host code does not follow a guest buffer out of guest memory (#113, done). Where an import
  takes a pointer and a length from the game and copies, fills, scans or hands them to a system
  call, it asks `mem::span` first (or `copyIn`, `copyOut`, `fill`, `cstring`, in
  `runtime/memory.h`): a buffer that begins in the null guard or ends past the window fails the
  call, with `STATUS_ACCESS_VIOLATION` from the file imports, and nothing is read or written.
  That covers file reads and writes, paths and other strings, the printf family, saved content
  and its thumbnails, profile settings and the audio frames. The GPU and audio decoder work with
  physical addresses, and there every read and write either is checked against the 512 MB of
  physical memory or has a length bounded by a field's width, with a `static_assert` beside it
  that the bound fits in the window. Before, `NtReadFile` with a buffer near the top of the
  window read the file over whatever the host had mapped after it.

What doesn't, with no issue yet. The six found before any networking are done (above); these two
are about what the host does with guest data once it has it:
- **Other host code that parses guest data**: the PM4 command processor, the shader translator,
  texture untiling and the FFmpeg XMA decoder. Offline they only see the game's own data. Fuzzing
  them would be worth it. No issue yet.
- **The build has no hardening options.** No stack protector and no `_FORTIFY_SOURCE` for the
  runtime (`CMakeLists.txt` sets neither, and the portable build imports no `__stack_chk_fail`).
  The portable build is position independent; a plain developer build is not. No issue yet.

**The game's own parsers** are where a takeover would start, and the list above only limits what
comes after. The recompiled game is ordinary host code, so its packet handlers can be called
directly with made-up input: #214 fuzzes them (both roles, every session packet type and every
game message that crosses the network, the QoS payload, and whatever else a peer supplies), and
each packet the game mishandles gets a check in front of the game. Where the game mishandles a message
only by reading or writing through a pointer it never got (the first 64 KB of guest memory, which
the runtime keeps inaccessible as the console does), or goes round without end on one, the match
ends and the game goes on: in a match its online update runs under a guard that catches that fault,
or a comms update still going after 5 seconds, drops the message and ends the match
(`runtime/online/peer_guards.h`; "What the game does by itself when things go wrong").

**What a hijacked game can still do through the imports it is meant to have**: read and write
the files in its mounts (saves, cache), and use its socket. So the socket layer lets the game
reach the session's peers and the session service and nothing else, whatever address the guest
asks for; otherwise the game could be used to reach other computers on the player's network.

Defense in depth (#213): the game runs in a sandbox while online play is on, so that even a full
takeover can't read the rest of the home folder, start a program or reach other computers.

#### The sandbox (#213)

Every start, offline too: what a game taken over online writes (saves, settings, the caches) is
read by the next start, and an offline start outside the sandbox would undo it (the maintainer,
2026-12-03; it was online only before). Where it can't be set up, the game goes on with a warning in
the log, and online on the screen too. Offline the steps come at the same point of the start, and
the network rules are simply that there is none. `runtime/sandbox.cpp` (Linux),
`runtime/sandbox_windows.cpp`.

**Linux**, applied by the game to itself, so it works the same from the AppImage, an installed
game, Steam or the Steam Deck. Two steps:

1. Once online play has its socket to the session service and before anything is read from it,
   and before the runtime starts its own threads:
   - **Files** (Landlock). Read: the game's files, the update, the system's libraries, drivers and
     their settings (`/usr`, `/etc`, `/sys`, ...) and the libraries the installed Vulkan layers name
     (the Steam overlay's, MangoHud), each file alone, and the player's folder. Read and write only
     where the game writes: saves, logs, achievements, screenshots, captures, the settings file, the
     game's shader cache and the drivers' own. Not `install` (the installer puts the program and
     the game's files there) nor `mods` (a file there replaces the disc's at every later start), nor
     a new folder beside them. `--audio-dump`'s file is allowed alone.
     Devices: the GPU, sound, `/dev/input` and the controllers plugged in at start (`hidraw`); not
     `/dev` as a whole, since `/dev/uinput` would let a program type into other windows. The rest of
     the home folder can't be read, listed or written. No rule is given for anything that holds the
     home folder, whatever a link leads to (Fedora's `/run/host` is `/`).
   - **Network** (Landlock): no TCP from version 4 of Landlock; from version 10, UDP only to the
     address the game's socket was connected to. Offline there is no socket, and none can be made.
   - **System calls** (seccomp, every thread): no starting a program (`execve`, `fork`, a `clone`
     that isn't a thread), no new internet sockets nor local datagram ones, no `sendto` to an
     address, no debugging or reading another process, no handle on one (`pidfd_open`), no
     signals but plain ones to itself (`kill` and `tgkill` name its own process; none whose details
     the sender writes, `rt_sigqueueinfo`, which could pass for a fault), no listening socket, no
     mounts, namespaces, kernel modules, BPF, `io_uring` or `userfaultfd`. A refused call fails
     with `EPERM` (not a signal: libraries make some calls with every signal blocked, and a
     blocked signal from the filter ends the process).
   - **D-Bus**: the game is pointed at no bus. The session bus can start programs outside any
     sandbox (the service manager is on it), so SDL goes without it: the screen saver is no longer
     held off that way (Wayland's own way still works).
2. Once the first frame is on the screen, when the window, audio and the GPU's swapchain have
   connected: no new local sockets or connections, and nothing bound.

On a kernel that can't add running threads to Landlock, threads started earlier are outside the
file rules: the runtime's own start after step 1, and the log's mirror, which runs from the first
line, adds itself. What each kernel has, and what the log says, is in the `[sandbox]` lines:

| Landlock version | Linux | adds |
|---|---|---|
| 1 | 5.13 | files |
| 2, 3 | 5.19, 6.2 | renames between folders, truncating |
| 4 | 6.7 | TCP |
| 5 | 6.10 | devices' controls (`ioctl`) |
| 6 | 6.12 | no signals to other processes (the system call filter refuses them on any kernel) |
| 8 | later | adding the threads already running |
| 9 | later | local sockets by path (until step 2) |
| 10 | later | UDP |

**Windows**, applied by the game to itself too, with nothing that needs an administrator:

1. Before the first packet: a job object the game puts itself in, whose handle it closes, so nothing
   can loosen it. It starts no other program, can't read the clipboard (it can still write it: a
   notice can copy a friend code), change the display's mode or the system's settings, switch
   desktops or log the user off. No DLL is loaded from a network share or from a file labelled
   Low, so after step 2 not from one the game wrote. A game started from Steam is in a job
   already, and Windows puts a process in a second job only if that one sets no limits on the
   clipboard and the desktop: there the job only keeps other programs from starting, and the log
   says so (`started in a job already (by steam.exe)`).
2. Once the first frame is on the screen: the game labels the folders it writes in Low (saves,
   logs, achievements, screenshots, captures, the shader cache, `settings.ini`; not the player's
   folder as a whole, which holds `install` and `mods`) and lowers its own integrity level to Low. Windows then refuses
   it writing anywhere else, the user's registry, opening other programs' processes and sending
   their windows messages or input. If a folder can't be labelled, the game stays as it is (saves
   would fail otherwise) and warns. The pipeline cache (`pipelines.bin`) moved into the `spirv`
   folder for this, since the player's folder isn't writable as a whole.

What it does not cover:
- **Windows: reading the user's files, and the network.** A game taken over can read what the
  user can and send to any address, the home network's included. Only an AppContainer stops both
  (the game would start itself again inside one, with its folders given to it); it is next, once
  it is known which drivers, controllers and overlays work inside one. Limiting which addresses
  it sends to needs an administrator either way. The labelled folders stay Low, so other
  low-integrity programs can write in them too.
- Before Landlock version 10, UDP: a game taken over can still send over its one socket to any
  address, with `sendmsg` or by connecting it again, whose addresses a system call filter can't
  read. Before version 4, TCP to anywhere the same way, over that socket's copy.
- Before step 2, connections to local sockets: by path from Landlock version 9 only to the window,
  audio and launcher, before that to any (the buses among them); in the abstract namespace to any,
  on every kernel, and no file permission guards a name there. An X server may listen on nothing
  else (gamescope's), and the X library (every released libxcb) tries the abstract name first and
  doesn't fall back to the path when it is refused, so the window would not open. No match traffic arrives before
  step 2 (a session is joined through the menus); what is read before it is the game's own files
  and the caches (the pipeline cache is handed to the GPU's driver as the game starts).
- Harmless, as far as is known: a pair of connected local sockets (`socketpair`), a name in the
  abstract namespace bound but not listened on, and a socket for the kernel's device notices, which
  only the kernel can send on.
- What the game is already connected to: the window system (on an X11 desktop, a program with a
  connection to it can type into other windows; Wayland doesn't let it), the audio server (it can
  record) and RecompLauncher.
- What it is allowed: saves, settings and the caches can be changed, and the next start reads them
  (inside the sandbox too); the system's files that anyone can read.
- Without D-Bus, on any start: the screen saver isn't held off that way (Wayland's own way and
  gamescope still work), and input methods that run over D-Bus (IBus, Fcitx) don't reach the game's
  text entry; typing plain letters works.

`--sandbox-check` makes the game act as one taken over would and log what stopped each step;
`--no-sandbox` turns it off, to find out whether it is what breaks something (docs/testing.md).

### 2. Strangers injecting packets

The runtime puts back what XNet provided. Only peers the session service admitted can talk to a
session. Each gets a per-session key, and every packet is encrypted and authenticated (which
protocol and library is open: "The LAN proof"). Anything else is dropped before the game sees it. Packet
sizes are capped as on the console, and rates are limited. This doesn't protect against a
malicious player inside your own session, so threat 1 still needs fixing.

The same layer is what limits where the game can send: a guest socket is not a host socket, and
the runtime only forwards to the endpoints the session service gave it for this session.

### 3. Your IP address

With direct peer-to-peer, the players in a session would see each other's IP addresses: a
denial-of-service attack on a home connection and a rough location. So there is none (decided
2026-12-01): match traffic goes through the project's relay, a player's computer only ever
connects to the service, and no player learns another's address. The service sees everyone's. It
keeps as little as it can, briefly, and says what it keeps (docs/privacy.md).

### 4. Opening the router

Not needed. Players connect out to the relay, so nothing has to reach a player's computer from
outside: no UPnP (which opens a port to the whole internet, through router code with bugs of its
own) and no hole punching.

### 5. Running the session service

The project runs it (decided 2026-12-01), which means someone pays for it, watches it and answers
for it, and it faces the internet. With the relay, online play depends on it being up.
- one encrypted UDP protocol for the game (decided 2026-12-02, "The LAN proof"; this said HTTPS
  before, and TLS for the requests is one of the three ways still open there) and HTTPS for the
  list's page only; rate limits per IP, size limits on everything it
  stores
- player names and session descriptions are free text: a word filter (the game asks for string
  verification anyway) and a way to report abuse
- store the minimum (IP, session properties, heartbeat) and keep logs briefly; a public instance
  has privacy obligations (GDPR for EU players)
- the server's address and key are settings in `settings.ini` (decided 2026-12-02), so that a
  group can run its own when the project's is down or gone
- it's the project's own service: no Microsoft or Xbox LIVE names or logos, and it never connects
  to Microsoft's servers

### 6. Identity, cheating and rankings

No console certificate or Microsoft account stands behind a player. An XUID is a 64-bit number
anyone can claim, and the host runs the simulation, so a modified host can change the match. Ranked
matches, TrueSkill and leaderboards can't be trusted. Start with player matches only. Leaderboards
come later if at all, labelled unverified. Optional: a key pair per installation registered with
the session service, so names can't be impersonated.

### 7. Voice chat

Microphone capture is off by default, with push-to-talk and per-player mute. Voice packets get the
same encryption as game data.

### 8. Legal

Each player needs their own copy of the game (the build needs their disc), and the service carries
no game content. The game's menus say "Xbox LIVE"; that's the game's own text and stays. The
service and the project's own UI don't use Microsoft's names or logos.

### 9. Attackers with AI tools

Raised by the maintainer on 2026-12-02. What it changes is cost: reading a 2010 game's packet
code, writing a fuzzer for it, reading this project's source and every fix it publishes, and
running many made-up players at once are all cheap now. So assume that every mistake in the
game's packet handling will be found by someone, that a published fix tells them where it was,
and that whoever joins a public match may be a program. The rest of this section already
assumes a hostile peer; these are the additions (agreed 2026-12-02), each with where it stands
on 2026-12-06:
- **The only hostile bytes the game reads are match packets from a player in its own session.**
  The game talks to the pinned service and to nothing else, and what the relay passes on is
  accepted only with the session's key. That is the whole surface, and it stays that way.
  *Built.*
- **A validator in front of the game**, not only fixes for what the fuzzing finds (#214): for
  each packet type and game message, the sizes and ranges a real game produces, checked in the
  runtime before the game's handler sees the packet, and everything unknown dropped. Finding
  every bug in the game's code can't be finished; saying what a valid packet is can. *In part:*
  the QoS payload (`qos_payload.h`) is checked, and every match datagram down to its packets
  (`runtime/online/packet_check.h`, 2026-12-06): the framing, each packet's type by the side that
  receives it, its reliable bit and its length, with packed data unpacked by the runtime rather
  than the game ("The game's packets"). The sizes and ranges inside the game's messages are not
  checked yet.
- **The same tools first, on our side**: an adversarial read of every handler #108 lists, of the
  imports a hijacked game could call and of the runtime's own online code, before strangers can
  meet. Fuzzing covers the imports and the online client as well as the game's handlers. *In
  part:* the game's handlers are fuzzed (`tests/fuzz`: the QoS payload, unpacking, receiving as
  host and as client), and what they still get wrong ends the match, not the game
  (`peer_guards.h`); the read and the fuzzing of the imports and the online client are still to
  do (#214).
- **Strangers last.** Friend codes come first: a player then only meets someone they gave a code
  to. Quick match and the list stayed switched off at the service until the sandbox (#213) was done
  and the ban list and the reports the service can check worked (decided 2026-12-03; see 10), and
  opened with online revision 3, once what the other player sends that stops a game's online
  update ends the match rather than the game (decided 2026-12-06). *Done.*
- **A minimum version at the service.** A game says which release it is, and the service refuses
  one with a known hole, with a message to update. A modified game can lie; an honest player with
  an old one is kept out of reach. The service can also switch matchmaking off altogether.
  *Built* (`--min-revision`, `--no-matchmaking`); an old game says UPDATE THE GAME on the screen
  (from the release after v0.6.0; v0.6.0 and older say it in the log only).
- **Fixes before details.** A private way to report (SECURITY.md, GitHub's private reports); a
  hole is fixed, released and made the minimum version before what it was is written down
  anywhere public. The game's own bugs are also the console's and Xenia netplay's. *Built*
  (SECURITY.md).
- **Programs as players**: limits per address on new games, sessions joined and codes tried, with
  a wait that grows on wrong codes; a game that the validator catches sending bad packets is
  reported to the service, and the report goes to a person (10). *Built*, but for sessions
  joined: games and new installations per address and network, the growing wait on wrong codes,
  and the reports the service can check.
- **Build hardening** for the runtime and the game on both systems (stack protection, hardened
  library checks, position-independent code, control-flow checks where the compilers have them).
  *Not done.*
- **The service** stays small and in a memory-safe language, parses fixed binary records only,
  keeps nothing on disk but its key and what moderation needs (10), and runs alone and
  unprivileged. A flood can still take it down: that costs play, not anyone's computer or
  address. *Built* (`packaging/service`).

What this does not give: a proof. It is layers: keep strangers out, check before the game
parses, contain what gets through (the guest's window, the checks of #210 to #213, the sandbox),
and close a hole for everyone on the day it is known. Cheating is not prevented at all: the host
simulates the match, which is why there are no ranked matches.

### 10. Moderation

Whoever plays with strangers can meet someone who means harm, and on a service anyone can join,
someone who was sent away can come back under a new name. Decided by the maintainer on
2026-12-03:
- **No outside accounts**, at least for now: the community is small. Players who want to find
  each other do it on a Discord server and play by friend code. A game's identity stays its own
  key (`online_identity`), with nothing linking it to a person.
- **Quick Match is not held back for new players.** Not everyone will use the Discord, so a new
  installation gets no waiting period and no number of matches to play before it can meet
  strangers. To make a new identity cost something, the plan is a one-time proof of work when
  the game first connects (memory-hard, so a graphics card doesn't make it cheap) and a limit on
  new identities from one range of addresses. Both were built on 2026-12-04 (below).
- **Bans are kept by the service**, never by the game. The service reads a ban list
  (`--ban-file`, written with `tools/ban.py`; docs/online-protocol.md, "Bans"). A ban names a
  game by a 128-bit hash of its key, not by its XUID, and covers either matches with strangers
  (Quick Match and the list, in both directions; friend codes still work) or the whole service.
  A game is told which, and for how long, in its own log. **Built 2026-12-03.**
- **Names**: the service refuses a name with a word on its list (`--names-file`, kept on the
  server, not in the repository), and a ban can hide a name instead of sending its game away:
  others see `Player` and four digits, and its player is told on the screen
  (docs/online-protocol.md, "Names"). A reported name is hidden by a maintainer, like every
  other report. **Built 2026-12-04.**
- **The service may keep what moderation needs on disk**: the ban list, and what the limit per
  network needs. **New installations, built 2026-12-04**: a new identity plays friends by friend
  code at once and strangers once it has solved a puzzle (Argon2id, about a minute of one core,
  once, in the background while its player is in the menus); at most 5 new installations a week
  are let in from one network (/24, /56), and a network a banned installation came from lets in
  no new one for 30 days (docs/online-protocol.md, "New installations"). The service keeps the
  identities it let in, and a network for a week (30 days for a closed one). The privacy
  statement (docs/privacy.md) says so.
- **No report bans anyone by itself.** A report the service can check (the game's runtime saw
  a datagram that opened with the players' key and failed its checks, and the relay's short
  record shows the other player sent it) is flagged for review the same as one it can't check
  (a crash, a name, how someone played). A maintainer reviews every flagged report before there
  is a ban. **Built 2026-12-04**: the runtime reports such a datagram by itself, and the game's
  Player Review asks the player what happened (docs/online-protocol.md, "Reports"); the service
  keeps both in `--reports-file`, and `tools/reports.py` reads them. **A report after a crash,
  built 2026-12-04**: a game that crashes in a match with another player leaves a note, and its
  next start asks the player whether to report it (most crashes are the game's own bugs, so it
  is never sent unasked). The service checks only that the two played that match: it remembers
  each installation's last 8 matches for a day, in memory, for this. **Report notices, built
  2026-12-04**: each report kept puts a line in the moderators' Discord channel (its kind and
  whom it is about, nothing the player wrote), so nobody has to watch the server for them.
  **Reporting a player who left, built 2026-12-04**: the game's Player Review is on the results
  screen of a whole match only, and a match the other player leaves goes back to the menus
  without it (the maintainer's test with the Steam Deck). At the menus, View held with B pressed
  (F4) reports the other player this game was last in a session with, and a notice (MATCH OVER)
  says so when a match ends or the other player is gone from it: the console's Recent Players,
  one deep.
- **Quick Match and the list open** only when the ban list and these reports work, and after
  the sandbox (#213). They opened with online revision 3, and the service asks for 4 since the
  runtime checks the other player's packets and both machines keep 1/30 s a frame in a session:
  `packaging/service` runs it with Quick Match on and `--min-revision 4`, and the list is on
  https://play.owmybackbreaker.com/.

## Order of work

All of it waits until the game is complete offline. The issues carry the label
`after the game is done`.

0. **Research**, on the Title Update 2 build (`build-tu2`). No network code needed.
   - Done (#108): the netcode model is host-authoritative ("How a match is played over the
     network"), an offline match builds and sends none of it, and every packet type and message
     has its handler listed for #214.
   - Done (#109): the calls the online menus make, in order, how far the menus get with sign-in
     reported as LIVE (the pregame lobby), where the game sends, what a peer supplies, and the
     game's place on Xenia netplay's list.
   - Verify local multiplayer with two controllers (option 1), then write up streamed play
     (option 2). (#110)
1. **Security prerequisites**, before any networking is merged, all done: check indirect-call
   targets (#210) and move the call table out of guest memory (#111), clamp guest paths (#112),
   a checked guest-buffer helper (#113) with a guard after the window (#212), handle type checks
   (#211). The sandbox (#213) and the fuzzing of the game's packet handlers (#214, which needs
   #108's result) come before step 3: the LAN proof can run without them, play with strangers
   can't.
2. **LAN proof**, done 2026-12-02 ("The LAN proof"): two instances on one machine, a local
   session service, plain sockets, the signed-in state. From the Xbox LIVE menu to a pregame
   lobby, then a kickoff and downs; a Windows copy (under Proton) against a Linux host as well.
   Since then: two computers (a PC and a Steam Deck) through the public service, and Windows
   itself connected to it.
3. **Internet play** (#223): the project's session service and relay, encryption end to end,
   friend codes, quick match, the compatibility check. The sandbox (#213) and the fuzzing (#214)
   come before a public instance.
4. **The "who's hosting" list**: the game's own Hosted Games table, and a web page (built; the
   page is hosted with the public service).
5. **Later, if at all**: voice, stats and leaderboards (unverified), friends.

## Open questions

1. Is in-match play host-authoritative or lockstep? Answered (#108): host-authoritative. The
   host simulates and sends state, the client sends its controllers. Linux against Windows and
   two releases of this project can play each other as far as the model goes. Two instances
   on Linux have played downs against each other, and so have the Windows build (run under
   Proton) and a Linux host (the LAN proof).
2. Which ports and socket types does the game ask for? Answered (#109): one UDP socket with the
   VDP protocol (254) on port 1000 for the match, and nothing else of its own. The three TCP
   sockets it also opens are the middleware's debugging tools ("Where the game sends").
3. Does starting a player match need arbitration or a stats session, or only ranked? Narrowed
   (#109): arbitration is for ranked only, in the session's flags (0x43F against 0x42F) and in
   the steps that start it. Stats are asked for in both kinds of session (the flag is set, and
   the lobby reads stats), and a finished player match does write them (seen in the LAN
   proof: `XSessionWriteStats` twice, then `XSessionEnd`). The runtime accepts the write and
   drops it.
4. How good can latency get? Reviews criticized the original online play, so the best case may be
   "as it was in 2010".
5. Did a title update change the network code? Partly answered: Title Update 2 has another set of
   game messages than the disc ("What the game already has"), so online play is for the update
   only. Those messages are what the host sends in every frame (#108), so a disc build and an
   updated one could not play a match together. What else the update changed in the network
   code isn't known.
6. Who runs the public session service? Answered: the project, one public instance, with a relay
   that hides players' addresses from each other. The rest is answered too (#223): a code is
   entered in the game's own text panel (View and Y, or F2), the list is the game's Hosted Games
   table and https://play.owmybackbreaker.com/, the relay runs in the service, the server stays a
   setting (`online_server`, the project's when empty), and the service runs on one small
   Lightsail instance at play.owmybackbreaker.com, watched by its own alerts and from outside
   (docs/online-protocol.md, "Outside watch").
7. Which sandbox on Windows (#213)? Where none can be set up, online play goes on with a warning
   (answered 2026-12-03). A job object and low integrity for now ("The sandbox (#213)"); an
   AppContainer next.
8. Mods online: none at all, or the same on both sides ("Compatibility check")? Answered
   2026-12-02: none to start with.

## Sources

- [Backbreaker (video game), Wikipedia](https://en.wikipedia.org/wiki/Backbreaker_(video_game)):
  online Exhibition and Tackle Alley, reception of the online play
- [Backbreaker official fact sheet](https://www.osftw.com/press/166/backbreaker-official-fact-sheet):
  competitive and co-op play online, live and split-screen
- [Xenia Canary netplay fork](https://github.com/AdrianCassar/xenia-canary) and its
  [config wiki](https://github.com/AdrianCassar/xenia-canary/wiki/Config-Setup): Xenia Web
  Services, UPnP off by default, network modes. Its
  [`xgi_app.cc`](https://github.com/AdrianCassar/xenia-canary/blob/netplay_canary_experimental/src/xenia/kernel/xam/apps/xgi_app.cc)
  names the XSession message numbers and
  [`xsession.h`](https://github.com/AdrianCassar/xenia-canary/blob/netplay_canary_experimental/src/xenia/kernel/xsession.h)
  the session flags
- [Xenia netplay compatibility list](https://xenia-netplay-2a0298c0e3f4.herokuapp.com/compatibility):
  Backbreaker's entry, read 2026-12-01
- [Xbox network, Emulation General Wiki](https://emulation.gametechwiki.com/index.php/Xbox_network):
  overview of Xbox LIVE replacements
- [Xbox 360 XLink Kai setup](https://teamxlink.co.uk/wiki/Xbox_360_XLink_Kai_Setup): system-link
  tunneling and its limits
