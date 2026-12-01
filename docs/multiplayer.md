# Online multiplayer: feasibility and security - 2026-11-15

Research for roadmap phase 12, the last phase. Nothing here is implemented: the runtime has
only ever run offline (`runtime/kernel/xnet.cpp`, see docs/runtime.md).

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
- **In-match traffic looks host-authoritative.** `kGameMessage_Sync_Ai`, `_Sync_Match`,
  `_Sync_Referee` (`_Clocks`, `_GameFlags`), `_Sync_Team`, `Player_Standard`, `Ball_Standard`,
  `Camera_Update`, `PlaySound`, and controllers tagged by where they are
  (`CONTROLLER_LOCATION_TYPE_LOCAL`, `_LOCAL_NETWORK`, `_REMOTE_NETWORK`). That reads like the
  host simulating the match and sending its state, with the client sending its controller.
  **Not confirmed:** these may be an internal message bus that is also forwarded over the network.
  Open question 1.
- **Title Update 2 has another message set.** The same search in `game/extracted/tu2/default.pe`:
  the disc's `kGameMessage_PlayMusic`, `_PlaySound`, `_PlaySpeech` and `_StopMusic` are gone and
  `kGameMessage_AudioEvent` is new; the other names, and all the session packet types
  (`kNmgCommsPacketType_*`), are in both. So the two versions can't be assumed to understand each
  other, whatever else the update changed in the network code (open question 5).
- **No system link.** No "system link" text in the executable (ASCII or UTF-16) or the disc's
  loose files, and no source mentions it. (The packed archives may be compressed, so that part of
  the search is weaker.) Without system link, LAN tunneling like XLink Kai has nothing to carry,
  and the Xbox LIVE side has to be stood in for.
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

1. **Real sockets** in `xnet.cpp`, as docs/runtime.md sketches: a host socket per guest socket,
   readiness reported through `kernel::waitForObjects`. VDP sockets (the console's
   game-data-plus-voice UDP) become UDP with their header kept.
2. **XNet addressing.** On the console, an `XNADDR` and the IN_ADDR that `XNetXnAddrToInAddr`
   returns are addresses of secure associations that the system maps to real peers. The runtime
   does that mapping: each peer gets a virtual address, and the socket layer sends what the game
   addresses to it to the relay, marked for that peer (the game never has a peer's real address,
   and neither does the player's computer).
3. **XSession and QoS.** The messages behind `XMsgStartIORequest` (create, search, search by ID,
   join/leave local and remote, modify, start, end, delete, get details, arbitration register)
   become calls to the session service. A QoS lookup returns the host's published payload (the
   game parses it: "found [%u] contexts in QoS payload") and a measured ping.
4. **Online sign-in.** The local profile signed in to LIVE, an online XUID, the multiplayer and
   communication privileges granted, a gamertag taken from settings.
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
  packets along and can neither read nor change them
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
3. **A "who's hosting" list** outside the game (a web page, the launcher, or the overlay: to
   decide), showing open public sessions without any address. Joining from it starts the game
   into that session by the same invite path. If the game's own Hosted Games table is reachable
   in its menus (#109), the service fills it as well.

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
  (docs/modding.md), and the two sides would then not have the same play behind a number. To
  decide: no online play with mods at all, or both sides compare a hash of what their mods folders
  replace. Start with none.
- **This project's release**, if #108 finds that both sides simulate (see "Why the topology
  matters" above); otherwise it is only shown, for bug reports.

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
each packet the game mishandles gets a check in front of the game.

**What a hijacked game can still do through the imports it is meant to have**: read and write
the files in its mounts (saves, cache), and use its socket. So the socket layer lets the game
reach the session's peers and the session service and nothing else, whatever address the guest
asks for; otherwise the game could be used to reach other computers on the player's network.

Defense in depth (#213): run the game in a sandbox that allows only the game directory, its saves,
the GPU, audio, input and its one network socket. On Linux, Landlock and seccomp applied by the
game to itself, or a bubblewrap / Flatpak wrapper; on Windows, an AppContainer or a restricted
token with a job object. Which, and what the game does where none can be set up, is decided in
the issue. Then even a full takeover can't read the rest of the home directory.

### 2. Strangers injecting packets

The runtime puts back what XNet provided. Only peers the session service admitted can talk to a
session. Each gets a per-session key, and every packet is encrypted and authenticated (libsodium
or the Noise protocol, for example). Anything else is dropped before the game sees it. Packet
sizes are capped as on the console, and rates are limited. This doesn't protect against a
malicious player inside your own session, so threat 1 still needs fixing.

The same layer is what limits where the game can send: a guest socket is not a host socket, and
the runtime only forwards to the endpoints the session service gave it for this session.

### 3. Your IP address

With direct peer-to-peer, the players in a session would see each other's IP addresses: a
denial-of-service attack on a home connection and a rough location. So there is none (decided
2026-12-01): match traffic goes through the project's relay, a player's computer only ever
connects to the service, and no player learns another's address. The service sees everyone's. It
keeps as little as it can, briefly, and says what it keeps.

### 4. Opening the router

Not needed. Players connect out to the relay, so nothing has to reach a player's computer from
outside: no UPnP (which opens a port to the whole internet, through router code with bugs of its
own) and no hole punching.

### 5. Running the session service

The project runs it (decided 2026-12-01), which means someone pays for it, watches it and answers
for it, and it faces the internet. With the relay, online play depends on it being up.
- HTTPS only, rate limits per IP, size limits on everything it stores
- player names and session descriptions are free text: a word filter (the game asks for string
  verification anyway) and a way to report abuse
- store the minimum (IP, session properties, heartbeat) and keep logs briefly; a public instance
  has privacy obligations (GDPR for EU players)
- whether the server address stays a setting in `settings.ini`, so that a group can run its own
  when the project's is down or gone, is still to decide (#223; proposed: yes)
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

## Order of work

All of it waits until the game is complete offline. The issues carry the label
`after the game is done`.

0. **Research**, on the Title Update 2 build (`build-tu2`). No network code needed.
   - Confirm the netcode model: follow `kGameMessage_Sync_*` and `kGameMessage_Controller_Standard`
     in the code (`tools/fninfo.py`, `GUEST_TRACE`). Does an offline match already route those
     messages through the comms layer? Also list which function handles each packet type, for
     #214. (#108)
   - List every XSession message, XNet call and sign-in check the online menus make, with the
     existing import logging, every address the game sends to and every buffer a peer supplies,
     and check whether Backbreaker is on Xenia netplay's compatibility list. (#109)
   - Verify local multiplayer with two controllers (option 1), then write up streamed play
     (option 2). (#110)
1. **Security prerequisites**, before any networking is merged, all done: check indirect-call
   targets (#210) and move the call table out of guest memory (#111), clamp guest paths (#112),
   a checked guest-buffer helper (#113) with a guard after the window (#212), handle type checks
   (#211). The sandbox (#213) and the fuzzing of the game's packet handlers (#214, which needs
   #108's result) come before step 3: the LAN proof can run without them, play with strangers
   can't.
2. **LAN proof**: two instances on one machine or LAN, a local session service, plain sockets, the
   signed-in state. Goal: from the Xbox LIVE menu to a pregame lobby, then a kickoff.
3. **Internet play** (#223): the project's session service and relay, encryption end to end,
   friend codes, quick match, the compatibility check. The sandbox (#213) and the fuzzing (#214)
   come before a public instance.
4. **The "who's hosting" list**, and the game's own Hosted Games table if its menus reach it.
5. **Later, if at all**: voice, stats and leaderboards (unverified), friends.

## Open questions

1. Is in-match play host-authoritative or lockstep? If both sides simulate, both need the same
   release of this project, and Linux against Windows has to be tested or refused (#108).
2. Which ports and socket types does the game ask for? The import logging shows that.
3. Does starting a player match need arbitration or a stats session, or only ranked?
4. How good can latency get? Reviews criticized the original online play, so the best case may be
   "as it was in 2010".
5. Did a title update change the network code? Partly answered: Title Update 2 has another set of
   game messages than the disc ("What the game already has"), so online play is for the update
   only. What else it changed in the network code isn't known.
6. Who runs the public session service? Answered: the project, one public instance, with a relay
   that hides players' addresses from each other. What is still open about it is in #223: where
   a code is entered and the list shown, where the relay runs, whether the server address stays
   a setting, and how it is hosted and watched.
7. Which sandbox on Windows, and what happens where none can be set up: no online play, or a
   warning (#213)?
8. Mods online: none at all, or the same on both sides ("Compatibility check")?

## Sources

- [Backbreaker (video game), Wikipedia](https://en.wikipedia.org/wiki/Backbreaker_(video_game)):
  online Exhibition and Tackle Alley, reception of the online play
- [Backbreaker official fact sheet](https://www.osftw.com/press/166/backbreaker-official-fact-sheet):
  competitive and co-op play online, live and split-screen
- [Xenia Canary netplay fork](https://github.com/AdrianCassar/xenia-canary) and its
  [config wiki](https://github.com/AdrianCassar/xenia-canary/wiki/Config-Setup): Xenia Web
  Services, UPnP off by default, network modes
- [Xbox network, Emulation General Wiki](https://emulation.gametechwiki.com/index.php/Xbox_network):
  overview of Xbox LIVE replacements
- [Xbox 360 XLink Kai setup](https://teamxlink.co.uk/wiki/Xbox_360_XLink_Kai_Setup): system-link
  tunneling and its limits
