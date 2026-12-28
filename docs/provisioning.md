# Provisioning

A new or factory-reset lamp has no configuration. It generates a fresh
identity key, advertises over BLE as **`H12D0-setup`**, and pulses dim blue.
Setup happens from a computer with Bluetooth.

## Dedicated lamp keys

Generate a new Ed25519 key for lamp administration. Use it only for H12D0
lamps. Keep the private file on the computer that runs the CLI and use its
`.pub` file when granting access. By default the CLI reads the private key
from `~/.config/h12d0/lamp_admin_ed25519`. If you set `H12D0_CONFIG`, use that
directory for the same filename. Keep the private file owned by the user
running the CLI with permissions `0600`. Choose a passphrase when generating
the key. Loading a passphrase-protected key requires the Python `bcrypt` package.
Keep the matching `.pub` file next to the private key and use the label shown
below. The tool checks the label and that the two files match. Generate a new
key for the lamp, even if you already have an Ed25519 login key.

```sh
install -d -m 700 ~/.config/h12d0
ssh-keygen -t ed25519 -C h12d0-admin -f ~/.config/h12d0/lamp_admin_ed25519
tools/h12d0 provision
```

The client uses the private key locally to sign the handshake. The lamp
receives the public key and signature and stores the public key with its role
when you enroll it. Give unattended clients such as the [Home App](home-app.md)
their own lamp keys with the `input` role. When generating additional
lamp keys for enrollment, use the label `h12d0-admin` or `h12d0-input`.

## First-time setup

1. The tool loads the dedicated admin key, scans for `H12D0-setup` and connects.
2. It runs the [secure handshake](secure-protocol.md) in *enroll* mode. The
   lamp accepts an unknown client key only in this mode and only while
   unprovisioned. The ephemeral X25519 exchange already hides everything that
   follows from anyone listening.
3. **Check the colours.** Both ends derive a short authentication string from
   the handshake transcript. The lamp shows it as five colours on the outer
   ring, clockwise from the top. The tool prints the same five as colour
   swatches and names. If they match, nobody is relaying the connection: an
   active man in the middle would have a different transcript with each side,
   and would pass with a probability of 1 in 6⁵ (7776). Answer `y` only if
   they match.
4. The tool asks for:
   - the lamp's name, which becomes the BLE name and `NAME.local`;
   - the Wi-Fi network and password (blank SSID means Bluetooth only);
   - the location as `lat,lon`;
   - the time zone, which defaults to this computer's zone converted to a
     POSIX TZ string from the footer of `/usr/share/zoneinfo/<zone>`.
   It sends these encrypted, with the current time and any extra keys given
   as `--key FILE.pub[:admin|input]`. The CLI key is always enrolled as admin.
5. The lamp joins the network and reports progress: *joining*, *connected*
   (with its address), then *done*. Only then does it store the
   configuration, stop advertising and start answering on `NAME.local:4242`.
   If the join fails within 40 s it reports the reason and stays in setup
   mode, with nothing stored, so you can try again.
6. The tool pins the lamp's identity key in `~/.config/h12d0/known_devices`.

Then, from any machine with an enrolled key:

```sh
tools/h12d0 status                          # first known lamp, as NAME.local
tools/h12d0 --host 192.168.1.40 status
tools/h12d0 --ble NAME status               # over Bluetooth
```

Non-interactive form, for scripts and tests (this skips the colour check, so
use it only where you trust the radio environment):

```sh
H12D0_PSK=secret tools/h12d0 provision --yes --name bedroom --ssid HomeNet \
    --lat 42.36 --lon -71.06 --key ~/.config/h12d0/homeapp_ed25519.pub:input
```

## After setup

- **Keys:** `h12d0 keys add FILE.pub --role input`, `h12d0 keys rm FILE.pub`
  (or by `SHA256:` fingerprint). The last admin key can't be removed.
- **Wi-Fi:** `h12d0 wifi NEWSSID` moves the lamp to another network. If the
  new network doesn't connect within 60 s, the lamp goes back to the old one
  and keeps the old settings.
- **Recovery:** `h12d0 --ble NAME wifi-retry` rejoins the saved network
  without re-entering its password. `h12d0 --ble NAME logs` shows the Wi-Fi
  processor version, association result and DHCP progress.
- **Settings:** `h12d0 settings name=... lat=... lon=... tz=... max_level=...
  ble_always=true`. The lamp advertises under its name while Wi-Fi is
  unavailable (including startup and failed joins), even if `ble_always`
  is false. Once Wi-Fi connects, BLE advertising stops after three seconds
  unless `ble_always` is set.

## Factory reset

The H12D0 has no button. **Power-cycle it five times in a row, each time
cutting power within 3 seconds of power-on.** On the fifth boot the lamp erases
its configuration, keys, program and params, and comes up in setup mode.
Boots that last 3 s or more reset the count. See
[lamp-firmware.md](lamp-firmware.md#storage) for how boots are counted without
wearing the flash.

## Recovery with physical access

Physical access bypasses all of this. Anyone who can open the lamp can read or
erase the FR's flash over SWD ([the installation guide](install.md#recovery)).
Erasing `0x081A5000`–`0x081A6FFF` (the two config sectors) also
returns it to setup mode.
