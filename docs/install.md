# Building and installing on an H12D0

The light connects to mains power. Turn power off at the breaker before
removing or opening it. Follow the fixture manual for disconnection and
reinstallation. Flashing requires access to the low-voltage controller
board. Use an isolated bench setup with the mains wiring disconnected and
verify the target voltage before connecting a probe. The original bench
setup used independent target power and a common ground with the probe. Use the
board's 3.3 V pads as voltage references. Their suitability as bench power
inputs was not established.

## Build both images

Install GNU Make, Git, Python 3, and the Arm GNU toolchain with newlib.
The FR build was developed with Arm GNU Toolchain 13.3.Rel1. From the repo root:

```sh
make setup
make setup-sdk
make
make ram
```

`make setup` fetches and verifies Lua and Monocypher. `make setup-sdk`
fetches the pinned FR30xx SDK from the [source mirror](https://gitee.com/qinyunti/fr3068-e-c-micropython).
For an existing SDK, skip that step and set `SDK_DIR=/path/to/fr30xxc_sdk__202411`
when building. This also works when the mirror is unreachable. Keep the
SDK's notices. The FR outputs are
`build/lamp/lamp.bin`, `build/lamp/lamp_slot_a_header.bin`, and
`build/lamp-ram/lamp.elf`. The RAM build is optional and defaults to
temporary storage writes.

Install [PlatformIO Core](https://docs.platformio.org/en/latest/core/installation/index.html)
and run:

```sh
pio run -d wifi_firmware
```

Use `wifi_firmware/.pio/build/rtl8720cf/image_flash_is.0x000000.bin` for
initial netcop installation. The build uses LibreTiny 1.14.0 and the
`generic-rtl8720cf-2mb-896k` target.

## Main controller over SWD

Locate the five-pad SWD group labeled `RSTN_BT`, `3V3_BT`,
`BT_SWCLK`, `BT_SWDIO`, and `GND`.

| PCB pad | Probe connection |
| --- | --- |
| `BT_SWCLK` / `BT_SWDCLK` | SWCLK |
| `BT_SWDIO` | SWDIO |
| GND | Common ground |

Use 3.3 V signaling. The verified setup used a Glasgow SWD probe and
the SDK's CMSIS flash algorithm at `components/tools/keil/FR30xx.FLM`.
[J-Link supports CMSIS flash algorithms](https://kb.segger.com/DSK)
and the SDK includes a generic `JLinkDevices.xml`. J-Link has yet to
be validated on this lamp. Configure the programmer for the H12D0's
observed 2 MiB at `0x08000000`–`0x081FFFFF` and 4 KiB sectors.
Confirm read access and sector operations before installing. The verified
programmer halted at reset, handled the surviving PMU watchdog, and reset
the controller after programming.

1. Read the entire 2 MiB flash twice and compare the backups. Store a
   matching copy privately. Confirm the factory second-stage loader and
   slot B are present. Use sector erases only.
2. When updating an active alternative firmware, erase the slot A header
   sector at `0x08005000` before changing the payload.
3. Program `lamp.bin` at `0x08006000`. Read it back and compare every byte.
4. Program `lamp_slot_a_header.bin` at `0x08005000` after payload
   verification. Verify the header, reset, and confirm the application
   boots from slot A. Keep the factory loader, slot B, and lamp storage intact.

## Wi-Fi controller over UART

| PCB pad | Connection |
| --- | --- |
| `WF_LOG_RXD` | Adapter RX, module log output |
| `WF_LOG_TXD` | Adapter TX, module download input |
| `GND` | Common ground |
| `A0` | Temporary jumper to `3V3_WIFI` for download mode |

Use a 3.3 V USB-UART adapter. [LibreTiny's RTL8720CF guide](https://docs.libretiny.eu/docs/platform/realtek-ambz2/)
describes direct UART flashing with [ltchiptool](https://github.com/libretiny-eu/ltchiptool).
Development used Glasgow as the UART adapter. The fixture pad labels in the
table are from the H12D0 board.

With target power off, install the jumper and power up. Read and verify a
private backup of at least the first 2 MiB before writing. Use a fresh ROM
boot for each command. Both commands use the constant 115200 baud rate
that worked on the development light.

```sh
mkdir -p backups
ltchiptool flash read -d /dev/ttyUSB0 -B 115200 -b 115200 \
  -s 0 -l 0x200000 RTL8720C backups/netcop-stock.bin
```

Retain any additional flash reported by your unit in the backup and leave
it untouched. Reset back into download mode, then write the replacement:

```sh
ltchiptool flash write -d /dev/ttyUSB0 -B 115200 -b 115200 \
  wifi_firmware/.pio/build/rtl8720cf/image_flash_is.0x000000.bin
```

Replace `/dev/ttyUSB0` with the adapter port. Switch target power off,
remove the jumper, and power up to boot netcop. Continue with
[BLE provisioning](provisioning.md).

## Recovery

- **Main controller.** With an intact stock loader and factory slot B,
  erasing the slot A header sector at `0x08005000` and resetting selects
  slot B. Keep the full per-device backup for recovery if required.
- **Wi-Fi controller.** Re-enter download mode and write your verified
  backup of the first 2 MiB at offset zero. With `ltchiptool flash write`,
  specify the raw family `RTL8720C` with `-f RTL8720C` and offset with
  `-s 0`. Use one command per ROM boot and remove the jumper before
  restarting. Returning to the complete factory setup requires restoring
  both controllers.
