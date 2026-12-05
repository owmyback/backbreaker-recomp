#!/usr/bin/env python3
"""Watches the session service from outside its machine: as an AWS Lambda function, or by hand.

The service's own alerts (--alerts-webhook-file) say when it starts and stops, but a machine that
goes down whole is only reported once it is back. This asks the service from elsewhere, every few
minutes, whether it answers: a hello with protocol version 0, which a running service of any
version refuses at once, keeping nothing for it and logging nothing. Two checks in a row without
an answer put a message in the alerts channel (the webhook the service's own alerts use), and the
first answer after that puts another.

As a Lambda function (Python 3.13, handler outside_watch.handler), from its environment:
  BB_WATCH_HOST, BB_WATCH_PORT (31000)  the service
  BB_WATCH_WEBHOOK_PARAM  an SSM SecureString parameter that holds the alerts webhook's URL
  BB_WATCH_STATE_PARAM    an SSM String parameter it keeps its state in (made on the first run)
docs/online-protocol.md ("Outside watch") has the commands that set it up.
By hand: python3 -I tools/outside_watch.py HOST [PORT] says whether the service answers.
"""
import json
import os
import socket
import sys
import time
import urllib.error
import urllib.request

HELLO, COOKIE, REFUSED = 1, 0x81, 0x85  # session_service.py
HELLO_SIZE = 32
TRIES, WAIT = 3, 2.0  # hellos a check sends, and the seconds it waits for each one's answer
DOWN_AFTER = 2        # checks in a row without an answer before the alert


def answers(host, port, tries=TRIES, wait=WAIT):
    """True when the service at host:port answers a hello."""
    try:
        address = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_DGRAM)[0][4]
    except OSError:
        return False
    hello = bytes([HELLO, 0, 0]).ljust(HELLO_SIZE, b'\0')
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        for _ in range(tries):
            try:
                s.sendto(hello, address)
            except OSError:
                time.sleep(wait)
                continue
            deadline = time.monotonic() + wait
            while (left := deadline - time.monotonic()) > 0:
                s.settimeout(left)
                try:
                    reply, where = s.recvfrom(64)
                except (socket.timeout, OSError):
                    break
                if where[0] == address[0] and reply[:1] in (bytes([COOKIE]), bytes([REFUSED])):
                    return True
    return False


def when(now):
    return time.strftime('%Y-%m-%d %H:%M UTC', time.gmtime(now))


def step(state, up, now):
    """The state after a check, and the message to post (None for none)."""
    failures = 0 if up else state.get('failures', 0) + 1
    since = None if up else (state.get('since') or when(now))
    alerted, message = state.get('alerted', False), None
    if not up and failures >= DOWN_AFTER and not alerted:
        alerted = True
        message = (f'The session service has not answered from outside its machine since {since} '
                   f'({failures} checks in a row): the machine, its network or the service is down.')
    elif up and alerted:
        alerted = False
        message = f'The session service answers from outside its machine again (it did not from {state.get("since")}).'
    return {'failures': failures, 'alerted': alerted, 'since': since}, message


def post(url, text):
    """One message through the webhook: True when Discord took it. A second try after a 429."""
    body = json.dumps({'content': text, 'username': 'Backbreaker outside watch',
                       'allowed_mentions': {'parse': []}}).encode()
    for attempt in range(2):
        request = urllib.request.Request(url, data=body, method='POST', headers={
            'Content-Type': 'application/json', 'User-Agent': 'DiscordBot (outside watch, 1)'})
        try:
            with urllib.request.urlopen(request, timeout=10) as reply:
                return reply.status in (200, 204)
        except urllib.error.HTTPError as e:
            e.close()
            if e.code != 429 or attempt:
                print(f'the alert did not reach Discord ({e.code})', flush=True)
                return False
            time.sleep(5)
        except (urllib.error.URLError, OSError, ValueError) as e:
            print(f'the alert did not reach Discord ({getattr(e, "reason", None) or e.__class__.__name__})', flush=True)
            return False
    return False


def handler(event=None, context=None):
    import boto3  # in the Lambda runtime; not needed by hand
    ssm = boto3.client('ssm')
    name = os.environ['BB_WATCH_STATE_PARAM']
    try:
        state = json.loads(ssm.get_parameter(Name=name)['Parameter']['Value'])
    except ssm.exceptions.ParameterNotFound:
        state = {}
    up = answers(os.environ['BB_WATCH_HOST'], int(os.environ.get('BB_WATCH_PORT', '31000')))
    new, message = step(state, up, time.time())
    if message:
        url = ssm.get_parameter(Name=os.environ['BB_WATCH_WEBHOOK_PARAM'], WithDecryption=True)['Parameter']['Value']
        if not post(url, message):
            new['alerted'] = state.get('alerted', False)  # said at the next check instead
    if new != state:
        ssm.put_parameter(Name=name, Value=json.dumps(new), Type='String', Overwrite=True)
    print(json.dumps({'up': up, **new}), flush=True)
    return {'up': up, **new}


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__.split('By hand: ')[1].strip())
    ok = answers(sys.argv[1], int(sys.argv[2]) if len(sys.argv) == 3 else 31000)
    print('the service answers' if ok else 'no answer')
    sys.exit(0 if ok else 1)
