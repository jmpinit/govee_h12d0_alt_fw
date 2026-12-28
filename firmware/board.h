#ifndef H12D0_BOARD_H
#define H12D0_BOARD_H

#include <stdbool.h>
#include <stdint.h>

/* SPLL output and core clock after board_init(), as in the factory firmware. */
#define BOARD_SPLL_HZ 192000000u

/* UART3 log on PB4 (TX) / PB5 (RX), the BT_TXD3 / BT_RXD3 header. */
#define BOARD_UART_BAUD 921600u

/*
 * Power management, 192 MHz SPLL clocking and the UART3 log, configured the
 * way the factory firmware leaves them (docs/factory-register-snapshot.md).
 * Returns false if the UART couldn't be configured.
 */
bool board_init(void);

/* Core clock measured with the DWT cycle counter during board_init(). */
extern volatile uint32_t board_core_hz_measured;

/* Value of the free-running 1 MHz counter used by system_delay_us(). */
uint32_t board_micros(void);

#endif
