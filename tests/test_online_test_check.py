"""tools/online_test_check.py: what it reads in a test match's files and what it flags.

    python3 -m unittest discover -s tests -p test_online_test_check.py
"""
import contextlib
import io
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
import online_test_check as check  # noqa: E402

GOOD_LOG = """\
[rt] built from 0123abc (phase-12-lan-proof, built 2026-12-03)
[rt] [online] connected to the session service at 203.0.113.10:31000 as "Hosty" (XUID 0009000000000001, address 10.1.2.3); encrypted, the service's key is 71b3917b...
[rt] [online] recording the match datagrams this game receives in logs/online-record-20261203-150000.bin
[rt] [session] hosting session AEA20F53945E6771 (flags 42F, 0 public and 2 private slots)
[rt] [session] this session's friend code: 3J3BJZ
[rt] [session] remote player joined: XUID 0009000000000002 (2 in the session)
[rt] [session] session AEA20F53945E6771 started
[rt] [online] match traffic with 10.4.5.6 is sealed between the two games (that player's key is 9de48675...)
[rt] [session] session AEA20F53945E6771 ended
[rt] [online] recorded 6557 match datagram(s) (0 dropped by the framing check) in logs/online-record-20261203-150000.bin
"""

SERVICE_LOG = """\
[service] listening on 0.0.0.0:31000 (protocol 3)
[service] matchmaking is off: friend codes only
[service] Hosty connected as 10.1.2.3 (identity 00112233445566778899aabbccddeeff, game 2fe886456ed18b823139ded54274f3ef, revision 1, 1 online)
[service] Friendy connected as 10.4.5.6 (identity ffeeddccbbaa99887766554433221100, game 2fe886456ed18b823139ded54274f3ef, revision 1, 2 online)
[service] Friendy joined session aea20f53945e6771 (2 of 2)
[service] session aea20f53945e6771 started
[service] 2 online, 1 sessions (1 playing); in the last minute: 2 hellos, 2 welcomed, 0 refused, 0 handshakes ignored; 3000 packets relayed, 0 dropped, 0 strange, 0 requests over the rate
[service] Hosty (10.1.2.3) is gone: it said goodbye
"""


def recording(records):
    """A recording's bytes: records are (ms, peer, given, payload)."""
    out = bytearray(b'BBONLREC' + struct.pack('>HHHH', 1, 3, 1, 0) + bytes(range(16)))
    for ms, peer, given, payload in records:
        out += struct.pack('>IIBBH', ms, peer, given, 0, len(payload)) + payload
    return bytes(out)


class CheckTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)

    def write(self, name, data):
        path = os.path.join(self.dir.name, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data.encode() if isinstance(data, str) else data)
        return path

    def run_check(self, *paths):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            code = check.main([*paths, '--datagram-check', ''])
        return code, out.getvalue()

    def test_a_good_match_has_nothing_to_look_at(self):
        steady = [(i * 40, 0x0A040506, 1, b'\xab' * 20) for i in range(200)]
        self.write('host/backbreaker.log', GOOD_LOG)
        self.write('host/online-record-20261203-150000.bin', recording(steady))
        self.write('service.log', SERVICE_LOG)
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 0, out)
        self.assertIn('Nothing to look at', out)
        self.assertIn('200 datagrams over 8 s', out)
        self.assertIn('2 connection(s); 1 different game build(s), revision(s) 1', out)
        self.assertIn('3000 packets relayed', out)

    def test_what_goes_wrong_is_flagged(self):
        bad = GOOD_LOG.replace('0123abc (', '0123abc-dirty (') + (
            '[rt] WARNING: [online] 12 datagram(s) of match traffic did not open with the players\' key (changed on the way, '
            'sent twice, or not from that player): dropped before the game saw them\n'
            '[rt] WARNING: [net] dropped a 40-byte match datagram that is not in the game\'s framing\n'
            '[rt] WARNING: [net] dropped a 120-byte match datagram from the other player: a type the other side never sends '
            'this one (a game packet of type 7, 26 bytes) (1 so far)\n'
            '[rt] WARNING: [online] the session service has not answered for 10 s: not connected\n'
            '[rt] unimplemented XamShowSomethingUI(r3=00000000 r4=00000001 r5=00000000) from 82903360\n'
            '[rt] WARNING: [sandbox] online play goes on without part of its sandbox: file rules (this kernel has no Landlock: Linux 5.13 or later has it). If a packet took over the game, it could do more than it should (#213)\n'
            '[rt] WARNING: [xam] the game asked for the sign-in screen (1 pane(s), flags 2): user 0 is signed in already\n'
            '\n==== exception 0xC0000005 ====\n')
        self.write('a/backbreaker.log', bad)
        self.write('b/backbreaker.log', GOOD_LOG.replace('[session] session AEA20F53945E6771 started\n', ''))
        gap = [(0, 1, 1, b'x'), (100, 1, 0, b'y'), (5100, 1, 1, b'z')]
        self.write('a/online-record-1.bin', recording(gap))
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 1)
        look = out.split('== To look at', 1)[1]
        self.assertIn('the checks: 2 drop line(s)', out)
        self.assertIn('a type the other side never sends this one', out)
        for what in ('a/backbreaker.log: built from uncommitted changes', '12 datagram(s) of match traffic did not open',
                     'the checks dropped match datagrams', 'has not answered for 10 s', 'a run crashed: exception 0xC0000005',
                     'b/backbreaker.log: no session started', '1 datagram(s) dropped by the checks when it was recorded',
                     '5.0 s without a datagram, at 0 s', 'the game called XamShowSomethingUI, which the runtime does not',
                     '[xam] the game asked for the sign-in screen', 'goes on without part of its sandbox'):
            self.assertIn(what, look)

    def test_a_steam_start_is_shown_and_a_refused_save_flagged(self):
        log = GOOD_LOG + (
            '[rt] [sandbox] Windows: no other programs (a job object), no DLLs from a network share or one the game wrote; from the '
            'first frame on, low integrity: no writing outside the game\'s folders, no other programs\' processes or windows. Not '
            'limited on Windows yet: reading the player\'s files, the network\n'
            '[rt] [sandbox] the game was started in a job already (by steam.exe), and Windows won\'t put it in a second one that '
            'limits the clipboard and the desktop: those limits are left out, and the job only keeps other programs from starting\n'
            '[rt] [sandbox] check: write in C:\\Users\\p\\AppData\\Local\\backbreaker-recomp\\logs: allowed, as it must be\n'
            '[rt] WARNING: [sandbox] check: write in C:\\Users\\p\\AppData\\Local\\backbreaker-recomp\\saves: REFUSED (Access is '
            'denied. (5)): the game can\'t write there now\n')
        self.write('host/backbreaker.log', log)
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 1)
        self.assertIn('started in a job already (by steam.exe)', out.split('== To look at', 1)[0])
        look = out.split('== To look at', 1)[1]
        self.assertIn('saves: REFUSED', look)
        self.assertNotIn('logs: allowed', look)

    def test_the_service_log_flags_two_builds_and_a_lost_game(self):
        log = SERVICE_LOG.replace('game 2fe886456ed18b823139ded54274f3ef, revision 1, 2 online',
                                  'game 99e886456ed18b823139ded54274f3ef, revision 1, 2 online')
        log += '[service] Friendy (10.4.5.6) is gone: nothing heard for 30 s\n'
        self.write('journal.txt', log)
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 1)
        self.assertIn('2 different game builds', out)
        self.assertIn('is gone: nothing heard for 30 s', out.split('== To look at', 1)[1])

    def test_the_puzzle_the_reports_and_the_crash_question(self):
        new = ('[rt] [online] this installation is new to the session service: it plays friends by friend code now, and '
               'strangers once it has solved its puzzle (about a minute of one core, once, in the background)\n')
        good = GOOD_LOG + new + (
            "[rt] [online] this installation's puzzle is solved (32 tries, 41 s): Quick Match and the hosting list are open to it\n"
            '[rt] [session] Player Review: asking what happened, to report it\n'
            '[rt] [session] Player Review: a report about 0009000000000002 sent: status 0, kept\n'
            '[rt] [session] the match is over: View + B or F4 reports the other player\n'
            '[rt] [session] Report a player: asking what happened, to report it\n'
            '[rt] [session] Report a player: a report about 0009000000000002 sent: status 0, reported already\n'
            '[rt] [online] the game crashed in a match with another player: the next start asks whether to report it\n'
            '[rt] [session] the game crashed in an online match 2 minute(s) ago (signal 11 at guest 82676AF8): asking whether to '
            'report it\n'
            '[rt] [session] a report after the crash, about 0009000000000002: status 0, kept\n')
        service = SERVICE_LOG + (
            '[service] a new installation plays strangers once it has solved its puzzle (11 bits, 0 installation(s) let in so far)\n'
            '[service] report notices go to a Discord channel (--discord-webhook-file)\n'
            '[service] Hosty (10.1.2.3) solved its puzzle: a new installation, let in to matches with strangers\n'
            '[service] report from 00112233 about ffeeddcc: player, can not be checked; kept for review\n'
            '[service] report from 00112233 about ffeeddcc: crash, the two played that match; kept for review\n')
        self.write('host/backbreaker.log', good)
        self.write('service.log', service)
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 0, out)
        for line in ('puzzle is solved (32 tries, 41 s)', 'Player Review: a report about 0009000000000002 sent: status 0, kept',
                     'the next start asks whether to report it', 'a report after the crash, about 0009000000000002: status 0',
                     'solved its puzzle: a new installation', 'about ffeeddcc: player, can not be checked; kept for review',
                     'report notices go to a Discord channel', 'a new installation plays strangers',
                     'the match is over: View + B or F4', 'Report a player: a report about 0009000000000002 sent: status 0'):
            self.assertIn(line, out)

        bad = GOOD_LOG + new + (
            '[rt] WARNING: [online] the session service lets in only so many new installations from one network a week: matches '
            'with strangers open to this one in 3 day(s) (friend codes work now)\n'
            '[rt] [session] Player Review: a report about 0009000000000002 sent: status 4\n'
            '[rt] [session] Report a player: a report about 0009000000000002 sent: status 6\n')
        self.write('host/backbreaker.log', bad)
        self.write('service.log', service + (
            '[service] report from ffeeddcc about 00112233: framing, confirmed; kept for review\n'
            '[service] report from ffeeddcc about 00112233: player, can not be checked; not kept (no --reports-file)\n'
            '[service] a report notice did not reach Discord (500): the reports are kept all the same\n'))
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 1)
        self.assertIn('the puzzle was not solved in this log', out)
        look = out.split('== To look at', 1)[1]
        for what in ('new installations from one network a week', 'a report the service did not take: [session] Player Review',
                     'a report the service did not take: [session] Report a player',
                     "a datagram out of the game's framing was reported", 'a report was not kept',
                     'a report notice did not reach Discord'):
            self.assertIn(what, look)
        self.assertNotIn('can not be checked; kept for review', look, "the players' own reports are the test's")

    def test_the_online_name(self):
        asked = GOOD_LOG + (
            '[rt] WARNING: [online] the session service does not take the name "Rude": playing as Player 1234 until another is chosen\n'
            '[rt] [online] the session service does not take the name in the settings: the player is asked for one once the window is up\n'
            '[rt] [online] asking for the online name\n'
            '[rt] [online] changing the name other players see from "Player 1234" to "Hosty": connecting again under it\n'
            '[rt] [online] the name other players see is "Hosty" now\n')
        self.write('host/backbreaker.log', asked)
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 0, out)
        for line in ('playing as Player 1234 until another is chosen', 'the name other players see is "Hosty" now'):
            self.assertIn(line, out)
        self.write('host/backbreaker.log', GOOD_LOG + (
            '[rt] WARNING: [online] the name did not change to "Hosty" (the session service did not answer): it stays "Player 1234"\n'))
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 1, out)
        self.assertIn('the name did not change to "Hosty"', out.split('== To look at', 1)[1])

    def test_a_log_without_online_play_says_so(self):
        self.write('backbreaker.log', '[rt] built from 0123abc (main, built 2026-12-03)\n[rt] [gpu] something\n')
        code, out = self.run_check(self.dir.name)
        self.assertEqual(code, 1)
        self.assertIn('no online play in this log', out)

    def test_nothing_readable(self):
        self.write('notes.txt', 'we played two matches\n')
        code, _ = self.run_check(self.dir.name)
        self.assertEqual(code, 2)


if __name__ == '__main__':
    unittest.main()
