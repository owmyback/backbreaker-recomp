#!/usr/bin/env python3
"""A session service whose relay misbehaves, for scripts/online_test.sh --tamper: the service a
game must be safe from when the relay is somebody else's machine, or somebody got into it.

Every datagram it relays it also sends a second time (a replay). Every seventh arrives with one
bit changed, and after every fiftieth it adds one of its own making, addressed as if from the
other player. A game hands none of the three to the game's packet handlers (the players' own
keys, docs/online-protocol.md); the match goes on over the datagrams that are left.

Not a tool: it takes the options of tools/session_service.py and is started by the test.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
import session_service as ss  # noqa: E402


class TamperingService(ss.Service):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.count = 0
        self.tampered = {'repeated': 0, 'changed': 0, 'invented': 0}

    def send(self, c, kind, body=b''):
        if kind != ss.DATA_IN:
            return super().send(c, kind, body)
        self.count += 1
        if self.count % 7 == 0:
            changed = bytearray(body)
            changed[4 + (self.count // 7) % (len(body) - 4)] ^= 0x10  # anywhere after the source address
            body = bytes(changed)
            self.tampered['changed'] += 1
        super().send(c, kind, body)
        super().send(c, kind, body)
        self.tampered['repeated'] += 1
        if self.count % 50 == 0:
            # What an attacker would aim at the game's packet handlers: a number ahead of the real
            # ones, then bytes of its choosing
            super().send(c, kind, body[:4] + struct.pack('>Q', 1 << 40 | self.count) + os.urandom(120))
            self.tampered['invented'] += 1

    def log(self, text):
        if text.startswith('stopped'):
            t = self.tampered
            text += f'; tampering: {t["repeated"]} repeated, {t["changed"]} changed, {t["invented"]} invented'
        super().log(text)


if __name__ == '__main__':
    sys.exit(ss.main(TamperingService))
