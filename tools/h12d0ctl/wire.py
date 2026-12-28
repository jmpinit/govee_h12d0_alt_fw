"""Message encoding shared with firmware/core/codec.h and proto.h."""

import struct

# Operations (firmware/core/proto.h)
PING, STATUS, TIME_SET = 0x00, 0x01, 0x02
PROG_BEGIN, PROG_CHUNK, PROG_COMMIT, PROG_GET, PROG_BUILTIN, PROG_RESTART = range(0x10, 0x16)
SCHEMA, PARAMS_GET, PARAMS_SET, INPUTS_GET = 0x20, 0x21, 0x22, 0x23
PUSH = 0x30
LOGS = 0x40
KEYS_LIST, KEYS_ADD, KEYS_REMOVE = 0x50, 0x51, 0x52
SETTINGS_GET, SETTINGS_SET, WIFI_SET = 0x60, 0x61, 0x62
WIFI_RETRY = 0x63
PREVIEW, PREVIEW_STOP = 0x70, 0x71
PROV_INFO, PROV_KEY, PROV_APPLY = 0x7A, 0x7B, 0x7C
RESPONSE = 0x80
EVENT, EVENT_PROV = 0x7F, 0x01

STATUS_NAMES = {0: "ok", 1: "bad request", 2: "forbidden", 3: "not found", 4: "busy", 5: "failed"}
PROV_EVENTS = {1: "joining", 2: "connected", 3: "failed", 4: "done"}
ROLES = {1: "admin", 2: "input"}
ROLE_IDS = {v: k for k, v in ROLES.items()}

V_NIL, V_FALSE, V_TRUE, V_INT, V_NUM, V_STR = range(6)


def str8(s):
    b = s.encode() if isinstance(s, str) else bytes(s)
    if len(b) > 255:
        raise ValueError("string too long")
    return bytes([len(b)]) + b


def value(v):
    if v is None:
        return bytes([V_NIL])
    if v is True:
        return bytes([V_TRUE])
    if v is False:
        return bytes([V_FALSE])
    if isinstance(v, int):
        return bytes([V_INT]) + struct.pack("<q", v)
    if isinstance(v, float):
        return bytes([V_NUM]) + struct.pack("<d", v)
    if isinstance(v, str):
        b = v.encode()
        return bytes([V_STR]) + struct.pack("<H", len(b)) + b
    raise TypeError(f"can't encode {v!r}")


def mapping(d):
    if len(d) > 255:
        raise ValueError("too many entries")
    return bytes([len(d)]) + b"".join(str8(k) + value(v) for k, v in d.items())


class Reader:
    def __init__(self, data):
        self.data = bytes(data)
        self.pos = 0

    def take(self, n):
        if self.pos + n > len(self.data):
            raise ValueError("truncated message")
        b = self.data[self.pos:self.pos + n]
        self.pos += n
        return b

    def u8(self):
        return self.take(1)[0]

    def u32(self):
        return struct.unpack("<I", self.take(4))[0]

    def u64(self):
        return struct.unpack("<Q", self.take(8))[0]

    def i64(self):
        return struct.unpack("<q", self.take(8))[0]

    def str8(self):
        return self.take(self.u8()).decode(errors="replace")

    def value(self):
        t = self.u8()
        if t == V_NIL:
            return None
        if t in (V_FALSE, V_TRUE):
            return t == V_TRUE
        if t == V_INT:
            return self.i64()
        if t == V_NUM:
            return struct.unpack("<d", self.take(8))[0]
        if t == V_STR:
            n = struct.unpack("<H", self.take(2))[0]
            return self.take(n).decode(errors="replace")
        raise ValueError(f"bad value tag {t}")

    def mapping(self):
        return {self.str8(): self.value() for _ in range(self.u8())}

    def rest(self):
        b = self.data[self.pos:]
        self.pos = len(self.data)
        return b

    def left(self):
        return len(self.data) - self.pos
