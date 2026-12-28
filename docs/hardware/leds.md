# LED chains

The fixture has 60 addressable zones across three independent, parallel
serial chains. Every zone has red, green, blue, cool white, and warm white
outputs. The chain order was verified by lighting each chain on its own.
Single-colour camera tests established the order of the five outputs.

| Quad SPI lane | Section | Zones |
|---|---|---:|
| IO0 | Front disc | 28 |
| IO1 | Outer front rim | 20 |
| IO2 | Back rim, projecting a halo onto the mounting surface | 12 |

The lane-to-chain order also matches a factory DMA buffer read over SWD.
Front-panel photos show 28 repeated eight-pin packages and about
423 lenses, consistent with one driver per zone. The outer ring has
about 300 emitter packages, or 15 per zone if evenly assigned. The rear
emitter count and driver IC markings remain unknown.

The [zone map](../led-map.md) and [layout data](../../hardware/layout.json)
give the physical order and angles. The front disc was photographed
outside the housing, so its orientation relative to the assembled rings
needs measurement. Some back-ring positions were interpolated from the
visible zones. For an effect that spans sections, light zone zero on each
section of the assembled fixture and check their alignment.

## Wire timing

Each chain takes an idle-low, single-wire return-to-zero stream, MSB
first. Each bit begins with a rising edge. The times below are from
logic analyzer measurements at 20 MS/s.

| Bit | Measured high | Measured low within frame | Nominal high / low |
|---|---|---|---|
| 0 | 0.25–0.35 µs | 0.90–1.00 µs | 0.3125 / 0.9375 µs |
| 1 | 0.90–0.95 µs | 0.30–0.35 µs | 0.9375 / 0.3125 µs |

Nominal bit period is 1.25 µs (800 kbit/s). Each 2,328-bit burst
took about 2.91 ms, followed by about 18.10 ms idle low. Starts were
about 21.01 ms apart (~47.6 Hz) and aligned across all three lines to
within one 50 ns sample. The capture was a single steady scene repeated
three times. Minimum latch time, jitter tolerance, LED data-line
voltage, and startup requirements remain unmeasured.

## Frame format

For every chain the factory sends 291 bytes, comprising an 11-byte header
and 28 ten-byte records. Records past the end of the outer and back rings
are zero-filled (8 and 16 records, respectively). The observed frame
ends immediately after the last record. Acceptance of shorter frames
has yet to be tested.

| Chain | Header bytes in hex |
|---|---|
| Front | `80 00 00 1C 09 09 09 09 09 83 20` |
| Outer | `80 00 00 14 03 03 03 03 03 63 20` |
| Back | `80 00 00 0C 02 02 02 02 02 63 20` |

Offsets 2–3 appear to encode the zone count as a big-endian integer,
supported by the count of populated records and the physical mapping.
Offsets 4–8 are probably per-channel gain or current settings. Their
effects are uncharacterized. The meanings of offsets 0, 1, 9 and 10 are
unknown. The factory boot log also reports `ic seg = 23` with unknown
meaning. Keep the full observed headers for a baseline transmitter.

In each zone record, send five unsigned 16-bit values in big-endian
order (R, G, B, cool white, warm white). Decoding the measured waveform
gave channel sums of roughly
0.88 × 65535 for the front, 0.75 × 65535 for the outer ring, and
0.60 × 65535 for the back ring, varying by at most two counts within
each chain. This suggests a per-zone intensity budget in that scene.
It gives no current rating or thermal limit. Gain-to-current behavior,
maximum combined output, and the driver part number need measurement
before using higher drive levels or changing the headers.

## Transmitter options

The verified FR implementation uses `SPIMX8_1` at `0x501C0000` in quad
transmit-only mode 3. Its input is the 192 MHz SPLL, with `BAUDR = 30`
for a 6.4 MHz SPI clock. PD2–PD4 use AF7. The stock mux has no external
SPI clock or chip-select pin for this output. Exact PD2/PD3/PD4-to-IO0/1/2
routing needs probing for an individual GPIO implementation.

Each LED bit takes eight quad ticks. Pack the three section bits into a
nibble mask `m` (front bit 0, outer bit 1, back bit 2). Set
`D = (m << 4) | m` and shift `FF D D 00` in that order, high nibble
first. This creates two high ticks, four ticks carrying the mask, and two
low ticks on each lane. IO3 is unused. A logic zero thus has two high
ticks and a one has six.

- **DMA.** Live register reads show the factory firmware uses DMAC0 channel 0 to feed
  SPI `DR` at `0x501C0060`, with `CTRL0 = 0x004701C0` and
  `CTRL2 = 0x00000002` on the SPI. The DMA source buffer read over
  SWD contained 9,312 bytes (four per LED bit) and matched the three
  streams decoded from logic analyzer measurements byte for byte.
- **Polled FIFO.** The custom transmitter uses 32-bit SPI words
  (`CTRL0 = 0x005F01C0`) to send one LED bit per write. The
  64-entry FIFO starts shifting when data is written. The tested
  transmitter sets `SER = 1` once at initialization. At 192 MHz the
  average budget is 240 core cycles per write. The test streamed at
  50 Hz with no observed underruns. If concurrent work can delay
  service, check the wire for stretched bits or use DMA.
  [Working transmitter](../../firmware/led.c).
- **Independent transmitter.** A single 3.2 MHz SPI output could encode
  the nominal waveform with `1000` for 0 and `1110` for 1. A timer/DMA
  output is another option. Both are derived from measured pulse
  widths and would need validation on the fixture.

## Power and enable pins

The stock mux/register snapshot shows PB3, PB6–PB9 and PD11 driven high.
The table describes observed light output while changing one pin at a
time and sending data to all chains. These were single camera
observations. They establish functional effects under the tested
conditions. Rail voltages and the switching circuits were unmeasured.

| Pin | Evidence and effect |
|---|---|
| PB3 | Factory boot log names it `led power`. Its separate effect was untested. |
| PB6 | Driving it low darkened both housing rings. |
| PB7, PB8 | Driving either low darkened a different part of the front panel. They may control the feeds labeled `LED_FORA+` and `LED_FORB+`. The assignment is unknown. |
| PB9 | Driving it low darkened the outer ring and left the back ring lit. |
| PD11 | Back ring stayed dark with PD11 low and lit with PD11 high. Whether this switches power or enables data remains unknown. |

A working bench sequence configured SPI, sent a frame of zero
intensities with the normal headers, enabled these outputs, waited 10 ms,
then sent another zero-intensity frame before animating. This is a
tested starting point. Timing margins and the effect of changing enable
order remain uncharacterized. For independent ring control, sending
zero intensities is verified. Independent electrical switching needs
further characterization, especially with the shared PB6 behavior.
