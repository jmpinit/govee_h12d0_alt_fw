#ifndef H12D0_UART2_H
#define H12D0_UART2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* UART2 to the Wi-Fi module (docs/lamp-firmware.md), interrupt-driven receive. */
void uart2_init(uint32_t baud);
bool uart2_read(uint8_t *byte);
void uart2_write(const void *data, size_t len);

extern volatile uint32_t uart2_rx_overruns;
extern volatile uint32_t uart2_rx_bytes;
extern volatile uint32_t uart2_tx_bytes;

#endif
