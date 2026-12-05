#!/usr/bin/env python3
"""Reads the reports the session service keeps (--reports-file), for the people who review them (#223).

    tools/reports.py FILE summary [--days N]
    tools/reports.py FILE list [--days N] [--about IDENTITY]
    tools/reports.py FILE prune --days N

summary has a line for each player reported, the most reported first: how many different
players reported it, how many of the reports about a datagram the service confirmed, and the
names it gave. A report about how someone played or about a name counts for little on its own;
several players who each say the same thing, or a confirmed report, are what to look at first.
list shows each report, the newest last, with what its player wrote and, for a datagram, the
rule it broke (one marked "fitted" is a rule fitted to the traffic seen, not one the game itself
enforces: read the datagram before deciding). A report after a crash says where the reporter's
game crashed in a match with that player: most crashes are the game's own bugs, so these count
when several point at one player, and the place tells a developer whether a known bug did it. --about narrows it to one player (an identity, or
the start of one). prune takes out the reports older than N days.

Nothing here bans anyone: a person decides, and tools/ban.py writes it (docs/multiplayer.md,
"Moderation"). docs/online-protocol.md ("Reports") has the format.
"""
import argparse
import calendar
import collections
import json
import os
import sys
import time


def read(path):
    """The reports, oldest first, and the numbers of the lines that are not one (left as they are)."""
    out, bad = [], []
    with open(path) as f:
        for n, line in enumerate(f, 1):
            try:
                entry = json.loads(line)
                entry['_when'] = calendar.timegm(time.strptime(entry['when'], '%Y-%m-%dT%H:%M:%SZ'))
                if not (isinstance(entry['accused']['identity'], str) and isinstance(entry['reporter']['identity'], str)):
                    raise ValueError
                out.append(entry)
            except (ValueError, KeyError, TypeError):
                bad.append(n)
    return out, bad


def recent(reports, days, wall):
    return [r for r in reports if days is None or wall - r['_when'] <= days * 86400]


def summary(reports):
    by = collections.defaultdict(list)
    for r in reports:
        by[r['accused']['identity']].append(r)
    rows = []
    for identity, rs in by.items():
        reporters = {r['reporter']['identity'] for r in rs}
        confirmed = sum(r['kind'] == 'framing' and r.get('checked') == 'confirmed' for r in rs)
        crashes = sum(r['kind'] == 'crash' for r in rs)
        names = sorted({r['accused']['name'] for r in rs})
        rows.append((confirmed, len(reporters), identity, len(rs), names, max(r['when'] for r in rs), crashes))
    rows.sort(key=lambda row: (-row[0], -row[1], row[5]))
    return [f'{identity}  {n} report(s) from {who} player(s), {confirmed} confirmed'
            + (f', {crashes} after a crash' if crashes else '') + f'; names {", ".join(names)}; latest {latest}'
            for confirmed, who, identity, n, names, latest, crashes in rows]


def describe(r):
    a, by = r['accused'], r['reporter']
    line = f'{r["when"]}  {a["identity"]} ({a["name"]}) reported by {by["identity"]} ({by["name"]}): '
    if r['kind'] == 'framing':
        line += f'a datagram, {r.get("checked")}'
        if r.get('problem'):
            line += f': {r["problem"]}' + (' (a fitted rule)' if r.get('fitted_rule') else '')
        if r.get('datagram'):
            line += f'\n      {r["datagram"][:160]}{"..." if len(r["datagram"]) > 160 else ""}'
    elif r['kind'] == 'crash':
        line += f'the reporter\'s game crashed in their match of {r.get("met")}: {r.get("crash")}'
        if r.get('note'):
            line += f'; "{r["note"]}"'
    else:
        line += f'"{r.get("note", "")}"'
    return line


def prune(path, days, wall):
    """Writes the file again without the reports older than `days`, holding the lock the service
    takes to add one, and puts the new file in place before letting go of it. The new file has the
    old one's owner: run as root (the file is the service's user's), it would otherwise be root's,
    and the service could add no report to it."""
    import fcntl
    fd = os.open(path, os.O_RDWR)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        owner = os.fstat(fd)
        with open(path) as f:
            lines = f.readlines()
        kept, gone = [], 0
        for line in lines:
            try:
                when = calendar.timegm(time.strptime(json.loads(line)['when'], '%Y-%m-%dT%H:%M:%SZ'))
            except (ValueError, KeyError, TypeError):
                kept.append(line)  # not a report: left for a person to look at
                continue
            if wall - when > days * 86400:
                gone += 1
            else:
                kept.append(line)
        part = path + '.part'
        out = os.open(part, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        if (owner.st_uid, owner.st_gid) != (os.geteuid(), os.getegid()):
            os.fchown(out, owner.st_uid, owner.st_gid)
        with os.fdopen(out, 'w') as f:
            f.writelines(kept)
            f.flush()
            os.fsync(f.fileno())
        os.replace(part, path)
    finally:
        os.close(fd)
    return gone, len(kept)


def main(argv=None, wall=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('file')
    sub = ap.add_subparsers(dest='what', required=True)
    for name in ('summary', 'list'):
        p = sub.add_parser(name)
        p.add_argument('--days', type=int, help='only the reports of the last N days')
        if name == 'list':
            p.add_argument('--about', metavar='IDENTITY', help='only the reports about this player (or players whose identity starts so)')
    p = sub.add_parser('prune')
    p.add_argument('--days', type=int, required=True, help='take out the reports older than this')
    args = ap.parse_args(argv)
    wall = time.time() if wall is None else wall
    if not os.path.exists(args.file):
        print(f'no reports file at {args.file}', file=sys.stderr)
        return 1
    if args.what == 'prune':
        if args.days < 1:
            ap.error('--days is 1 or more')
        gone, left = prune(args.file, args.days, wall)
        print(f'{gone} report(s) older than {args.days} day(s) taken out, {left} left')
        return 0
    reports, bad = read(args.file)
    if bad:
        print(f'line(s) {", ".join(map(str, bad[:10]))} of {args.file} are not a report: left out', file=sys.stderr)
    reports = recent(reports, args.days, wall)
    if args.what == 'summary':
        lines = summary(reports)
    else:
        about = (args.about or '').lower()
        lines = [describe(r) for r in reports if r['accused']['identity'].startswith(about)]
    print('\n'.join(lines) if lines else 'no reports')
    return 0


if __name__ == '__main__':
    sys.exit(main())
