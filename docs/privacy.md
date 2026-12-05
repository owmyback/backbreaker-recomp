# Privacy: online play

This is what the project's online service learns about you when you play online, what it keeps,
for how long, and who sees it. The technical details behind each line are in
docs/online-protocol.md ("What the service knows", "New installations", "Reports").

## When anything is sent at all

Only when online play is on (`online=1` in `settings.ini`; it is off unless you turn it on). The
game then connects to one place: the project's session service, `play.owmybackbreaker.com`
(unless you name another service in `settings.ini`). It makes no other connection:
no analytics, no ads, no update checks. Started from RecompLauncher, it also tells the launcher on
the same computer which achievements you earned; that never leaves your computer.

There are no accounts. You give no email address and no real name, and nothing links you to an
Xbox, Steam or other account. Your game makes its own identity the first time it goes online: a
key kept in the file `online_identity` on your computer.

## Who runs it

The service is run by the project's maintainer, on a server rented from Amazon Web Services
(Lightsail, in the eastern United States). Amazon carries its traffic and could see the same
connection details any network provider does.

## While you are connected

The service sees, and keeps in memory only until you disconnect:
- **Your IP address and port.** It needs them to answer you. It never shows them to another
  player: match traffic goes through the service, so you and the other player never learn each
  other's address. It never writes them anywhere.
- **Your identity's public key**, and the player number (XUID) made from it.
- **The online name you chose**, and the session you are in.
- **How much match traffic goes between which players, but not what is in it.** Match traffic
  is encrypted by your game for the other player's game; the service can't read it.
- For reports (below): short records of the last packets relayed to you (a scrambled
  fingerprint of each that opens nothing, for 30 seconds), and of the last 8 matches each
  installation played, for a day.

## What it writes down, and for how long

- **Its log**: names, session numbers, identities (a scrambled form of the key) and the numbers
  the service gives games inside a session, never an IP address. Kept for 30 days.
- **Installations allowed to play strangers**: your identity and the day it solved the one-time
  puzzle, so that it never has to again. Kept with no end date. It identifies only the key on
  your computer: delete `online_identity` and your game is a new installation with no link to
  the old one.
- **Networks**: the first three parts of the IP address a new installation came from (its
  network, for example `198.51.100.x`), for a week, to limit new installations from one network
  to 5 a week. A network that a banned installation came from is kept for 30 days.
- **Reports**, when one player reports another: the time, what kind of report, both players'
  identities and names, the match, and what the reporting player wrote; for a report after a
  crash, where the game crashed; for a report the game sent by itself, the packet that broke the
  rules. Never an IP address. A maintainer reads them, and they are removed after 90 days.
- **Bans**: an identity, what it is banned from, when, until when, and why. Kept until the ban
  ends.
- **Names it refuses**: a word list on the server. It holds no player's information.

## What goes to Discord

When a report is kept, the moderators' private Discord channel gets a line saying a report came,
its kind, the reported player's name and the first 8 characters of their identity. What anyone
wrote, who reported, the match and the full identities stay on the server. A second private
channel gets a line when the service starts, stops or can't be reached; those hold no player's
information.
Discord's own privacy policy covers what it does with messages in its channels.

## On your computer

The game keeps its log files, your settings (with your online name) and `online_identity` in its
own folders (the README says where). None of it is sent anywhere unless you send it,
for example with a bug report. If the game crashes during an online match, it leaves a note
there and asks at its next start whether to report it; nothing is sent unless you say yes.

## Your choices

- Leave online play off: nothing is sent.
- Change your online name at any time (F3, or View held with X pressed, at the menus).
- Start over: delete `online_identity` (on Linux in `~/.local/share/backbreaker-recomp`, on
  Windows in `%LOCALAPPDATA%\backbreaker-recomp`). The old identity's records stay until they
  run out as above, linked to nothing that is you.
- Questions, or a request to remove what the service holds about your installation: message a
  moderator on the project's Discord server. Since there are no accounts, say your online name
  and your XUID: the game's log shows both on the line where it connects to the session service.

## Changes

This file is in the project's repository, so its history shows every change. A change that keeps
more, or keeps it longer, is said in the release notes.
