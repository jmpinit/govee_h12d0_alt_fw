# RTL8720CF Wi-Fi module

The underside radio module is a Realtek RTL8720CF (Ameba ZII), identified
by package marking and its ROM downloader. Its 2.4 GHz Wi-Fi stack
ran with both stock and LibreTiny firmware. A custom image joined an
isolated access point and returned UDP and TCP echoes through the FR
UART bridge. The Realtek module kept running across FR-only resets in
the netcop tests. A custom Realtek application can host network services
or exchange data with a different FR application.

## Data UART between processors

| Flow | FR3091E-C UART2 (AF1) | RTL8720CF UART0 |
|---|---|---|
| FR → Wi-Fi | PB0 TX | PA13 RX |
| Wi-Fi → FR | PB1 RX | PA14 TX |

Live FR pin mux reads and analysis of both factory firmware dumps
support this configuration. Communication in both directions worked with the
RAM bridge and with two custom images. The header includes a pad labeled
`BT_TXD_2_WF` for the FR-to-module line. The return line has no clearly
identified header pad in the photos.

Factory applications use **2,000,000 baud, 8N1**, without hardware
RTS/CTS. The custom pair uses **1,500,000 baud, 8N1**, also without
RTS/CTS. The 1.5 Mbaud setting works with the FR's 24 MHz shared UART
clock. If replacing just one image, match the baud and application
protocol of the other processor. For a different protocol, account for
bursts and buffer limits in both directions. The Realtek driver in this
repository drains its RX FIFO in the main loop as well as from the
interrupt. In the LibreTiny 1.14.0 tests, relying on the RX interrupt
alone stranded the tail of short bursts below the FIFO threshold.
[FR UART2 driver](../../firmware/uart2.c).
[Realtek UART0 driver](../../wifi_firmware/src/main.cpp).

For interoperability with the stock module, version queries and Wi-Fi
association through the factory UART protocol were bench-tested. The
observed frame is `55 01`, a little-endian 32-bit length N, one command
byte, N payload bytes, then an additive checksum modulo 256 over all
preceding bytes. For command byte `FF`, the payload begins with the
16-bit little-endian command and four metadata bytes. This framing
matched the packets logged by the stock FR application at boot and
the serializer analyzed in its firmware. The factory command set is
only partially characterized.

## ROM download and flash

The log/download UART is **Realtek UART2**, separate from the UART0
data path. Module pin assignments below come from the SDK and module
configuration. Log output and downloader traffic were verified at the
labeled board pads.

| Pad | Module signal |
|---|---|
| `WF_LOG_RXD` | UART2 TX (PA16), wire to adapter RX |
| `WF_LOG_TXD` | UART2 RX (PA15), wire to adapter TX |
| `A0` | PA00 download strap |
| `3V3_WIFI` | Module rail, used as the high reference for the strap |
| `GND` | Adapter common ground |

The tested entry method was to jumper `A0` to `3V3_WIFI` with power
off, then power up. A weak probe pull-up on `A0` was insufficient on
the bench. Constant 115200 baud and a fresh ROM boot for each command
worked for read, write, and verification. Some attempts to switch to
1.5 Mbaud left the ROM unresponsive until power-cycled. Remove the strap
with power off for normal boot. [Board pad order](board.md#debug-and-programming-pads).
[Programming commands](../install.md#wi-fi-controller-over-uart).

The bench module had **4 MiB of physical flash**. ROM reads at offset
`0x200000` returned distinct data, while `0x400000` mirrored offset
zero. The full 4 MiB backup was verified against a hash computed by the
ROM. The stock partition table placed boot data at `0x4000`, firmware
slot 1 at `0xC000`, and slot 2 at `0x1CC000`, with `0x1C0000`
reserved for each firmware slot. The LibreTiny target in this repository
uses a 2 MiB layout. Its name describes the build layout. Use the
measured capacity of your own module for a full backup, including the
upper region if present. The tested restore rewrote the first 2 MiB
while retaining the original upper half.

[Build target](../../wifi_firmware/platformio.ini).

The factory FR pin survey found use of PB0/PB1 for the data UART and
found no code configuring a Realtek reset, power enable, download strap,
or log UART. This describes the stock software. Whether the PCB provides
an unused connection to any of those signals remains open. The verified
initial programming route uses the external module header.
