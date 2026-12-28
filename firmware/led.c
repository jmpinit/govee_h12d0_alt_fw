/*
 * LED chain transmitter. Waveform and pinout follow the factory firmware
 * (docs/factory-register-snapshot.md, docs/led-demo.md):
 *
 *  - SPIMX8_1 in quad transmit-only mode, SPI mode 3, 192 MHz / 30 = 6.4 MHz,
 *    data lanes on PD2/PD3/PD4 (AF7). Each quad clock shifts one bit onto
 *    each lane, so one LED bit (1.25 us) is 8 clocks = 32 bits of FIFO data.
 *  - Lane 0 = front panel, lane 1 = outer ring, lane 2 = back ring.
 *  - Every LED bit is the 4 bytes FF DD DD 00: two clocks high on every lane,
 *    four clocks carrying the bit, two clocks low. That's a 0.3125 us high
 *    pulse for a 0 and 0.9375 us for a 1.
 *
 * The factory firmware uses 8-bit frames and DMA. This sends one 32-bit
 * frame per LED bit from a polling loop, which leaves the CPU 240 cycles per
 * FIFO write at 192 MHz.
 */

#include "led.h"

#include <string.h>

#include "fr30xx.h"

#define HEADER_BYTES 11
#define FRAME_BYTES (HEADER_BYTES + LED_ZONES_MAX * LED_CHANNELS * 2)   /* 291 */
#define FRAME_BITS (FRAME_BYTES * 8)                                   /* 2328 */

struct chain {
    const char *name;
    uint8_t lane;
    uint8_t zones;
    uint8_t header[HEADER_BYTES];
};

/* Headers exactly as captured from the factory firmware. */
static const struct chain chains[LED_CHAIN_COUNT] = {
    [LED_FRONT_PANEL] = {"front panel", 0, 28,
        {0x80, 0x00, 0x00, 0x1C, 0x09, 0x09, 0x09, 0x09, 0x09, 0x83, 0x20}},
    [LED_OUTER_RING] = {"outer ring", 1, 20,
        {0x80, 0x00, 0x00, 0x14, 0x03, 0x03, 0x03, 0x03, 0x03, 0x63, 0x20}},
    [LED_BACK_RING] = {"back ring", 2, 12,
        {0x80, 0x00, 0x00, 0x0C, 0x02, 0x02, 0x02, 0x02, 0x02, 0x63, 0x20}},
};

static uint16_t zones[LED_CHAIN_COUNT][LED_ZONES_MAX][LED_CHANNELS];
static uint8_t frames[LED_CHAIN_COUNT][FRAME_BYTES];
static uint32_t wave[FRAME_BITS];

volatile uint32_t led_frames;
volatile uint32_t led_underruns;

/* DesignWare SSI status bits. */
#define SR_BUSY (1u << 0)
#define SR_TFNF (1u << 1)
#define SR_TFE  (1u << 2)

#define REG32(field) (*(volatile uint32_t *)&(field))

void led_init(void)
{
    GPIO_InitTypeDef data_pins = {
        .Pin = GPIO_PIN_2 | GPIO_PIN_3 | GPIO_PIN_4,
        .Mode = GPIO_MODE_AF_PP,
        .Pull = GPIO_PULLDOWN,
        .Alternate = GPIO_FUNCTION_7,
    };

    __SYSTEM_GPIOD_CLK_ENABLE();
    gpio_init(GPIOD, &data_pins);

    __SYSTEM_SPI_MASTER1_X8_CLK_SELECT_SPLL();
    __SYSTEM_SPI_MASTER1_X8_CLK_DIV(1);
    __SYSTEM_SPI_MASTER1_X8_CLK_ENABLE();

    SPIMX8_1->SSI_EN = 0;
    /*
     * Factory CTRL0 is 0x004701C0 (8-bit frames). Same except DFS_32 = 31:
     * SCPH = SCPOL = 1, TMOD = transmit only, SPI_FRF = quad, 32-bit frames.
     */
    REG32(SPIMX8_1->CTRL0) = 0x005F01C0;
    REG32(SPIMX8_1->CTRL1) = 0;
    SPIMX8_1->BAUDR = 30;
    SPIMX8_1->TXFTLR = 0;
    SPIMX8_1->RXFTLR = 0;
    REG32(SPIMX8_1->IMR) = 0;
    REG32(SPIMX8_1->CTRL2) = 0x00000002;  /* TRANS_TYPE 2, no inst/addr phase */
    /*
     * No chip-select pin is muxed. The controller starts shifting as soon as
     * the TX FIFO holds data, and ignores SER writes while busy, so set it
     * once here like the factory firmware.
     */
    SPIMX8_1->SER = 1;
    SPIMX8_1->SSI_EN = 1;
}

void led_power_on(void)
{
    /*
     * The factory firmware drives PB3 ("led power" in its boot log), PB6-PB9
     * and PD11 high. The ledprobe experiment (docs/led-demo.md) showed that
     * PB7/PB8 each switch part of the front panel, PB9 the outer ring, PB6
     * both housing rings, and that the back ring stays dark unless PD11 is
     * high.
     */
    const uint32_t pb_pins = GPIO_PIN_3 | GPIO_PIN_6 | GPIO_PIN_7 | GPIO_PIN_8 | GPIO_PIN_9;
    GPIO_InitTypeDef pb = {
        .Pin = pb_pins,
        .Mode = GPIO_MODE_OUTPUT_PP,
        .Pull = GPIO_NOPULL,
    };
    GPIO_InitTypeDef pd = {
        .Pin = GPIO_PIN_11,
        .Mode = GPIO_MODE_OUTPUT_PP,
        .Pull = GPIO_PULLUP,     /* factory also enables the pull-up */
    };

    __SYSTEM_GPIOB_CLK_ENABLE();
    gpio_write_pin(GPIOB, pb_pins, GPIO_PIN_SET);
    gpio_init(GPIOB, &pb);

    __SYSTEM_GPIOD_CLK_ENABLE();
    gpio_write_pin(GPIOD, GPIO_PIN_11, GPIO_PIN_SET);
    gpio_init(GPIOD, &pd);
}

unsigned led_zone_count(enum led_chain chain)
{
    return chains[chain].zones;
}

const char *led_chain_name(enum led_chain chain)
{
    return chains[chain].name;
}

void led_set_zone(enum led_chain chain, unsigned zone, const uint16_t ch[LED_CHANNELS])
{
    if (zone < chains[chain].zones) {
        memcpy(zones[chain][zone], ch, sizeof(zones[chain][zone]));
    }
}

void led_set_zone_level(enum led_chain chain, unsigned zone, uint16_t level)
{
    const uint16_t ch[LED_CHANNELS] = {level, level, level, level, level};
    led_set_zone(chain, zone, ch);
}

void led_set_chain_level(enum led_chain chain, uint16_t level)
{
    for (unsigned z = 0; z < chains[chain].zones; z++) {
        led_set_zone_level(chain, z, level);
    }
}

void led_clear(void)
{
    memset(zones, 0, sizeof(zones));
}

/* Header plus 28 records of five big-endian words; unused records stay zero. */
static void frames_build(void)
{
    for (unsigned c = 0; c < LED_CHAIN_COUNT; c++) {
        uint8_t *f = frames[c];
        memcpy(f, chains[c].header, HEADER_BYTES);
        uint8_t *p = f + HEADER_BYTES;
        for (unsigned z = 0; z < LED_ZONES_MAX; z++) {
            for (unsigned ch = 0; ch < LED_CHANNELS; ch++) {
                uint16_t v = z < chains[c].zones ? zones[c][z][ch] : 0;
                *p++ = v >> 8;
                *p++ = v & 0xFF;
            }
        }
    }
}

static void wave_encode(void)
{
    for (unsigned i = 0; i < FRAME_BITS; i++) {
        unsigned byte = i / 8;
        uint8_t mask = 0x80 >> (i % 8);
        uint32_t lanes = 0;
        for (unsigned c = 0; c < LED_CHAIN_COUNT; c++) {
            if (frames[c][byte] & mask) {
                lanes |= 1u << chains[c].lane;
            }
        }
        uint32_t d = lanes * 0x11;                 /* same nibble twice */
        wave[i] = 0xFF000000u | (d << 16) | (d << 8);
    }
}

static void wave_send(void)
{
    unsigned i = 0;

    /*
     * The 64-entry FIFO empties if the CPU falls behind; that would stretch
     * a low or high period on the LED lines. Count it, starting from the
     * second write (the FIFO is empty before the first).
     *
     * Interrupts stay enabled: the FIFO holds 80 us of waveform, and short
     * handlers (the UART receive ring in serial.c) fit easily within that.
     */
    while (i < FRAME_BITS) {
        uint32_t sr = REG32(SPIMX8_1->SR);
        if (sr & SR_TFNF) {
            if (i && (sr & SR_TFE)) {
                led_underruns++;
            }
            SPIMX8_1->DR = wave[i++];
        }
    }
    while (!(REG32(SPIMX8_1->SR) & SR_TFE)) {
    }
    while (REG32(SPIMX8_1->SR) & SR_BUSY) {
    }

    led_frames++;
}

void led_show(void)
{
    frames_build();
    wave_encode();
    wave_send();
}
