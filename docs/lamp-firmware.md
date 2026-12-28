# Lamp firmware

Custom firmware that turns the H12D0 into a programmable, time-driven lamp:

- **Lighting programs:** sandboxed Lua 5.4 programs, stored on the lamp,
  driven by the clock (SNTP) and by small *mailbox* values that other machines
  push over the network.
- **Default program:** an artificial sunrise in step with the real sun at the
  lamp's location ([below](#the-sunrise-program)).
- **Setup:** over Bluetooth LE with encrypted credentials. The same step
  enrolls dedicated Ed25519 public keys, which are then the only identities that can
  do anything ([provisioning.md](provisioning.md),
  [secure-protocol.md](secure-protocol.md)).

Related docs: [lua-api.md](lua-api.md) is the program API, and
[lua-programs.md](lua-programs.md) covers the `lua/` source tree, its build
and its tests. [home-app.md](home-app.md) is the home web app and its `home`
program (the sunrise with a manual override). The command-line tool and
Python library are in `tools/h12d0ctl` (`tools/h12d0 --help`).

## Architecture

```
 laptop / server                RTL8720CF "netcop"                   FR3091E-C "lamp"
 tools/h12d0 (lamp key) ──TCP──▶ Wi-Fi, SNTP, mDNS, TCP :4242 ──UART──▶ sessions + crypto, storage,
                                bytes <-> channels 1..4      1.5 Mbaud  Lua VM, light engine, LEDs
 tools/h12d0 provision ─────────────────── BLE (NUS pipe) ───────────▶ channel 0
```

- **The FR3091E-C holds every secret and does all the crypto.** Sessions run
  end to end between the client and the FR. The Realtek is an untrusted pipe:
  it sees the Wi-Fi password, because it has to join the network, but it can't
  read or forge commands. It stores nothing and gets the credentials from the
  FR after every start, so its firmware rarely needs reflashing, which needs
  the A0 strap.
- **The FR runs a bare-metal superloop** (`firmware/lamp.c`). A native light
  engine renders 60 zones × 5 channels at 50 Hz, with per-zone fades and a
  master level. Lua runs only on events: timers, mailbox deliveries, parameter
  changes, clock changes, and optional animation frames.
- **The core is portable C** (`firmware/core/`). The same code builds into the
  FR firmware and into a host simulator (`make host`, `build/host/lamp-sim`)
  that the integration tests drive.

| Piece | Files |
|---|---|
| Platform layer (FR) | `firmware/lamp.c`, `uart2.c`, `fmt.c`, `ble.c`, `led.c`, `board.c`, `btctl.c` |
| Core | `firmware/core/`: `lamp_core.c` (requests, roles, provisioning, Wi-Fi policy), `session.c`, `vm.c`, `engine.c`, `store.c`, `config.c`, `sun.c`, `util.c` (entropy, log, clock), `codec.h`, `proto.h`, `netlink_proto.h`, `packet.c` |
| Programs | `firmware/programs/prelude.lua` (helpers), `sunrise.lua` (default); embedded at build time |
| Realtek | `wifi_firmware/src/main.cpp` (netcop) |
| Host | `firmware/host/sim.c`, `tools/h12d0ctl/`, `tools/test_*.py` |
| Third party | Lua 5.4.7 and Monocypher 4.0.2, fetched and hash-checked by `scripts/fetch_deps.sh` into `.deps/` |

## Building and installation

See the [installation guide](install.md) for the two builds, wiring, flash
procedure, and recovery. The RAM build uses a shadow for writes by default
and loses changes on reset. The flash build stores configuration and
programs across power cycles.

## Storage

The region is `0x081A5000`–`0x081D6FFF` (200 KiB). It sits past the end of the
factory image's slot B and before the factory data at `0x081D7000`, and it is
blank in the factory image used for development.

| Sectors (4 KiB) | Contents |
|---|---|
| 0–1 | Config, A/B: identity seed, name, Wi-Fi, keys and roles, location, TZ, max level, BLE policy |
| 2 | Boot log (factory-reset detection) |
| 3–4 | Program params, A/B |
| 5–20, 21–36 | Program, A/B (name and Lua source, up to 64 KiB) |

Each record has a 16-byte header (magic, sequence number, length, CRC-32). A
write goes to the slot without the newest valid record: body first, header
last, then a read-back to verify. An interrupted write leaves the previous
record in force.

**Boot log:** each boot appends `BOOT_BEGIN`, and 3 s later `BOOT_STABLE`.
Appends only clear bits, so there's no erase until the sector fills. Five
unstable boots in a row, each losing power within 3 s, erase config, params
and program: the factory reset ([provisioning.md](provisioning.md#factory-reset)).

Erasing a sector takes about 50 ms with interrupts off, which is longer than
the UART2 FIFO lasts. The lamp writes flash only when a program is committed,
params are saved (2 s after a change), or settings change. TCP data arriving
during an erase can be lost, and that session then fails its next AEAD check
and closes.

## The Wi-Fi link (netlink)

UART2 on the FR (PB0 TX, PB1 RX), UART0 on the Realtek (PA14 TX, PA13 RX),
1.5 Mbaud 8N1. That's an exact divisor of the FR's 24 MHz UART clock. Frames
use the A5 5A packet framing defined in `packet.c`.
[netlink_proto.h](../firmware/core/netlink_proto.h) defines the messages:

- **HELLO** in both directions at start, so either side notices the other
  restarting. The Realtek then drops every connection and leaves the network.
  The FR forgets its TCP channels and sends the join request and mDNS name
  again.
- **WIFI_JOIN / WIFI_STATUS**, **MDNS_NAME**, **TIME** (SNTP, on sync,
  every 10 minutes, and as soon as possible after the FR's HELLO, since
  the FR loses its clock when it restarts), **RAND** (Realtek TRNG, mixed into the FR's entropy
  pool), **LOG** (Realtek log lines on the FR's console).
- **CH_OPEN / CH_DATA / CH_CLOSE** carry TCP connections on port 4242 as
  channels 1–4.

netcop reports the network as up only once DHCP has given it an address.
Right after a reconnect LibreTiny reports `WL_CONNECTED` with 0.0.0.0, and
mDNS started at that moment announced 0.0.0.0. mDNS starts once per Realtek
boot and stays up across rejoins; lwIP re-announces it on link-up and
address changes, and a name change renames it in place.

## Security model

Covered:

- **Sniffing over the air or on the network.** Everything after the first
  handshake message is encrypted with ephemeral keys, Wi-Fi credentials
  included.
- **Active attackers.** Every session authenticates both ends:
  - the client's Ed25519 key must be enrolled;
  - the client pins the lamp's identity key, like `known_hosts`;
  - enrollment is protected by a short authentication string shown on the LEDs.
- **Replay and tampering.** Messages are AEAD frames with counter nonces; any
  failure closes the session.
- **Untrusted programs.** Lua programs are sandboxed: no I/O, no `load`, no
  bytecode, and memory and CPU caps ([lua-api.md](lua-api.md#sandbox)).
- **Limited keys.** An `input`-role key can only push mailbox values and read
  status.

Not covered:

- **Physical access.** Flash, the identity key and the Wi-Fi password can be
  read over SWD or from the Realtek's flash. Five quick power cycles erase
  the configuration.
- **SNTP is unauthenticated.** A step of more than an hour is held until a
  second sample confirms it. An attacker on the network can still shift the
  clock within that bound, which would move the sunrise.
- **Denial of service.** For example, holding all four TCP channels open.
  Idle and handshake timeouts limit this.

## The sunrise program

[firmware/programs/sunrise.lua](../firmware/programs/sunrise.lua) follows the
sun's elevation at the configured location, so the time zone doesn't matter to
it:

| Elevation | Light |
|---|---|
| below `start_elevation` (−12°) | Off |
| rising | Deep red on the back ring, then up the outer ring from the bottom, then out from the centre of the front panel. Colour temperature 1200 → 3000 K, brightness 1% → 100% (quadratic) |
| `full_elevation` (+6°) | Full warm white at `peak` |
| `off_after_min` (60) after sunrise | Fades off over `fade_off_min` (10) |

It updates every 10 s with 10 s fades. The individual zone updates are queued
in batches of 12 to stay within the Lua callback budget on the flash build.
Sunrise and sunset are calculated once per solar day, and their midpoint is
used as an approximation of solar noon for the morning cutoff.
The `level` mailbox is a 0–1 dimmer, and `snooze=true` keeps the scheduled
sunrise dark for the rest of the morning. For a demo, `force_on=true` fades
all zones to 3000 K warm white even without a valid clock or location. It
respects `peak`, `level` and the lamp's output cap. Clearing `force_on`
returns to the current sunrise schedule, including an active snooze. Like
the other mailboxes, it resets to its default (`false`) on program restart
or power cycle.

The `outer_peak` parameter scales just the outer ring. The ring blinked
slowly at full warm-white drive during the demo, and held steady at 0.6
while the front panel and back ring used the full programmed level. Its
default is therefore 0.6.

```sh
tools/h12d0 --host lamp.local load firmware/programs/sunrise.lua
tools/h12d0 --host lamp.local push force_on=true
tools/h12d0 --host lamp.local push force_on=false
```

`h12d0 preview` replays the next sunrise on a fast virtual clock (120× by
default).

Development builds cap the output with the `max_level` setting, which defaults
to 0.02.
The custom engine scales the whole frame if the sum of channel drives exceeds
an average of 2 channels at full per zone. This budget is an estimate made
during custom firmware development. The original LED data capture
showed different per-zone intensity sums for each chain in one scene. The
relationship between channel drives, measured current and the supplies'
maximum ratings remains uncharacterized.
