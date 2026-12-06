#!/usr/bin/env python3
"""What a test match between people left behind, read in one go (docs/test-match.md).

    tools/online_test_check.py FILE_OR_FOLDER... [--datagram-check BIN]

Give it the game logs both players sent (backbreaker.log, backbreaker.1.log, ...), their match
recordings (online-record-*.bin, from online_record=1) and the session service's log (journalctl -u
backbreaker-session -o cat > service.log), as files or folders; it tells them apart by what is in
them. For each it says what happened: who connected to which service with which build, the
sessions hosted and joined, round trips, sealed traffic that did not open, datagrams the checks
dropped (the framing and the packets, runtime/online/packet_check.h), how each run ended; for a recording, how many datagrams over how long, and the
longest silence; each installation's puzzle, the online name asked for and changed, the reports
sent and kept, and the question after a crash. Then, under "To look at", each thing that is not what a good match leaves.

With --datagram-check (or build/datagram_check_test when it exists) it also runs the checks as they
are now over the recordings (tests/fuzz/datagram_check_test.cpp): every datagram must pass.

Exit status: 0 nothing to look at, 1 something to look at, 2 nothing could be read. It reads only
what it is given and writes nothing.
"""
import argparse
import os
import re
import struct
import subprocess
import sys

RECORD_MAGIC = b'BBONLREC'
RECORD_HEADER = 32
RECORD_HEAD = 12

# A silence this long between two datagrams of the other player, in a match, is worth a look: the
# game sends 30 to 60 a second while a match is played (loading screens and menus are quieter)
LONG_SILENCE_MS = 3000

# The online name (docs/runtime.md, "The online name"): asked for, refused, chosen, changed
NAME_LINE = re.compile(r'\[online\] (no online name chosen|the session service does not take the name|changing the name other '
                       r'players see|the name other players see is|the name did not change|the online name was not)')
# A datagram the runtime dropped: "[net] dropped a N-byte match datagram from the other player: why",
# or before the packet checks "[net] dropped a N-byte match datagram that is not in the game's framing"
def dropped_line(l):
    return 'not in the game\'s framing' in l or 'match datagram from the other player: ' in l


CRASH_BANNER = re.compile(r'exception 0x|indirect call|Segmentation|Abort|Illegal|Bus error|Floating')


class Report:
    def __init__(self):
        self.look = []  # (where, what)

    def flag(self, where, what):
        self.look.append((where, what))


def ip_text(v):
    return f'{v >> 24}.{(v >> 16) & 255}.{(v >> 8) & 255}.{v & 255}'


# --- game logs ------------------------------------------------------------------------------------

def is_game_log(text):
    return '[rt] built from ' in text or '[rt] [online]' in text


def check_game_log(path, text, report):
    lines = text.splitlines()
    out = []
    say = out.append

    built = [l.split('built from ', 1)[1] for l in lines if '[rt] built from ' in l]
    runs = len(built)
    say(f'{len(lines)} lines, {runs} run(s)' + (f'; built from {built[-1]}' if built else
                                                 ' (the start of the log is not in it: a report log keeps the last 2 MiB)'))
    for b in sorted(set(built)):
        if '-dirty' in b:
            report.flag(path, f'built from uncommitted changes ({b}): the other player\'s build may differ')

    if not any('[online]' in l for l in lines):
        say('no online lines: online play was off (online=1 in settings.ini) or this build has none')
        report.flag(path, 'no online play in this log')
        print_section(path, out)
        return

    for l in lines:
        if '[online] online play is on' in l or '[online] connected to the session service' in l:
            say(strip(l))
    connected = [l for l in lines if '[online] connected to the session service at' in l]
    if not connected:
        report.flag(path, 'never connected to the session service')
    for l in connected:
        if 'encrypted' not in l:
            report.flag(path, 'a connection without "encrypted" in its line')

    # The sandbox (#213): what it covers on that system, and anything it could not set up or let through
    for l in lines:
        if '[sandbox]' not in l or '[sandbox] rule:' in l:
            continue
        if ('[sandbox] files:' in l or '[sandbox] system calls:' in l or '[sandbox] Windows:' in l or 'at low integrity from here on' in l
                or 'started in a job already' in l):
            say(strip(l))
        elif ('goes on without part of its sandbox' in l or '[sandbox] off' in l or 'NOT REFUSED' in l or 'outside the file rules' in l
              or ': REFUSED (' in l):
            say('  ' + strip(l))
            report.flag(path, strip(l).replace('WARNING: ', ''))

    # The joining game's reserve of the host's frames: how far behind the host it played (#223)
    reserve = [l for l in lines if "[online] the host's frames waiting at each step" in l]
    for l in reserve:
        say(strip(l))
    if reserve:
        ms = [float(m.group(1)) for m in (re.search(r'\((\d+) ms behind the host\)', l) for l in reserve) if m]
        if ms:
            say(f'  behind the host on average over the match: {sum(ms) / len(ms):.0f} ms (1/30 s a frame)')

    # A new installation's puzzle (docs/online-protocol.md, "New installations")
    new = sum('[online] this installation is new to the session service' in l for l in lines)
    for l in lines:
        if ('[online] this installation is new to the session service' in l or "this installation's puzzle is solved" in l
                or "took this installation's answer again" in l):
            say(strip(l))
    if new and not any("this installation's puzzle is solved" in l or "took this installation's answer again" in l
                       for l in lines):
        say('the puzzle was not solved in this log: Quick Match stays closed to this installation until it is')

    # The online name. A name the word list refuses is the list doing its work; one the service did
    # not answer about is to look at
    for l in lines:
        if NAME_LINE.search(l):
            say('  ' + strip(l))
        if '[online] the name did not change to' in l:
            report.flag(path, strip(l).replace('WARNING: ', ''))

    # Reports: the runtime's own (a datagram out of the framing), Player Review's, View + B's (F4),
    # and the one after a crash (a note when it crashed, the question at the next start:
    # docs/online-protocol.md, "Reports")
    for l in lines:
        if ('[session] Player Review:' in l or '[session] Report a player:' in l or 'View + B or F4 reports the other player' in l
                or 'the game crashed in a match with another player' in l
                or '[session] the game crashed in an online match' in l or 'the last crash in an online match was' in l or '[online] the session service kept the report' in l
                or '[online] the session service already had the report' in l or '[online] the session service keeps no' in l
                or 'the crash is not reported' in l or 'a report after the crash' in l or 'asking whether to report the crash' in l
                or 'the crash was not offered for a report' in l):
            say('  ' + strip(l))
        m = re.search(r'((?:Player Review|Report a player): a report about [0-9A-F]+ sent|a report after the crash, about [0-9A-F]+): status (\d+)', l)
        if m and m.group(2) != '0':
            report.flag(path, f'a report the service did not take: {strip(l)}')
        elif m and 'not kept' in l:
            report.flag(path, f'a report the service did not keep (no --reports-file?): {strip(l)}')

    # Refusals, bans, losing the service
    for l in lines:
        if ('WARNING' in l or 'ERROR' in l) and ('[online]' in l or '[session]' in l or '[net]' in l):
            if 'did not open with the players' in l or dropped_line(l):
                continue  # counted below
            if NAME_LINE.search(l):
                continue  # said above
            if 'new installations from one network a week' in l or "this installation's puzzle" in l \
                    or "this installation's answer" in l or 'did not take the report' in l:
                say('  ' + strip(l))
                report.flag(path, strip(l).replace('WARNING: ', ''))
                continue
            say('  ' + strip(l))
            if 'no online play' in l or 'not connected' in l or 'could not join' in l or 'refused' in l:
                report.flag(path, strip(l))
            elif 'got no answer' in l or 'isn\'t reading its socket' in l or 'no member of this session' in l:
                report.flag(path, strip(l))
    again = sum('[online] connected to the session service again' in l for l in lines)
    if again:
        say(f'reconnected to the service {again} time(s)')
        report.flag(path, f'lost the session service and came back {again} time(s)')

    # Sessions
    for l in lines:
        if re.search(r'\[session\] (hosting session|joined session|this session\'s friend code|friend code \S+ is session|'
                     r'session \S+ (started|ended)|(local|remote) player (joined|left)|search: |Invite Friends)', l):
            say('  ' + strip(l))
    started = sum(bool(re.search(r'\[session\] session \S+ started', l)) for l in lines)
    if not started:
        report.flag(path, 'no session started (no match was played)')

    for l in lines:
        if 'round trip to its host through the relay' in l or 'is sealed between the two games' in l:
            say('  ' + strip(l))
        m = re.search(r'round trip to its host through the relay (\d+) ms \(median (\d+)\)', l)
        if m and int(m.group(2)) > 250:
            report.flag(path, f'a slow relay: median round trip {m.group(2)} ms')

    not_opened = [int(m.group(1)) for l in lines
                  if (m := re.search(r'\[online\] (\d+) datagram\(s\) of match traffic did not open', l))]
    if not_opened:
        say(f'match traffic that did not open with the players\' key: {max(not_opened)}')
        report.flag(path, f'{max(not_opened)} datagram(s) of match traffic did not open (changed, replayed or not from the player)')
    rekey = sum('asking the service for the key again' in l for l in lines)
    if rekey:
        report.flag(path, f'asked the service for a player\'s key again {rekey} time(s)')

    checked = [l for l in lines if dropped_line(l)]
    if checked:
        say(f'the checks: {len(checked)} drop line(s) (rate-limited; the recording counts them all)')
        for l in checked[:5]:
            say('  ' + strip(l))
        report.flag(path, 'the checks dropped match datagrams: send the recording')

    recorded = [l for l in lines if '[online] recorded ' in l or '[online] recording the match' in l or
                'the match recording' in l]
    for l in recorded:
        say('  ' + strip(l))
        m = re.search(r'recorded (\d+) match datagram\(s\) \((\d+) dropped', l)
        if m and int(m.group(2)):
            report.flag(path, f'the recording says {m.group(2)} of {m.group(1)} datagrams were dropped by the checks')
    if not any('[online] recording the match' in l for l in recorded):
        report.flag(path, 'no match recording (online_record=1 in settings.ini)')

    # A system call the runtime has no answer for (it answers success and nothing more: Leaderboards
    # crashed the game that way), and the system screens it has none for
    for name in sorted({m.group(1) for l in lines if (m := re.search(r'\bunimplemented (\w+)\(', l))}):
        say(f'unimplemented call: {name}')
        report.flag(path, f'the game called {name}, which the runtime does not implement')
    for l in lines:
        if '[xam] the game asked for' in l:
            say('  ' + strip(l))
            report.flag(path, strip(l).replace('WARNING: ', ''))

    # How each run ended
    banners = [l.strip('= ').strip() for l in lines if l.startswith('==== ') and l.endswith(' ====')]
    for b in banners:
        say(f'run ended: {b}')
        if CRASH_BANNER.search(b):
            report.flag(path, f'a run crashed: {b}')
    for l in lines:
        if 'FATAL' in l:
            report.flag(path, strip(l))
    print_section(path, out)


def strip(line):
    return line.replace('[rt] ', '', 1).strip()


# --- the service's log ----------------------------------------------------------------------------

def is_service_log(text):
    return '[service] ' in text


def check_service_log(path, text, report):
    lines = [l[l.index('[service] ') + 10:] for l in text.splitlines() if '[service] ' in l]
    out = []
    say = out.append
    for l in lines:
        if (l.startswith(('listening on', 'matchmaking is off', 'no ban file', 'the ban file', 'a new installation plays strangers',
                          'report notices go to', 'no webhook file')) or 'ban(s) read' in l):
            say(l)
    connected = [l for l in lines if re.match(r'.+ connected as \d+\.\d+\.\d+\.\d+ \((identity [0-9a-f]+, )?game ', l)]
    games = {re.search(r'game ([0-9a-f]+)', l).group(1) for l in connected}
    revisions = {re.search(r'revision (\d+)', l).group(1) for l in connected}
    say(f'{len(connected)} connection(s); {len(games)} different game build(s), revision(s) {", ".join(sorted(revisions)) or "-"}')
    if len(games) > 1:
        report.flag(path, f'players connected with {len(games)} different game builds: friend codes need the same one')
    for l in lines:
        if re.search(r' connected as | hosts session | joined session |session \S+ (started|ended|is over|has a friend code)|'
                     r' left session | is gone: ', l):
            say('  ' + l)
        if ' is gone: ' in l and 'goodbye' not in l:
            report.flag(path, l)
        if 'wrong friend codes' in l:
            report.flag(path, l)
        if ' solved its puzzle: ' in l:
            say('  ' + l)
        # A report: the players' own (Player Review, after a crash) are the test's; one the runtime
        # sent by itself means a datagram broke the game's framing
        m = re.match(r'report from \S+ about \S+: (\w+), ', l)
        if m:
            say('  ' + l)
            if m.group(1) == 'framing':
                report.flag(path, f'a datagram out of the game\'s framing was reported: {l}')
            if 'not kept' in l:
                report.flag(path, f'a report was not kept: {l}')
        if 'did not reach Discord' in l or 'report notices reach Discord again' in l:
            say('  ' + l)
            if 'did not reach' in l:
                report.flag(path, l)
    totals = dict.fromkeys(('hellos', 'welcomed', 'refused', 'handshakes ignored', 'packets relayed', 'dropped', 'strange',
                            'requests over the rate'), 0)
    for l in lines:
        if 'in the last minute:' in l:
            for k in totals:
                m = re.search(r'(\d+) ' + re.escape(k), l)
                if m:
                    totals[k] += int(m.group(1))
    say('over the log: ' + ', '.join(f'{v} {k}' for k, v in totals.items()))
    for k in ('refused', 'strange', 'requests over the rate'):
        if totals[k]:
            report.flag(path, f'{totals[k]} {k}')
    if totals['packets relayed'] and totals['dropped'] > totals['packets relayed'] // 100:
        report.flag(path, f'{totals["dropped"]} relayed packets dropped of {totals["packets relayed"]} (more than 1 in 100)')
    print_section(path, out)


# --- recordings -----------------------------------------------------------------------------------

def check_recording(path, data, report):
    out = []
    say = out.append
    version, protocol, revision = struct.unpack_from('>HHH', data, 8)
    say(f'recording format {version}, protocol {protocol}, revision {revision}, game {data[16:32].hex()}')
    at, count, dropped, peers, last, silence, silence_at, sizes = RECORD_HEADER, 0, 0, {}, None, 0, 0, []
    while at + RECORD_HEAD <= len(data):
        ms, peer, given, _, size = struct.unpack_from('>IIBBH', data, at)
        if at + RECORD_HEAD + size > len(data):
            break
        count += 1
        dropped += given == 0
        peers[peer] = peers.get(peer, 0) + 1
        sizes.append(size)
        if last is not None and ms - last > silence:
            silence, silence_at = ms - last, last
        last = ms
        at += RECORD_HEAD + size
    if at != len(data):
        say('it ends inside a record (the game stopped while writing it)')
    if not count:
        say('no datagrams: no match traffic reached this game')
        report.flag(path, 'an empty recording')
        print_section(path, out)
        return
    seconds = max(last, 1) / 1000
    say(f'{count} datagrams over {seconds:.0f} s ({count / seconds:.0f} a second), {dropped} dropped by the checks')
    say(f'from {", ".join(f"{ip_text(p)} ({n})" for p, n in sorted(peers.items()))}')
    say(f'sizes {min(sizes)} to {max(sizes)} bytes; longest silence {silence / 1000:.1f} s, at {silence_at / 1000:.0f} s')
    if dropped:
        report.flag(path, f'{dropped} datagram(s) dropped by the checks when it was recorded')
    if silence >= LONG_SILENCE_MS:
        report.flag(path, f'{silence / 1000:.1f} s without a datagram, at {silence_at / 1000:.0f} s (a stall, or a menu)')
    print_section(path, out)


def run_datagram_check(binary, recordings, report):
    try:
        r = subprocess.run([binary, *recordings], capture_output=True, text=True, timeout=600)
    except (OSError, subprocess.TimeoutExpired) as e:
        report.flag(binary, f'could not run the checks: {e}')
        return
    text = (r.stdout + r.stderr).strip().splitlines()
    print_section(f'the checks as they are now ({binary})', text[-12:])
    if r.returncode:
        report.flag(binary, 'datagrams of the recordings fail the checks as they are now')


# --------------------------------------------------------------------------------------------------

def print_section(title, lines):
    print(f'== {title}')
    for l in lines:
        print('   ' + l)
    print()


def gather(paths):
    files = []
    for p in paths:
        if os.path.isdir(p):
            for root, _, names in os.walk(p):
                files += [os.path.join(root, n) for n in sorted(names)]
        else:
            files.append(p)
    return files


def main(argv=None):
    ap = argparse.ArgumentParser(description='Reads what a test match between people left behind.')
    ap.add_argument('paths', nargs='+', help='game logs, match recordings, the service log, or folders of them')
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    default_check = os.path.join(here, 'build', 'datagram_check_test')
    ap.add_argument('--datagram-check', metavar='BIN', default=default_check if os.access(default_check, os.X_OK) else None,
                    help='tests/fuzz/datagram_check_test.cpp, built (default: build/datagram_check_test when it exists)')
    args = ap.parse_args(argv)

    report = Report()
    recordings, read = [], 0
    for f in gather(args.paths):
        try:
            with open(f, 'rb') as fh:
                data = fh.read()
        except OSError as e:
            print(f'{f}: {e.strerror}', file=sys.stderr)
            continue
        if data.startswith(RECORD_MAGIC) and len(data) >= RECORD_HEADER:
            check_recording(f, data, report)
            recordings.append(f)
            read += 1
            continue
        text = data.decode('utf-8', 'replace')
        if is_game_log(text):
            check_game_log(f, text, report)
            read += 1
        elif is_service_log(text):
            check_service_log(f, text, report)
            read += 1
    if not read:
        print('nothing here is a game log, a match recording or the service\'s log', file=sys.stderr)
        return 2
    if recordings:
        if args.datagram_check:
            run_datagram_check(args.datagram_check, recordings, report)
        else:
            print('(the framing check as it is now was not run over the recordings: build tests/fuzz/datagram_check_test.cpp,'
                  ' docs/testing.md, "A match\'s datagrams")\n')
    if report.look:
        # Named from the folder they all share, so two players' backbreaker.log tell apart
        files = [w for w, _ in report.look if os.path.exists(w)]
        common = os.path.commonpath([os.path.abspath(os.path.dirname(w)) for w in files]) if files else ''
        print('== To look at')
        for where, what in report.look:
            name = os.path.relpath(os.path.abspath(where), common) if where in files else where
            print(f'   {name}: {what}')
        return 1
    print('== Nothing to look at')
    return 0


if __name__ == '__main__':
    sys.exit(main())
