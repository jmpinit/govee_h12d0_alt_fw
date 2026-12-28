"""High-level API to a lamp over TCP (Wi-Fi) or Bluetooth LE."""

import collections
import os
import socket
import struct
import sys
import time

from . import wire
from .secure import AUTH, ENROLL, Session
from .sshkeys import KnownDevices, fingerprint, load_signer

DEFAULT_PORT = 4242


class DeviceError(Exception):
    def __init__(self, op, status, message):
        self.op, self.status = op, status
        super().__init__(f"{wire.STATUS_NAMES.get(status, status)}: {message}" if message
                         else wire.STATUS_NAMES.get(status, str(status)))


class UnknownDevice(Exception):
    """The device's identity isn't in known_devices (or doesn't match)."""

    def __init__(self, message, pub):
        super().__init__(message)
        self.pub = pub


class TcpStream:
    def __init__(self, host, port=DEFAULT_PORT, timeout=10.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def write(self, data):
        self.sock.sendall(data)

    def read(self, timeout):
        self.sock.settimeout(max(timeout, 0.001))
        try:
            data = self.sock.recv(4096)
        except socket.timeout:
            return b""
        return data if data else None

    def close(self):
        self.sock.close()


def ble_stream(name=None, address=None, timeout=15.0):
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from h12d0_ble import BleStream  # noqa: E402  (needs bleak)

    class Stream(BleStream):
        def read(self, timeout):
            if not self.client.is_connected:
                return None
            return super().read(timeout)

    return Stream(address=address, name=name, timeout=timeout)


class Device:
    """One authenticated session. Use as a context manager."""

    def __init__(self, session):
        self.session = session
        self.events = collections.deque()

    @classmethod
    def connect(cls, host=None, port=DEFAULT_PORT, *, signer=None, ble=None,
                ble_address=None, known=None, accept_new=False, timeout=10.0):
        """Connect over TCP to host, or over BLE (ble = advertised name).

        The device's identity must be in known_devices unless accept_new, in
        which case it is added under the name the device reports.
        """
        signer = signer or load_signer()
        stream = ble_stream(ble, ble_address) if (ble or ble_address) else TcpStream(host, port, timeout)
        try:
            session = Session(stream, signer, AUTH, timeout)
        except BaseException:
            stream.close()
            raise
        dev = cls(session)
        known = known if known is not None else KnownDevices()
        try:
            dev._check_identity(known, host, accept_new)
        except BaseException:
            dev.close()
            raise
        return dev

    def _check_identity(self, known, host, accept_new):
        pub = self.session.device_pub
        name = known.name_of(pub)
        target = (host or "").removesuffix(".local")
        if target in known.entries and known.entries[target] != pub:
            raise UnknownDevice(
                f"the identity of {target} has CHANGED (now {fingerprint(pub)}). If it was "
                f"re-provisioned, remove its line from {known.path}; otherwise someone may be "
                f"impersonating it.", pub)
        if name is None:
            if not accept_new:
                raise UnknownDevice(f"unknown device {fingerprint(pub)}; "
                                    f"rerun with --accept-new to trust it", pub)
            reported = self.status().get("name") or target or "h12d0"
            known.add(reported, pub)
            name = reported
        self.name = name

    @classmethod
    def enroll(cls, stream, signer, timeout=15.0):
        """An enrollment session for provisioning (the device must be in setup mode)."""
        return cls(Session(stream, signer, ENROLL, timeout))

    def close(self):
        self.session.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    # ---- request/response ----

    def request(self, op, body=b"", timeout=10.0):
        self.session.send(bytes([op]) + body)
        deadline = time.monotonic() + timeout
        while True:
            msg = self.session.recv(max(deadline - time.monotonic(), 0.01))
            if msg[0] == wire.EVENT:
                self.events.append(msg)
                continue
            if msg[0] != (op | wire.RESPONSE):
                continue
            r = wire.Reader(msg[2:])
            if msg[1] != 0:
                text = r.value() if r.left() else ""
                raise DeviceError(op, msg[1], text)
            return r

    def next_event(self, timeout=30.0):
        """(event name, text) from the provisioning event stream."""
        while True:
            if not self.events:
                msg = self.session.recv(timeout)
                if msg[0] != wire.EVENT:
                    continue
                self.events.append(msg)
            msg = self.events.popleft()
            if len(msg) >= 3 and msg[1] == wire.EVENT_PROV:
                return wire.PROV_EVENTS.get(msg[2], str(msg[2])), wire.Reader(msg[3:]).value()

    # ---- operations ----

    def ping(self):
        self.request(wire.PING)

    def status(self):
        return self.request(wire.STATUS).mapping()

    def set_time(self, utc_ms=None):
        self.request(wire.TIME_SET, struct.pack("<q", utc_ms if utc_ms is not None else int(time.time() * 1000)))

    def load_program(self, source, name="program"):
        data = source.encode() if isinstance(source, str) else bytes(source)
        self.request(wire.PROG_BEGIN, struct.pack("<I", len(data)) + wire.str8(name))
        for off in range(0, len(data), 1536):
            self.request(wire.PROG_CHUNK, struct.pack("<I", off) + data[off:off + 1536])
        self.request(wire.PROG_COMMIT, timeout=30.0)

    def get_program(self):
        out, off, name = b"", 0, ""
        while True:
            r = self.request(wire.PROG_GET, struct.pack("<I", off))
            total, name = r.u32(), r.str8()
            chunk = r.rest()
            out += chunk
            off += len(chunk)
            if off >= total or not chunk:
                return name, out.decode(errors="replace")

    def use_builtin(self):
        self.request(wire.PROG_BUILTIN)

    def restart(self):
        self.request(wire.PROG_RESTART)

    def schema(self):
        r = self.request(wire.SCHEMA)
        return {"params": r.mapping(), "inputs": r.mapping()}

    def params(self):
        return self.request(wire.PARAMS_GET).mapping()

    def set_params(self, **values):
        self.request(wire.PARAMS_SET, wire.mapping(values))

    def inputs(self):
        return self.request(wire.INPUTS_GET).mapping()

    def push(self, **values):
        self.request(wire.PUSH, wire.mapping(values))

    def logs(self, since=0):
        """[(seq, utc_ms, text)] newer than seq `since`."""
        out = []
        while True:
            r = self.request(wire.LOGS, struct.pack("<I", since))
            batch = [(r.u32(), r.i64(), r.value()) for _ in range(r.u8())]
            if not batch:
                return out
            out += batch
            since = batch[-1][0]

    def keys(self):
        r = self.request(wire.KEYS_LIST)
        out = []
        for _ in range(r.u8()):
            role = r.u8()
            out.append((wire.ROLES.get(role, str(role)), r.take(32), r.str8()))
        return out

    def add_key(self, pub, role="admin", comment=""):
        self.request(wire.KEYS_ADD, bytes([wire.ROLE_IDS[role]]) + pub + wire.str8(comment[:47]))

    def remove_key(self, pub):
        self.request(wire.KEYS_REMOVE, pub)

    def settings(self):
        return self.request(wire.SETTINGS_GET).mapping()

    def set_settings(self, **values):
        self.request(wire.SETTINGS_SET, wire.mapping(values))

    def set_wifi(self, ssid, psk=""):
        self.request(wire.WIFI_SET, wire.str8(ssid) + wire.str8(psk))

    def retry_wifi(self):
        self.request(wire.WIFI_RETRY)

    def preview(self, start_ms, speed=60.0, duration_s=3600):
        self.request(wire.PREVIEW, struct.pack("<qdI", start_ms, float(speed), int(duration_s)))

    def preview_stop(self):
        self.request(wire.PREVIEW_STOP)

    # ---- provisioning (enroll sessions) ----

    def prov_info(self):
        return self.request(wire.PROV_INFO).mapping()

    def prov_key(self, pub, role="admin", comment=""):
        self.request(wire.PROV_KEY, bytes([wire.ROLE_IDS[role]]) + pub + wire.str8(comment[:47]))

    def prov_apply(self, **settings):
        self.request(wire.PROV_APPLY, wire.mapping(settings))
