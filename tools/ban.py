#!/usr/bin/env python3
"""Edits the session service's ban list, the file it reads with --ban-file (#223).

    tools/ban.py FILE add GAME --reason WORD (--days N | --for-good) [--strangers | --name]
    tools/ban.py FILE remove GAME
    tools/ban.py FILE list [--all]
    tools/ban.py FILE prune

GAME is the game's identity, 32 hexadecimal digits, or its public key, 64. A ban with --strangers
keeps the game out of Quick Match and the "who's hosting" list, and its own matches out of both;
friend codes still work. One with --name hides the name the game gives: others see "Player" and four
digits in its place, in a search's results and the list. Without either the service doesn't take
the game at all. A running service
reads the file again within a second of a change.

The file is written whole or not at all, and by one copy of this tool at a time. A file with a
line that is not a ban is left alone until that line is put right by hand, so nothing in it is
lost. docs/online-protocol.md ("Bans") has the format. Nothing bans a game by itself: a person
decides (docs/multiplayer.md, "Moderation").
"""
import argparse
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # also under python -I
import session_service as ss  # noqa: E402

HEADER = ('# Bans for tools/session_service.py --ban-file, written by tools/ban.py.\n'
          '# identity scope added until reason (docs/online-protocol.md, "Bans")\n')
PUBLIC_KEY = re.compile(r'[0-9a-f]{64}$')


def identity(text):
    text = text.strip().lower()
    if ss.BAN_IDENTITY.match(text):
        return text
    if PUBLIC_KEY.match(text):
        return ss.identity_of(bytes.fromhex(text))
    raise argparse.ArgumentTypeError('a game is named by its identity (32 hexadecimal digits) or its public key (64)')


def reason(text):
    if not ss.BAN_REASON.match(text):
        raise argparse.ArgumentTypeError('one word: lowercase letters, digits and -, 24 characters at most')
    return text


class Locked:
    """FILE.lock, held for as long as the file is read, changed and written."""

    def __init__(self, path):
        self.path = path + '.lock'

    def __enter__(self):
        self.fd = os.open(self.path, os.O_WRONLY | os.O_CREAT | getattr(os, 'O_NOFOLLOW', 0), 0o600)
        try:
            import fcntl
            fcntl.flock(self.fd, fcntl.LOCK_EX)
        except ImportError:  # Windows: one person edits a group's own list
            pass
        return self

    def __exit__(self, *_):
        os.close(self.fd)


def read(path):
    try:
        with open(path, encoding='ascii') as f:
            text = f.read()
    except FileNotFoundError:
        return {}
    bans, bad = ss.parse_bans(text)
    if bad:
        sys.exit(f'{path}: line(s) {", ".join(map(str, bad))} are not a ban; put them right by hand first, nothing was changed')
    return bans


def write(path, bans):
    try:
        mode = os.stat(path).st_mode & 0o755  # as it was, and never writable by others: the service would not read it
    except FileNotFoundError:
        mode = 0o644  # the service may run as a user of its own: it must be able to read the list
    part = path + '.part'
    try:
        os.unlink(part)  # one an earlier run left; never written through
    except FileNotFoundError:
        pass
    fd = os.open(part, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, 'O_NOFOLLOW', 0), mode)
    with os.fdopen(fd, 'w', encoding='ascii') as f:
        f.write(HEADER)
        for b in sorted(bans.values(), key=lambda b: (b.added, b.identity)):
            f.write(b.line() + '\n')
        f.flush()
        os.fsync(f.fileno())
    os.chmod(part, mode)  # the umask may have taken some away
    os.replace(part, path)


def describe(b, wall):
    left = b.days_left(wall)
    state = 'for good' if left == ss.FOR_GOOD else f'{left} day(s) left' if left else 'ended'
    return f'{b.line()}  ({state})'


def main(argv=None, wall=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('file')
    sub = ap.add_subparsers(dest='command', required=True)
    add = sub.add_parser('add', help='ban a game, or change its ban')
    add.add_argument('game', type=identity)
    add.add_argument('--reason', type=reason, required=True)
    length = add.add_mutually_exclusive_group(required=True)
    length.add_argument('--days', type=int, help='how long, in whole days from today (UTC)')
    length.add_argument('--for-good', action='store_true')
    scope = add.add_mutually_exclusive_group()
    scope.add_argument('--strangers', action='store_true',
                       help='only out of matches with strangers (Quick Match, the list); friend codes still work')
    scope.add_argument('--name', action='store_true', help='only its name hidden: others see "Player" and four digits')
    remove = sub.add_parser('remove', help="end a game's ban now")
    remove.add_argument('game', type=identity)
    show = sub.add_parser('list', help='the bans in force')
    show.add_argument('--all', action='store_true', help='those that have ended too')
    sub.add_parser('prune', help='take out the bans that have ended')
    args = ap.parse_args(argv)
    wall = time.time() if wall is None else wall

    if args.command == 'add' and args.days is not None and not 1 <= args.days <= 3650:
        ap.error('--days is 1 to 3650; for longer, --for-good')
    with Locked(args.file):
        bans = read(args.file)
        if args.command == 'list':
            for b in sorted(bans.values(), key=lambda b: (b.added, b.identity)):
                if args.all or b.days_left(wall):
                    print(describe(b, wall))
            return 0
        if args.command == 'add':
            today = ss.parse_day(ss.day_text(wall))
            until = None if args.for_good else today + (args.days + 1) * ss.DAY
            b = ss.Ban(args.game, 'strangers' if args.strangers else 'name' if args.name else 'all', today, until, args.reason)
            was = bans.get(args.game)
            bans[args.game] = b
            print(('changed: ' if was else 'banned: ') + describe(b, wall))
        elif args.command == 'remove':
            if bans.pop(args.game, None) is None:
                print(f'{args.game} is not on the list')
                return 1
            print(f'removed: {args.game}')
        elif args.command == 'prune':
            ended = [i for i, b in bans.items() if not b.days_left(wall)]
            for i in ended:
                del bans[i]
            print(f'{len(ended)} ended ban(s) taken out, {len(bans)} left')
        write(args.file, bans)
    return 0


if __name__ == '__main__':
    sys.exit(main())
