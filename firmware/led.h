#ifndef H12D0_LED_H
#define H12D0_LED_H

#include <stdint.h>

/*
 * The three LED chains, in SPI lane order (docs/led-demo.md).
 * Each zone has five 16-bit channels: red, green, blue, cool white, warm white
 * (docs/led-map.md). Zone positions are in hardware/layout.json.
 */
enum led_chain {
    LED_FRONT_PANEL,
    LED_OUTER_RING,
    LED_BACK_RING,
    LED_CHAIN_COUNT,
};

#define LED_ZONES_MAX 28
#define LED_CHANNELS 5

/* Configure SPIMX8_1 and PD2-PD4. Leaves LED power off. */
void led_init(void);

/* Drive the factory's LED power pins (PB3, PB6-PB9) high. */
void led_power_on(void);

unsigned led_zone_count(enum led_chain chain);
const char *led_chain_name(enum led_chain chain);

void led_set_zone(enum led_chain chain, unsigned zone, const uint16_t ch[LED_CHANNELS]);
void led_set_zone_level(enum led_chain chain, unsigned zone, uint16_t level);
void led_set_chain_level(enum led_chain chain, uint16_t level);
void led_clear(void);

/* Encode and transmit one frame on all three chains (about 2.9 ms). */
void led_show(void);

extern volatile uint32_t led_frames;
extern volatile uint32_t led_underruns;

#endif
