# Secure session protocol

Every conversation with the lamp, over TCP port 4242 or the BLE pipe, is an
authenticated, encrypted session between a client holding an **OpenSSH Ed25519
key** and the lamp's own Ed25519 identity. The FR3091E-C runs the device side
([firmware/core/session.c](../firmware/core/session.c), using Monocypher).
The client side is [tools/h12d0ctl/secure.py](../tools/h12d0ctl/secure.py),
using `cryptography` and `hashlib.blake2b`. The Wi-Fi module only forwards
bytes.

The design is a SIGMA-I style handshake. The client and lamp exchange
ephemeral X25519 public keys and each signs the transcript with its long-term
Ed25519 key. The client signs locally with a
[dedicated lamp key](provisioning.md#dedicated-lamp-keys) and sends its
public key and signature in the encrypted handshake.

## Framing

Each message on the byte stream is a u16 little-endian length, then that
many bytes. Messages are at most 2048 bytes of plaintext plus a 16-byte tag.

## Handshake

```
M1 C->D  "H12D0" | version (1) | mode (0 normal, 1 enroll) | client ephemeral X25519 public (32)
M2 D->C  device ephemeral public (32) | AEAD(k_hs_d, n=0, ad=h0){ device Ed25519 public (32) | sig_D (64) }
M3 C->D  AEAD(k_hs_c, n=0, ad=h1){ client Ed25519 public (32) | sig_C (64) }
M4 D->C  AEAD(k_d2c, n=0){ status (1) | role (1) | mode (1) }
```

with

```
ss     = X25519(own ephemeral secret, peer ephemeral public)   rejected if all zero
h0     = BLAKE2b-256("h12d0 v1" | M1 | device ephemeral public)
h1     = BLAKE2b-256(h0 | M2)
h2     = BLAKE2b-256(h1 | M3)
KDF(h, label) = BLAKE2b-256(key = ss, message = h | label)
k_hs_d = KDF(h0, "hs d2c")      k_hs_c = KDF(h0, "hs c2d")
k_c2d  = KDF(h2, "c2d")         k_d2c  = KDF(h2, "d2c")        sas = KDF(h2, "sas")
sig_D  = Ed25519_sign(device key, "h12d0 v1 device" | h0)
sig_C  = Ed25519_sign(client key, "h12d0 v1 client" | h1)
AEAD   = ChaCha20-Poly1305 (RFC 8439), nonce = 4 zero bytes | u64 LE counter
```

- **Device identity:** the client checks `sig_D` against the device public key
  in M2, then compares that key with its pinned copy in
  `~/.config/h12d0/known_devices`. A changed key is an error, and an unknown
  one needs `--accept-new`. M2 already hides the device's identity from
  passive observers.
- **Client identity:** the device checks `sig_C`. In normal mode it then
  looks the key up among its authorized keys. In enroll mode it accepts any
  key, but only while unprovisioned ([provisioning.md](provisioning.md)).
- **M4 status:** 0 OK, 1 unknown key, 2 enrollment not allowed. The role is
  1 for admin, 2 for input. On any failure the device closes the channel.
- **Ephemeral secrets** come from the entropy pool. That's a BLAKE2b-512
  state mixing the FR's TRNG, the BLE controller's LE Rand and the Realtek's
  TRNG, plus fresh TRNG output on every draw.
- **Timeouts:** the handshake must finish within 10 s. An idle session closes
  after 15 minutes.

After the handshake each direction has its own key and a message counter
starting at 0 (the device's M4 uses d2c counter 0). Each frame is encrypted
with the next counter as its nonce. A frame that fails authentication, or
arrives out of order, replayed or modified, closes the session. Counters
never wrap in practice (2⁶⁴).

Mirroring the Monocypher side: `crypto_aead_write` ratchets its context after
each message, so the device creates a fresh `crypto_aead_init_ietf` context per
message. That gives plain RFC 8439 output, which Python's `ChaCha20Poly1305`
can open.

## Requests

Inside a session the client sends requests and the device answers each one in
order:

```
request   op (1) | body
response  op | 0x80 (1) | status (1) | body
event     0x7F (1) | kind (1) | ...        (unsolicited: provisioning progress)
```

Status: 0 OK, 1 bad request, 2 forbidden, 3 not found, 4 busy, 5 failed.
Error responses carry a value with a message.

Values use one tag byte. The tags are 00 nil, 01 false, 02 true, 03 int64,
04 float64 and 05 string (u16 length). A *map* is a u8 count followed by
(str8 name, value) pairs. str8 is a u8 length followed by the bytes. The
reference encoder is [tools/h12d0ctl/wire.py](../tools/h12d0ctl/wire.py), and
the device side is [firmware/core/codec.h](../firmware/core/codec.h).

| Op | Name | Body → reply | Role |
|---|---|---|---|
| 00 | PING | | any |
| 01 | STATUS | → map (name, fw, time, Wi-Fi, program, memory, faults, role, ...) | any |
| 02 | TIME_SET | i64 UTC ms | admin |
| 10 | PROG_BEGIN | u32 size, str8 name | admin |
| 11 | PROG_CHUNK | u32 offset, bytes (in order) | admin |
| 12 | PROG_COMMIT | → error text if the syntax check fails | admin |
| 13 | PROG_GET | u32 offset → name, chunk | admin |
| 14 | PROG_BUILTIN | back to the built-in sunrise | admin |
| 15 | PROG_RESTART | | admin |
| 20 | SCHEMA | → params and inputs specs | any |
| 21 / 22 | PARAMS_GET / SET | map | admin |
| 23 | INPUTS_GET | → map | any |
| 30 | PUSH | map of mailbox values | any |
| 40 | LOGS | u32 since → entries | admin |
| 50 / 51 / 52 | KEYS_LIST / ADD / REMOVE | role, key, str8 comment | admin |
| 60 / 61 | SETTINGS_GET / SET | map: name, lat, lon, tz, max_level, ble_always | admin |
| 62 | WIFI_SET | str8 ssid, str8 psk (reverts after 60 s if the join fails) | admin |
| 63 | WIFI_RETRY | rejoin the saved network using its existing credentials | admin |
| 70 / 71 | PREVIEW / PREVIEW_STOP | i64 start UTC ms, f64 speed, u32 seconds | admin |
| 7A / 7B / 7C | PROV_INFO / PROV_KEY / PROV_APPLY | enroll sessions only | enroll |

"any" means admin or input. An enroll session can use only PING and the PROV
ops. The last admin key can't be removed or demoted.

## Tests

`tools/test_lamp_sim.py` runs the simulator with the Python client. It checks
enrollment, an unknown key, a wrong role, a pinned identity that changed, a
tampered frame, a replayed frame and a garbage handshake. The same client has
run against the hardware over BLE.
