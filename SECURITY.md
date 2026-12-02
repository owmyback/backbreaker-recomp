# Reporting a security problem

Online play is coming ([#223](https://github.com/owmyback/backbreaker-recomp/issues/223),
[`docs/multiplayer.md`](docs/multiplayer.md)), and the game already reads files it did not make:
saves, mods, archives. If you find a way for something outside the game to make it do something
outside the game, **tell us privately: we fix it and ship the fix before any detail goes public.**

## What to report privately

Anything where a file, a saved game, a mod, or another player's packets can make the game do
something it is not supposed to:

- read, write, create or delete a file outside the folders it owns (its game data, its saves, its
  cache, its screenshots);
- run code, or reach a place in memory it should not reach, or turn a bad value into a write;
- open a network connection it is not supposed to have: offline it has none, and with online
  play it has exactly one, to the session service;
- make **another player's** copy of the game do any of that, or crash it, or hang it.

Report it even if the bug is in the original game's own code rather than our recompiler. That code
is compiled into the game we ship, and it was written for a console where every packet came from a
machine Microsoft had vouched for. Here, anyone who can reach the socket can send the game
anything. A bug in those handlers is ours to fix.

## How

Use GitHub's **private vulnerability reporting** on this repository:
<https://github.com/owmyback/backbreaker-recomp/security/advisories/new>. It arrives as a private
draft advisory, with a private thread to keep talking in. There is deliberately no email address:
one place to send them, and the report is already in the shape we need to publish it later.

Helpful, if you can: how to reproduce it (the command line, and which build - the disc's or Title
Update 2's), what happened instead of what should have, and any patch or idea. A crash log or a
short script beats a description, but a clear description of the input is enough to start.

Please don't open a public issue, pull request, commit, discussion or post about it, and hold the
proof of concept back until the fix is out. We won't name you unless you ask us to.

## What you can expect

- A reply within a week confirming we got it and whether we can reproduce it.
- A fix in a released build, or a plain explanation of why we will not fix it, before anything
  about it becomes public - including the changelog entry, which will say that something was fixed
  without saying how.
- A rough date if the fix will take a while, and honesty about what we will not fix
  (see "Out of scope").
- A public security advisory once the fix is out, crediting you if you want it.
- No legal trouble, no DMCA, no ban: this is a hobby project, and a report is a contribution. There
  is no bounty programme.

## Out of scope

- **Cheating in a match someone else hosts.** In online play the host decides the match: it runs
  the simulation and tells everyone else what happened
  ([`docs/multiplayer.md`](docs/multiplayer.md), "How a match is played over the network"). A
  modified client winning that way is not a security hole, and it is why phase 12 leaves out
  ranked play and leaderboards. Report it as an ordinary issue, not privately.
- **Bugs that only affect your own game with your own files.** A crash from a save you edited
  yourself, a mod the renderer cannot handle, a bad GPU driver: an ordinary bug. Open a normal
  issue - we want it, it just is not private.

If you are not sure which it is, report it privately. That is the cheaper mistake.
