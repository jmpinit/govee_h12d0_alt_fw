# Govee H12D0 hardware reference

The H12D0 Sky Ceiling Light has two programmable chips. The FREQCHIP
FR3091E-C runs the lamp application, drives three LED chains, and hosts
an in-package Bluetooth controller over HCI. The separate Realtek
RTL8720CF module handles Wi-Fi and communicates with the FR over a PCB
UART link. Each chip has its own flash and programming interface.

- [Main board and connectors](board.md) for locating programming pads,
  identifying light harnesses, and investigating inputs or power rails.
- [FR3091E-C](fr3091e-c.md) for pin mux, clocks, RAM experiments, boot slots,
  and Bluetooth controller bring-up.
- [LED chains](leds.md) for building a transmitter, experimenting with
  independent outputs, or mapping effects onto the fixture.
- [RTL8720CF](rtl8720cf.md) for repurposing the Wi-Fi processor or using the
  board's interprocessor UART.

For the images built by this repository, see the [installation guide](../install.md).

## Scope and evidence

Bench results are from one `H12D0_MAIN_V1.0` board dated `2026/04/24`
with a front panel marked `H12D0_FORLED_V0.4`, dated `2026/02/03`.
Factory software observations refer to FR application `1.00.13` in slot B
and Realtek application `1.02.04` unless specified.

- **Measured or hardware-tested** describes a trace, readback, or observed
  behavior on the bench. A digital trace establishes timing and logic
  states. Voltage, current, and tolerances need separate measurements.
- **Register snapshot or factory code** describes the configuration or
  behavior of the observed image. A mux setting alone leaves package-to-pad
  routing and the external circuit to be verified.
- **Photo or inference** describes visible markings, apparent routing, or
  an interpretation supported by the available evidence. Check these
  details on your unit before relying on them.
