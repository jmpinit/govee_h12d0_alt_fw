# Main board and connectors

Orient the **component side** with the green screw terminals on the left
and `H12D0_MAIN_V1.0` along the bottom. The FR3091E-C and its small coax
socket are on this face. The castellated RTL8720CF module and its own
coax socket are on the underside. See the [bench setup](../install.md)
before attaching a probe.

## Debug and programming pads

The orders below are read left to right from the **underside**, with the
green terminals on the right. Order and location come from inspection
of PCB photos. The BT groups are at the lower left and the two five-pad
rows start at the square pad. The Wi-Fi row starts at the end nearest
the module. Use the printed labels to confirm orientation on your board.

| Group | Printed order | Function and evidence |
|---|---|---|
| BT UART3, five pads | `RSTN_BT`, `3V3_BT`, `BT_RXD3`, `BT_TXD3`, `GND` | 921600 baud, 8N1. `BT_TXD3` sends to the adapter's RX. `BT_RXD3` takes adapter TX. Factory TX was decoded with a logic analyzer. Custom firmware used the pair for bidirectional serial. |
| BT SWD, five pads | `RSTN_BT`, `3V3_BT`, `BT_SWCLK`, `BT_SWDIO`, `GND` | SWD worked at 3.3 V signaling with a common ground and independently powered target. Read from the top side, `GND` is at the left and square `RSTN_BT` at the right. |
| BT boot, two pads | `3V3_BT`, `BT_BOOT` | Boot selection is inferred from the legend. Strap polarity and FR serial boot were untested. |
| Wi-Fi, six pads beside module | `A0`, `BT_TXD_2_WF`, `3V3_WIFI`, `WF_LOG_RXD`, `WF_LOG_TXD`, `GND` | `A0` high at power-on selects the Realtek ROM downloader, verified by readback and programming. **`WF_LOG_RXD` is the module's output** and **`WF_LOG_TXD` is its input**. `BT_TXD_2_WF` is labeled as the FR-to-module side of the separate data UART. |

Logic analyzer samples of `RSTN_BT`, SWCLK and SWDIO were high while stock
firmware was running. Reset assertion, polarity and timing relative to
supply voltage were untested. The 3.3 V pads served as voltage references.
Their suitability as power inputs is unknown.

See [FR pin mux](fr3091e-c.md#pin-mux) and
[Realtek programming](rtl8720cf.md#rom-download-and-flash).

## Power entry and distribution

The upper screw block reads `V2-`, `V2+`, `DET2` from top to bottom.
The lower block reads `V1-`, `V1+`, `DET1`. The underside repeats
the labels beside the solder joints and exposes pads marked `30VIN1`,
`30VIN2`, `30VSYS` and `PGND`.

The markings and repeated circuitry visible in PCB photos suggest two
nominal 30 V feeds and a system rail. The function of `DET1` and `DET2`
is unknown. Supply presence sensing is a possibility. The feed-combining
circuit and relationships among `PGND`, logic `GND`, `LED-` and the
two input negatives need continuity and electrical measurements.

Several tabbed packages are marked `Wayon WM035P06TS`. Four have
similar surrounding circuitry, consistent with switched LED feeds.
Two inductors marked `100` sit next to regulator-like circuits. Which
circuits supply `3V3_BT` and `3V3_WIFI` remains unknown.

## Light harnesses and analog pads

These are photo-based identifications. Nearby pad labels and visible
traces suggest the assignments. Confirm the actual contact order by
continuity before adapting a harness.

| Socket on component side | Nearby markings | Likely use and unresolved details |
|---|---|---|
| Three contacts above V2 | `SPI_SIDE`, `LED-`, `LED_SIDE+` | Outer ring. Left to right, likely data, return, positive. A thin trace appears to link `SPI_SIDE` to the left contact. |
| Four contacts right of centre mounting hole | `LED_FORB+`, `LED_FORA+` | Front-panel power, possibly two positive feeds and two returns. A/B order and returns are unresolved. |
| Large two-contact socket farther right | `LED_BACK+`, `LED-` | Back-ring power. Contact polarity is unresolved. |
| Small three-contact socket near upper right | `SPI_FOR`, `SPI_BACK` | Likely front and back data in one harness. The third contact and contact order are unknown. |
| Two contacts on right edge above FR | `PGA_INP`, `PGA_INN`, with `GND` farther below | Likely a differential analog input. Upper and lower traces appear to go toward INP and INN, respectively. A microphone is a possibility. |

The `SPI_*` pads are candidates for probing the three data chains.
Logic analyzer measurements establish the
[LED signal format](leds.md#wire-timing). Which PCB pad carries which
chain still needs tracing.

At the six o'clock cutout of the front disc, the photos show a two-contact
plug and a four-contact plug. The small legends appear to read `DAT_IN`
by the two-contact plug and `30V1` / `30V2` at opposite ends of the
four-contact plug. This suggests separate data and power cables. The
intervening harness was hidden.

For sound-reactive firmware, `PGA_INP` and `PGA_INN` are useful leads.
The stock boot log reports audio-manager initialization. The pad-to-ADC
route, input bias and range, and the presence of a connected microphone
remain unverified. The FR SDK trim routines include regulator and analog
calibration setup, which the RAM experiments skip.
