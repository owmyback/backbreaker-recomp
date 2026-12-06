"""The session service's side of the online protocol's cryptography (docs/online-protocol.md,
version 2): the Noise_IK_25519_ChaChaPoly_BLAKE2b handshake, both roles, and the replay window.

The game's side is runtime/online/noise.cpp over Monocypher. This file computes the same things
with other implementations on purpose: X25519 and ChaCha20-Poly1305 from OpenSSL (the
`cryptography` package), BLAKE2b and HMAC from Python's standard library. A handshake between a
game and the service only succeeds if the two agree, so each one checks the other.

The names (MixHash, MixKey, EncryptAndHash, Split) are the Noise specification's (revision 34).
The service is always the responder; the initiator here is for the tests.
"""
import hashlib
import hmac
import struct

from cryptography.exceptions import InvalidTag
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305

NAME = b'Noise_IK_25519_ChaChaPoly_BLAKE2b'
DH_SIZE, TAG_SIZE, HASH_SIZE = 32, 16, 64
WINDOW = 256


class Refused(Exception):
    """The message is not what the handshake or the key allows. Nothing was learned from it."""


def secret_key(raw=None):
    return X25519PrivateKey.from_private_bytes(raw) if raw is not None else X25519PrivateKey.generate()


def public_bytes(key):
    return key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def secret_bytes(key):
    return key.private_bytes(serialization.Encoding.Raw, serialization.PrivateFormat.Raw, serialization.NoEncryption())


def dh(secret, public):
    """X25519. An all-zero result (a public key of low order) is refused: OpenSSL raises for it."""
    try:
        return secret.exchange(X25519PublicKey.from_public_bytes(public))
    except ValueError as e:
        raise Refused('a public key that gives no shared secret') from e


_NONCE = struct.Struct('<4xQ')  # four zero bytes, then the counter


def nonce_bytes(counter):
    return _NONCE.pack(counter)


def cipher(key):
    """A key made ready once, for every packet of a connection: seal and open_ take one in place of
    the key's 32 bytes, and a relay that does so spends a good part less on each packet."""
    return key if isinstance(key, ChaCha20Poly1305) else ChaCha20Poly1305(key)


def seal(key, counter, ad, plain):
    return cipher(key).encrypt(_NONCE.pack(counter), bytes(plain), bytes(ad))


def open_(key, counter, ad, sealed):
    if len(sealed) < TAG_SIZE:
        raise Refused('too short for a tag')
    try:
        return cipher(key).decrypt(_NONCE.pack(counter), bytes(sealed), bytes(ad))
    except InvalidTag as e:
        raise Refused('wrong tag') from e


def blake2b(data):
    return hashlib.blake2b(data).digest()


def hmac_blake2b(key, data):
    return hmac.new(key, data, hashlib.blake2b).digest()


def hkdf2(chaining_key, material):
    temp = hmac_blake2b(chaining_key, material)
    first = hmac_blake2b(temp, b'\x01')
    return first, hmac_blake2b(temp, first + b'\x02')


class _Symmetric:
    def __init__(self, prologue):
        self.h = NAME.ljust(HASH_SIZE, b'\0')  # shorter than a hash: padded, not hashed
        self.ck = self.h
        self.k = None
        self.mix_hash(prologue)

    def mix_hash(self, data):
        self.h = blake2b(self.h + data)

    def mix_key(self, material):
        self.ck, temp = hkdf2(self.ck, material)
        self.k = temp[:32]

    # In this pattern every key encrypts exactly one thing, so the nonce is always 0
    def encrypt_and_hash(self, plain):
        sealed = seal(self.k, 0, self.h, plain)
        self.mix_hash(sealed)
        return sealed

    def decrypt_and_hash(self, sealed):
        plain = open_(self.k, 0, self.h, sealed)
        self.mix_hash(sealed)
        return plain

    def split(self):
        first, second = hkdf2(self.ck, b'')
        return first[:32], second[:32]


class Responder:
    """<- s (known to the initiator beforehand); -> e, es, s, ss; <- e, ee, se."""

    def __init__(self, static, prologue, ephemeral=None):
        self.s = static
        self.e = ephemeral  # given by the tests' vectors only
        self.state = _Symmetric(prologue)
        self.state.mix_hash(public_bytes(static))
        self.remote_static = None
        self._re = None

    def read(self, message):
        """The initiator's message: its payload. Sets remote_static (the initiator's public key,
        proven by the message). Raises Refused."""
        if len(message) < DH_SIZE + DH_SIZE + TAG_SIZE + TAG_SIZE:
            raise Refused('too short for a first message')
        st = self.state
        re = bytes(message[:DH_SIZE])
        st.mix_hash(re)
        st.mix_key(dh(self.s, re))                                                # es
        rs = st.decrypt_and_hash(message[DH_SIZE:DH_SIZE + DH_SIZE + TAG_SIZE])   # s
        st.mix_key(dh(self.s, rs))                                                # ss
        payload = st.decrypt_and_hash(message[DH_SIZE + DH_SIZE + TAG_SIZE:])
        self._re, self.remote_static = re, rs
        return payload

    def write(self, payload):
        """The answer and the two keys: (message, key for what the initiator sends, key for what
        the responder sends)."""
        st = self.state
        e = self.e or secret_key()
        message = public_bytes(e)
        st.mix_hash(message)
        st.mix_key(dh(e, self._re))            # ee
        st.mix_key(dh(e, self.remote_static))  # se
        message += st.encrypt_and_hash(payload)
        from_initiator, from_responder = st.split()
        return message, from_initiator, from_responder

    @property
    def handshake_hash(self):
        return self.state.h


class Initiator:
    """The game's half, here for the tests (the game's own is runtime/online/noise.cpp)."""

    def __init__(self, static, remote_static, prologue, ephemeral=None):
        self.s, self.rs = static, bytes(remote_static)
        self.e = ephemeral or secret_key()
        self.state = _Symmetric(prologue)
        self.state.mix_hash(self.rs)

    def write(self, payload):
        st = self.state
        message = public_bytes(self.e)
        st.mix_hash(message)
        st.mix_key(dh(self.e, self.rs))                       # es
        message += st.encrypt_and_hash(public_bytes(self.s))  # s
        st.mix_key(dh(self.s, self.rs))                       # ss
        return message + st.encrypt_and_hash(payload)

    def read(self, message):
        """(payload, key for what the initiator sends, key for what the responder sends)."""
        if len(message) < DH_SIZE + TAG_SIZE:
            raise Refused('too short for an answer')
        st = self.state
        saved = (st.h, st.ck, st.k)
        try:
            re = bytes(message[:DH_SIZE])
            st.mix_hash(re)
            st.mix_key(dh(self.e, re))  # ee
            st.mix_key(dh(self.s, re))  # se
            payload = st.decrypt_and_hash(message[DH_SIZE:])
        except Refused:
            st.h, st.ck, st.k = saved  # a forged answer must not stop the real one
            raise
        from_initiator, from_responder = st.split()
        return payload, from_initiator, from_responder

    @property
    def handshake_hash(self):
        return self.state.h


PAIR_LABEL = b'backbreaker-recomp online players'
DATAGRAM_OVERHEAD = 8 + TAG_SIZE


def pair_keys(secret, their_public):
    """The players' own keys (runtime/online/noise.h, pairKeys): (key to send with, key to receive
    with). The service never calls this: it has neither player's secret. Here for the tests."""
    mine = public_bytes(secret)
    if mine == bytes(their_public):
        raise Refused('its own key')
    lower, higher = sorted((mine, bytes(their_public)))
    first, second = hkdf2(blake2b(PAIR_LABEL + lower + higher), dh(secret, their_public))
    return (first[:32], second[:32]) if mine == lower else (second[:32], first[:32])


def seal_datagram(key, counter, data):
    number = struct.pack('>Q', counter)
    return number + seal(key, counter, number, data)


def open_datagram(key, window, packet):
    if len(packet) < DATAGRAM_OVERHEAD:
        raise Refused('too short')
    counter, = struct.unpack_from('>Q', packet)
    if not window.fresh(counter):
        raise Refused('a number taken before')
    data = open_(key, counter, packet[:8], packet[8:])
    window.take(counter)
    return data


class ReplayWindow:
    """Which packet numbers were taken (runtime/online/noise.h has the same): one up to 255
    behind the newest is still taken, once."""

    def __init__(self):
        self.highest = None
        self.seen = 0  # bit i stands for highest - i

    def fresh(self, counter):
        if self.highest is None or counter > self.highest:
            return True
        behind = self.highest - counter
        return behind < WINDOW and not (self.seen >> behind) & 1

    def take(self, counter):
        """After the packet's tag was checked, never before."""
        if self.highest is None or counter > self.highest:
            shift = 0 if self.highest is None else counter - self.highest
            self.seen = ((self.seen << shift) | 1) & ((1 << WINDOW) - 1) if shift < WINDOW else 1
            self.highest = counter
        elif self.highest - counter < WINDOW:
            self.seen |= 1 << (self.highest - counter)
