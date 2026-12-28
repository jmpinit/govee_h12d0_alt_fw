#ifndef H12D0_BTCTL_H
#define H12D0_BTCTL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The FR3091E-C's Bluetooth controller is a separate core inside the
 * package, reached over UART0 on PA0-PA3 (TX, RX, CTS, RTS) and reset by
 * PMU pin 1. btctl_boot() resets it, uploads the controller firmware from
 * the vendor SDK through its ROM bootloader, and then opens UART0 as a
 * standard HCI (H4) transport with hardware flow control.
 * See docs/lamp-firmware.md.
 */

#define BTCTL_HCI_BAUD 1500000u

/*
 * ble_addr: the controller's LE address, least significant byte first.
 * Returns false and leaves a reason in btctl_error on failure.
 */
bool btctl_boot(const uint8_t ble_addr[6]);

/* Bytes arriving from the controller, buffered by interrupt. */
bool btctl_read(uint8_t *byte);
void btctl_write(const void *data, size_t len);

extern const char *btctl_error;
extern uint8_t btctl_rom_id;            /* 0x75: rev B ROM, 0x79: rev C ROM */
extern volatile uint32_t btctl_rx_overruns;
extern volatile uint32_t btctl_rx_bytes;

#endif
