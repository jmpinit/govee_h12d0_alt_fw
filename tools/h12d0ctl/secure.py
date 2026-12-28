"""Client side of the lamp's secure session (docs/secure-protocol.md).

Mirrors firmware/core/session.c. The transport is any object with
write(bytes), read(timeout) -> bytes and close().
"""

import hashlib
import os
import struct
import time

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from cryptography.hazmat.primitives import serialization
from cryptography.exceptions import InvalidSignature, InvalidTag

MAGIC = b"H12D0"
VERSION = 1
AUTH, ENROLL = 0, 1
TAG = 16
MAX_MSG = 2048
HS_RESULTS = {0: "ok", 1: "this key isn't authorized on the device", 2: "the device isn't accepting enrollment"}


class HandshakeError(Exception):
    pass


def _h(*parts):
    h = hashlib.blake2b(digest_size=32)
    for p in parts:
        h.update(p)
    return h.digest()


def _kdf(ss, h, label):
    return hashlib.blake2b(h + label.encode(), digest_size=32, key=ss).digest()


def _nonce(n):
    return b"\0\0\0\0" + struct.pack("<Q", n)


def _raw(pub):
    return pub.public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)


class Session:
    """An authenticated, encrypted message channel to the device."""

    def __init__(self, stream, signer, mode=AUTH, timeout=10.0):
        self.stream = stream
        self.signer = signer
        self.mode = mode
        self._buf = bytearray()
        self.device_pub = None
        self.role = None
        self.sas = None
        self._handshake(timeout)

    def _send_frame(self, body):
        self.stream.write(struct.pack("<H", len(body)) + body)

    def _recv_frame(self, timeout):
        deadline = time.monotonic() + timeout
        while True:
            if len(self._buf) >= 2:
                n = struct.unpack_from("<H", self._buf)[0]
                if len(self._buf) >= 2 + n:
                    body = bytes(self._buf[2:2 + n])
                    del self._buf[:2 + n]
                    return body
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("no reply from the device")
            data = self.stream.read(min(left, 0.5))
            if data is None:
                raise ConnectionError("connection closed")
            self._buf += data

    def _handshake(self, timeout):
        eph = X25519PrivateKey.generate()
        m1 = MAGIC + bytes([VERSION, self.mode]) + _raw(eph.public_key())
        self._send_frame(m1)
        m2 = self._recv_frame(timeout)
        if len(m2) != 32 + 32 + 64 + TAG:
            raise HandshakeError("unexpected reply; is this an H12D0 lamp?")
        dev_eph = m2[:32]
        ss = eph.exchange(X25519PublicKey.from_public_bytes(dev_eph))
        if ss == bytes(32):
            raise HandshakeError("bad device key")
        h = _h(b"h12d0 v1", m1, dev_eph)
        k_hs_d, k_hs_c = _kdf(ss, h, "hs d2c"), _kdf(ss, h, "hs c2d")
        try:
            pt = ChaCha20Poly1305(k_hs_d).decrypt(_nonce(0), m2[32:], h)
        except InvalidTag:
            raise HandshakeError("device handshake failed to authenticate") from None
        dev_pub, sig = pt[:32], pt[32:]
        try:
            Ed25519PublicKey.from_public_bytes(dev_pub).verify(sig, b"h12d0 v1 device" + h)
        except InvalidSignature:
            raise HandshakeError("device signature invalid") from None
        self.device_pub = dev_pub
        h = _h(h, m2)

        client_sig = self.signer.sign(b"h12d0 v1 client" + h)
        m3 = ChaCha20Poly1305(k_hs_c).encrypt(_nonce(0), self.signer.public + client_sig, h)
        self._send_frame(m3)
        h = _h(h, m3)
        self._k_tx, self._k_rx = _kdf(ss, h, "c2d"), _kdf(ss, h, "d2c")
        self.sas = _kdf(ss, h, "sas")
        self._n_tx = self._n_rx = 0
        m4 = self._open(self._recv_frame(timeout))
        status, role, _mode = m4[0], m4[1], m4[2]
        if status != 0:
            raise HandshakeError(HS_RESULTS.get(status, f"refused ({status})"))
        self.role = role

    def _open(self, body):
        try:
            pt = ChaCha20Poly1305(self._k_rx).decrypt(_nonce(self._n_rx), body, None)
        except InvalidTag:
            raise ConnectionError("message failed to authenticate") from None
        self._n_rx += 1
        return pt

    def send(self, msg):
        if len(msg) > MAX_MSG:
            raise ValueError("message too long")
        self._send_frame(ChaCha20Poly1305(self._k_tx).encrypt(_nonce(self._n_tx), bytes(msg), None))
        self._n_tx += 1

    def recv(self, timeout=10.0):
        return self._open(self._recv_frame(timeout))

    def close(self):
        self.stream.close()


SAS_COLORS = [("red", (255, 40, 40)), ("green", (40, 220, 40)), ("blue", (60, 90, 255)),
              ("yellow", (255, 190, 0)), ("white", (235, 235, 235)), ("magenta", (230, 40, 230))]
SAS_DIGITS = 5


def sas_colors(sas):
    """The colours the device shows on its outer ring, clockwise from the top."""
    return [SAS_COLORS[b % 6] for b in sas[:SAS_DIGITS]]


def random_bytes(n):
    return os.urandom(n)
