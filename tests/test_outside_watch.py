#!/usr/bin/env python3
"""tools/outside_watch.py: the check against a real service on this machine (no game, no
network beyond 127.0.0.1), and when the watch posts an alert. Needs the `cryptography` package,
as the service does."""
import os
import socket
import sys
import threading
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
import online_noise as noise  # noqa: E402
import outside_watch as ow  # noqa: E402
import session_service as ss  # noqa: E402


class Check(unittest.TestCase):
    def test_a_running_service_answers(self):
        # The service itself, on a free port: a hello with protocol version 0 gets its refusal
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(('127.0.0.1', 0))
        sock.settimeout(0.05)
        service = ss.Service(sock, noise.secret_key())
        service.log = lambda text: None
        stop = threading.Event()

        def serve():
            while not stop.is_set():
                try:
                    packet, where = sock.recvfrom(2048)
                except socket.timeout:
                    continue
                service.handle(packet, where)

        t = threading.Thread(target=serve)
        t.start()
        try:
            self.assertTrue(ow.answers('127.0.0.1', sock.getsockname()[1], tries=2, wait=1.0))
        finally:
            stop.set()
            t.join()
            sock.close()

    def test_nobody_there(self):
        # A port nothing answers on: no answer, after the tries
        quiet = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        quiet.bind(('127.0.0.1', 0))
        try:
            self.assertFalse(ow.answers('127.0.0.1', quiet.getsockname()[1], tries=2, wait=0.1))
        finally:
            quiet.close()

    def test_something_else_answering_is_not_the_service(self):
        other = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        other.bind(('127.0.0.1', 0))
        other.settimeout(1.0)

        def echo():
            for _ in range(2):
                try:
                    packet, where = other.recvfrom(64)
                except socket.timeout:
                    return
                other.sendto(b'\x00not the service', where)

        t = threading.Thread(target=echo)
        t.start()
        try:
            self.assertFalse(ow.answers('127.0.0.1', other.getsockname()[1], tries=2, wait=0.2))
        finally:
            t.join()
            other.close()


class Alerts(unittest.TestCase):
    def test_one_missed_check_says_nothing(self):
        state, message = ow.step({}, False, 0)
        self.assertIsNone(message)
        state, message = ow.step(state, True, 300)
        self.assertIsNone(message)
        self.assertEqual(state, {'failures': 0, 'alerted': False, 'since': None})

    def test_down_once_then_up_once(self):
        state, messages = {}, []
        for i, up in enumerate([False, False, False, False, True, True]):
            state, message = ow.step(state, up, 120 * i)
            messages.append(message)
        self.assertIsNone(messages[0])
        self.assertIn('has not answered', messages[1])
        self.assertIn('1970-01-01 00:00 UTC', messages[1])  # since the first missed check
        self.assertEqual(messages[2:4], [None, None])
        self.assertIn('answers from outside its machine again', messages[4])
        self.assertIsNone(messages[5])


if __name__ == '__main__':
    unittest.main()
