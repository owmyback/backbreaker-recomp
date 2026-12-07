# A test match between people

Before a release changes online play, people play it: two players, each with their own disc and
Title Update 2, on Linux and Windows, through a session service somebody runs on a small rented
server (or the project's, `play.owmybackbreaker.com`). What the tests on one computer can't show
comes out there: real networks between two homes, the Windows build against the Linux one, a whole
match to the final whistle, and what people do (quit in the middle, ask for a rematch, take a while
in a menu). The games and the service log what happened, and each game can record every match
datagram it receives, so the match comes back as data: `tools/online_test_check.py` reads it all
(step 5).

It takes two players, an hour or two, and a server for that time. Friend codes are all the
service offers unless it is told otherwise (step 4 does, for a while).

## 1. The test installers

From a checkout with nothing uncommitted (the game's first log line names the commit, and a
`-dirty` one can't be told apart from the next), on Linux:

    packaging/installer/build_installer.sh --online-test
    packaging/installer/build_installer_windows.sh --online-test

They make `build-installer-online-test/Backbreaker-Recompiled-online-test-x86_64.AppImage` and
`build-installer-windows-online-test/Backbreaker-Recompiled-online-test-windows-x86_64.zip`. Build
both from the same commit. Like the release's installers they hold no game: each player's
installer builds the game from that player's disc, with the release's kit. Unlike them, they
install the game apart from the normal one: they are for the people testing a build before it is
released, and the release workflow never makes them.

What the online test installer does differently:

- It installs the game to `install-online-test` beside the normal game's `install`
  (`~/.local/share/backbreaker-recomp/`, `%LOCALAPPDATA%\backbreaker-recomp\`), never over it,
  and adds it to no menu and no Steam library. It says so when it starts.
- It carries no `recomplauncher.json`: RecompLauncher can't take it for the game or an update.
- It shares the rest with the normal game: the update folder (where Title Update 2's package
  is), the saves, the settings, the logs, and the game's online identity (`online_identity`).

## 2. The server

Any Linux machine with a public IPv4 address will do; this is Amazon Lightsail, a few dollars a
month billed by the hour, deleted afterwards. The service needs little: one processor, 512 MB,
one UDP port.

**The instance.** In the Lightsail console: Create instance, a region between the two players
(the relay carries every packet, so each player's round trip is to the server and back), Linux,
"OS Only", Ubuntu 24.04 LTS, and the smallest plan that has a public IPv4 address (an IPv6-only
plan won't do: the service and the games speak IPv4). Name it, create it.

**A static IP.** Networking, Create static IP, attach it to the instance. Without one the address
changes whenever the instance is stopped, and the players' launch files (step 3) would need the
new one. An attached static IP costs nothing; one left unattached does, so release it when the
instance is deleted (step 6).

**Its firewall.** The instance's Networking tab, IPv4 Firewall. Add a rule: Custom, UDP, port
31000, restricted to the two players' home addresses (what https://checkip.amazonaws.com says
on each player's network) so nobody else reaches the service. Delete the HTTP rule: the "who's
hosting" page (below) is optional and adds its own. Restrict SSH to your own address, keeping
"Allow Lightsail browser SSH" if you use the console's browser terminal.

**The service.** Four files of the service and two for the machine go to the instance. They are
on the branch the test installers were built from (`phase-12-lan-proof` until online play is
merged), so copy them from that branch's checkout: a checkout of `main` doesn't have them yet. The key is the one the instance was made with: Lightsail's
default key (Account, SSH keys; `LightsailDefaultKey-REGION.pem`) or one you made, whatever its
file is called. Keep it out of the checkout, in `~/.ssh`, readable by you alone, or ssh refuses it:

    mv ~/Downloads/KEY.pem ~/.ssh/ && chmod 600 ~/.ssh/KEY.pem
    cd /path/to/the/branch/checkout
    scp -i ~/.ssh/KEY.pem tools/session_service.py tools/online_noise.py tools/ban.py tools/reports.py \
        packaging/service/backbreaker-session.service packaging/service/nftables.conf ubuntu@SERVER_IP:

The user is `ubuntu`, and the colon at the end means its home folder. The first connection asks
whether to trust the instance's key; the browser terminal's `ssh-keygen -lf
/etc/ssh/ssh_host_ed25519_key.pub` prints the fingerprint to compare. Or, without scp and the key
file, fetch them on the instance itself (the repository is public), in the browser terminal:

    git clone --depth 1 --branch BRANCH https://github.com/owmyback/backbreaker-recomp.git
    cp backbreaker-recomp/tools/{session_service,online_noise,ban,reports}.py \
        backbreaker-recomp/packaging/service/{backbreaker-session.service,nftables.conf} ~/

Then on the instance (`ssh -i ~/.ssh/KEY.pem ubuntu@SERVER_IP`, or the browser terminal):

    sudo apt update && sudo apt install -y python3-cryptography python3-argon2
    sudo install -d /opt/backbreaker-session
    sudo install -m 644 session_service.py online_noise.py /opt/backbreaker-session/
    sudo install -m 755 ban.py reports.py /opt/backbreaker-session/
    sudo install -m 644 backbreaker-session.service /etc/systemd/system/
    sudo systemctl daemon-reload
    sudo systemctl enable --now backbreaker-session
    systemctl status backbreaker-session
    sudo journalctl -u backbreaker-session -o cat | grep 'public key'

The last line prints the service's public key, 64 hexadecimal characters: the players need it,
with the server's address. The service makes its key the first time and keeps it in
`/var/lib/backbreaker-session`; the same key on every start is what the games check. If the
service doesn't start, `sudo journalctl -u backbreaker-session -e` says why. These steps were
tried on Ubuntu 24.04 in a container, then on the first test match's Lightsail instance
(2026-12-03).

**Updating it** for new test installers: copy the same files again, and on the instance install
them as above (`install` replaces the old ones) and `sudo systemctl daemon-reload && sudo
systemctl restart backbreaker-session`. The key stays in `/var/lib/backbreaker-session`, so the
public key and the players' launch files stay the same; the journal's first lines after the
restart print it to compare. An update that adds a package (python3-argon2 for new installations'
puzzle, 2026-12-04) needs the `apt install` line again first. A restart ends any session in progress, so look first: the journal's
minute lines say how many are online. Games of different online revisions don't meet (2 since
sessions step at 60 a second, 3 since a game ends the match rather than itself on what the other
player sent, 4 since the runtime checks the other player's packets and both machines keep 1/30 s
a frame in a session): players on older installers still reach the service, but only each other,
unless it runs with `--min-revision`, which tells them to update.

**Report notices**, optional: a line in a Discord channel for each report the service keeps,
naming its kind and whom it is about (docs/online-protocol.md, "Reports"); the report itself
stays on the instance. In Discord, the channel's settings: Integrations, Webhooks, New Webhook,
Copy Webhook URL. Whoever has that URL can post in the channel, so it goes straight to the
instance, typed or pasted where it isn't shown, readable by root alone (one line at a time):

    sudo install -d -m 700 /etc/credstore
    sudo sh -c 'umask 077; systemd-ask-password -n "Webhook URL:" > /etc/credstore/backbreaker-session-discord-webhook'
    sudo python3 -I /opt/backbreaker-session/session_service.py --discord-test \
        --discord-webhook-file /etc/credstore/backbreaker-session-discord-webhook
    sudo systemctl restart backbreaker-session

The third line posts a test notice in the channel and says whether Discord took it; after the
restart the journal says `report notices go to a Discord channel`. To stop them, delete the file
and restart. A new webhook replaces the old one the same way (Discord's Delete Webhook makes the
old URL worthless).

**Server alerts**, optional: a message in another Discord channel when the service starts, and
when it stops and why: someone stopped or restarted it, or it crashed, was killed or ran out of
memory, in which case systemd starts it again within seconds and an "up" follows. No "up" after
a "down" means it keeps failing: `sudo journalctl -u backbreaker-session -e` says why. The
channel's webhook goes on the instance the same way, as its own file:

    sudo sh -c 'umask 077; systemd-ask-password -n "Webhook URL:" > /etc/credstore/backbreaker-session-alerts-webhook'
    sudo python3 -I /opt/backbreaker-session/session_service.py --discord-test \
        --alerts-webhook-file /etc/credstore/backbreaker-session-alerts-webhook
    sudo systemctl restart backbreaker-session

The restart posts the first "stopped" and "up". What the service can't say is the machine itself
going down or off the network: the next start says the last run never stopped, but only once the
machine is back.

**The "who's hosting" page**, optional: the open public matches, from the list the service
writes, on a web page (`tools/hosting_page`; docs/online-protocol.md). It needs a name for the
server (an A record) and two more ports: in the instance's IPv4 Firewall add HTTP (TCP 80) and
HTTPS (TCP 443), from anywhere, which Caddy uses to get the page's certificate from Let's Encrypt
and to renew it. Copy `tools/hosting_page/{index.html,hosting.css,hosting.js}` and
`packaging/service/Caddyfile` to the instance, put the server's name in the Caddyfile in place of
the project's, then install Caddy from Caddy's own repository (Ubuntu's package is years older)
and the page:

    sudo apt install -y debian-keyring debian-archive-keyring apt-transport-https curl gnupg
    curl -1sLf https://dl.cloudsmith.io/public/caddy/stable/gpg.key | sudo gpg --dearmor -o /usr/share/keyrings/caddy-stable-archive-keyring.gpg
    curl -1sLf https://dl.cloudsmith.io/public/caddy/stable/debian.deb.txt | sudo tee /etc/apt/sources.list.d/caddy-stable.list
    sudo apt update && sudo apt install -y caddy
    sudo install -d /srv/hosting
    sudo install -m 644 index.html hosting.css hosting.js /srv/hosting/
    sudo install -m 644 Caddyfile /etc/caddy/Caddyfile
    sudo systemctl reload caddy
    curl -sI https://NAME/ | head -1

The last line says `HTTP/2 200` once the certificate is in (the journal, `journalctl -u caddy`,
says why if not). `apt upgrade` updates Caddy with the rest. The service writes the list whether or
not a page shows it, so the page can come and go without touching the service.

**The machine's own firewall**, optional, behind Lightsail's: `sudo nft -f nftables.conf` loads
the rules of `packaging/service/nftables.conf` until the next reboot. They keep SSH open (six new
connections a minute) and the session you're in, but read the file first; if anything goes wrong,
reboot the instance from the console and they are gone.

## 3. Each player

**Install.** On Linux:

    chmod +x Backbreaker-Recompiled-online-test-x86_64.AppImage
    ./Backbreaker-Recompiled-online-test-x86_64.AppImage install /path/to/Backbreaker.iso

On Windows, unzip `Backbreaker-Recompiled-online-test-windows-x86_64.zip`, then drag the disc
image onto `Backbreaker-Recompiled.exe` in that folder (or double-click it and choose the image).

Title Update 2: if the normal game already plays with it, its package is in the update folder
the two share and the install builds with it. If not, give it the package (on Windows from a
Command Prompt in the unzipped folder):

    ./Backbreaker-Recompiled-online-test-x86_64.AppImage title-update /path/to/TU_134U1UQ_0000008000000.00000000000G2
    Backbreaker-Recompiled.exe title-update C:\path\to\TU_134U1UQ_0000008000000.00000000000G2

**Newer test installers** over an older install: replace the AppImage (on Windows, unzip the new
zip and put the launch file below in its folder), keep the launch file, and start as before:
`play` rebuilds what changed, and a new runtime only relinks, in seconds.

Both players need the same disc release and the same update: the service matches games by a
hash of the two, and a friend code for a game that differs says which one does. Nothing may be
in the mods folder (`mods` beside `saves`): a game with mods stays offline and its log says so.
Move them away for the test.

**A launch file.** The online settings go on the game's command line, in a file beside the
installer, not in `settings.ini`: the released game rewrites that file without the online lines
whenever it saves its settings, so a run of the normal game between two test sessions would
take them away. With the server's address, the service's key from step 2, and a name of up to 15
characters for the other player to see, on Linux `play-online-test.sh` (then `chmod +x` it):

    #!/bin/sh
    exec "$(dirname "$0")/Backbreaker-Recompiled-online-test-x86_64.AppImage" play -- \
        --online SERVER_IP:31000 --online-key SERVICE_KEY --online-name "Name" --online-record "$@"

On Windows `play-online-test.bat`, in the unzipped folder:

    @echo off
    "%~dp0Backbreaker-Recompiled.exe" play -- --online SERVER_IP:31000 --online-key SERVICE_KEY --online-name "Name" --online-record %*
    pause

Start the game with that file; options after its name go to the game too (`./play-online-test.sh
--show-fps 1`). `--online-record` writes the match recording to the logs folder
(an `online-record-*.bin` per run, about 7 MB a match). On Windows leave the console window
open: it is the game's.

**The frame rate.** Online sessions take 60 steps a second, whatever the screen draws: a game
drawing fewer frames takes two steps in some of them, so both keep time. That is online revision
2 (test installers from 9c403a9 on). Older test installers are revision 1, and the service never
puts a game of one revision in a session with the other: both players need installers of the
same revision, best the same build.

**Is it online?** The log (`backbreaker.log` in `~/.local/share/backbreaker-recomp/logs` or
`%LOCALAPPDATA%\backbreaker-recomp\logs`) has `[online] connected to the session service at
SERVER_IP:31000 as "Name" ...; encrypted` near the top, and the game's Xbox LIVE menu opens. A
line with "no online play" says why not. Just before it, on Linux, `[sandbox]` lines say what the
game has locked itself out of (docs/multiplayer.md, "The sandbox"); on Windows a `[sandbox]
Windows:` line, and once the first frame is up one that says the game is at low integrity. If
something doesn't work that did before (no sound, a controller or an overlay missing), add
`--no-sandbox` to the launch file once and note whether that changes it.

**The first start** on each computer (once for each installation, whichever installer): the log
says `this installation is new to the session service: it plays friends by friend code now`,
and the game solves a puzzle in the background, about a minute on a desktop processor, at low
priority (docs/online-protocol.md, "New installations"). Friend codes work meanwhile; Quick Match
waits for `this installation's puzzle is solved (N tries, S s)`. The service remembers the
installation after that, and later starts don't ask. It lets in 5 new installations a week from
one network: a sixth says NEW TO ONLINE PLAY and plays by friend code only.

## 4. What to play

Three pairings: Linux with Linux, Windows with Windows, Linux with Windows. For each, in this
order, and a note of the time and what was on screen whenever something looks wrong (a freeze, a
stutter, a message, a player who is somewhere else):

1. **Friend code.** One player hosts a private match and presses Invite Friends (X) in the lobby:
   the code shows at the top of the picture. The other presses F2 (or holds View and presses Y;
   on a PlayStation controller Share or Create and Triangle) at the main menu, types the code,
   and joins.
2. **A whole match** to the final whistle, with the shortest quarters the game offers. Two were
   played to the end on 2026-12-03 between two homes far apart (16 and 14 minutes, the relay
   dropping nothing while they played); more of them are worth playing, each host in turn.
3. **A report**, on the screen after that match: the game's Feedback (Player Review) on the
   other player, probably on the results screen; where it is is part of the test. It asks what
   happened: type a few words (`test report`) and Done. The game says REPORT SENT, and with
   report notices set up (step 2) a line comes in the Discord channel. Note where the button was.
4. **Again**: a rematch, or back to the lobby and a second kickoff in the same session.
5. **Host and guest swapped**: the other player hosts, by friend code again.
6. **Tackle Alley**: one match of it by friend code, to the end. The maintainer played it online,
   a PC against a Steam Deck, and it worked (reported 2026-12-06); other pairings haven't.
7. **A player leaves**: in a match, one player closes the game. What does the other's game do?
   It should say MATCH OVER and how to report the other player: at the menus, hold View and
   press B (F4 on a keyboard), type `test report` and Done, and it says REPORT SENT. Then both
   start again and meet by friend code once more.
8. **Quick Match**, once, Linux with Windows is enough, after both logs say the puzzle is solved.
   Both players choose Quick Match: the first finds nothing and hosts, the second finds that
   match. The firewall rule keeps strangers out of a test server's Quick Match. A server for
   friend codes only gets Quick Match switched off, every other option staying as it is:

       sudo mkdir -p /etc/systemd/system/backbreaker-session.service.d
       printf '[Service]\nEnvironment=MATCHMAKING=--no-matchmaking\n' | sudo tee /etc/systemd/system/backbreaker-session.service.d/no-quick-match.conf
       sudo systemctl daemon-reload && sudo systemctl restart backbreaker-session

   The journal then says `matchmaking is off`; games already connected notice within ten seconds
   and connect again.
9. **The crash question**, optional, Linux, the last thing of a pairing. In a match, from
   another terminal on one player's computer:

       pkill -SEGV -x backbreaker

   That game stops as if it had crashed, and its log says `the game crashed in a match with
   another player: the next start asks whether to report it`. Start it again: once it is
   online it asks THE GAME CRASHED IN AN ONLINE MATCH; type a few words and Done. It says
   whether the report was kept (it names the other player, so it is a test report about them).
10. **A ban**, optional, while matchmaking is on. The service's log has each game's identity in
   its "connected" line (`Name connected as 10.x.x.x (identity 0123...ef, ...)`), which is what
   a ban names (docs/online-protocol.md, "Bans"):

       sudo journalctl -u backbreaker-session -o cat | grep 'connected as'
       sudo /opt/backbreaker-session/ban.py /var/lib/backbreaker-session/bans add IDENTITY --reason test --days 1 --strangers

   Within a minute that player's log says the service keeps the game out of matches with
   strangers; Quick Match no longer pairs them, and a friend code still does. Then `... remove
   IDENTITY`, and the line in the log says it is lifted.
11. **The online name**, optional, once on each computer, with a controller. Start the game once
   with a copy of the launch file that has no `--online-name "Name"`: once it is online it asks
   CHOOSE YOUR ONLINE NAME. Pick a name with the D-pad and A, and Done (Start); a notice says
   what other players see. Then at the main menu hold View and press X (F3 on a keyboard), and
   try `admin`: it should say it isn't allowed and ask again. The next match's lobby shows the
   new name on the other player's screen. The name is kept in `settings.ini` until the released
   game rewrites that file, and the launch file's `--online-name` wins over it at every start.
12. **A custom team**, in any of the matches above, by a player who has one in My Teams: at team
   select, LT swaps to the CUSTOM group. Until the build after 8457677 this crashed the game that
   picked it (the lobby's check of the team's names), so both players need a newer build.

After each pairing, collect the logs (step 5) before playing on: the game keeps only its last
three logs (`backbreaker.log`, `.1.log`, `.2.log`), and each start makes a new one.

## 5. What comes back

From each player, after each pairing: the logs folder's `backbreaker*.log` and
`online-record-*.bin` files, in a zip named by the player and the pairing. The recordings hold the
match as that game received it, both players' names among it: they go to the maintainer
privately, not into an issue.

From the server, after the session:

    sudo journalctl -u backbreaker-session -o cat --since today > service.log

Then, in the checkout:

    tools/online_test_check.py player1-linux/ player2-windows/ service.log

It tells the files apart by what is in them, says per file what happened (connections, sessions,
round trips, sealed traffic, what the checks dropped, how each run ended; per recording,
datagrams, rate and the longest silence), runs the checks as they are now over the
recordings when `build/datagram_check_test` is built (docs/testing.md, "A match's datagrams"),
and ends with what to look at, or "Nothing to look at". It also lists each installation's
puzzle, the reports sent and kept, and the crash question. The players' notes say what the logs
can't: what was on the screen.

The test's reports, as a moderator would read them:

    sudo python3 /opt/backbreaker-session/reports.py /var/lib/backbreaker-session/reports list --days 1

## 6. Afterwards

Delete the instance in the Lightsail console, then release the static IP (Networking): an
unattached one is billed. Each player can delete the test game's folder, `install-online-test`;
the launch file goes with it. `online_identity` stays: the normal game does nothing with it.
