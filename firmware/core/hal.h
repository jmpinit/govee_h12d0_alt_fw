#ifndef LAMP_HAL_H
#define LAMP_HAL_H

/*
 * What the portable lamp core (firmware/core/) needs from the platform.
 * Implemented by firmware/lamp.c on the FR3091E-C and by firmware/host/sim.c
 * for the host simulator.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Monotonic microseconds since boot. Never wraps in practice. */
uint64_t hal_micros(void);

/* Raw hardware randomness (TRNG). Mixed into the entropy pool, never used directly. */
void hal_random(uint8_t *buf, size_t n);

/*
 * The storage region. Offsets are relative to its start. Erase works on
 * whole HAL_FLASH_SECTOR sectors; writes can only clear bits.
 */
#define HAL_FLASH_SECTOR 4096u
uint32_t hal_flash_size(void);
bool hal_flash_read(uint32_t off, void *buf, size_t n);
bool hal_flash_erase(uint32_t off);
bool hal_flash_write(uint32_t off, const void *buf, size_t n);

/* LEDs: one 5-channel zone by global id (zones.h), then latch a frame. */
void hal_led_set(unsigned zone, const uint16_t ch[5]);
void hal_led_show(void);

/*
 * Byte-stream channels to clients. Channel 0 is Bluetooth LE; 1..LAMP_TCP_CHANNELS
 * are TCP connections through the Wi-Fi module.
 */
void hal_chan_send(int chan, const void *data, size_t len);
void hal_chan_close(int chan);

/* Ask the Wi-Fi module to join (ssid "" = leave). Results come back via lamp_wifi_status(). */
void hal_wifi_join(const char *ssid, const char *psk);
void hal_wifi_set_name(const char *name);

/* Advertise over BLE under `name`, or stop (name == NULL). Drops any connection when stopping. */
void hal_ble_advertise(const char *name);

/* A line for the debug console (UART3 / stderr). */
void hal_console(const char *line);

#endif
