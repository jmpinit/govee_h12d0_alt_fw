/*
 * The lamp firmware on the FR3091E-C (docs/lamp-firmware.md): the platform
 * layer under the portable core in firmware/core/.
 *
 *  - LEDs through led.c, rendered by the core's light engine.
 *  - Channel 0: the BLE NUS pipe (ble.c).
 *  - Channels 1..4: TCP connections through the RTL8720CF, multiplexed over
 *    UART2 (core/netlink_proto.h).
 *  - Storage: the flash region 0x081A5000-0x081D6FFF. Builds without
 *    LAMP_FLASH_WRITE=1 never write flash: erased or written sectors live in
 *    a RAM shadow and are lost on reset.
 *
 * Everything runs in this superloop; only the UART receive interrupts are
 * asynchronous.
 */

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "ble.h"
#include "board.h"
#include "fr30xx.h"
#include "hal.h"
#include "lamp.h"
#include "led.h"
#include "engine.h"
#include "netlink_proto.h"
#include "packet.h"
#include "uart2.h"
#include "util.h"
#include "vm.h"

#ifndef LAMP_FLASH_WRITE
#define LAMP_FLASH_WRITE 0
#endif

/* Watch over SWD with `run ... --symbol lamp_loops` and so on. */
volatile uint32_t lamp_loops;
volatile uint32_t lamp_nl_packets;
volatile uint32_t lamp_nl_crc_errors;
volatile uint32_t lamp_rtl_hellos;
volatile uint32_t lamp_flash_writes;

/* ---- time and randomness ---- */

static uint64_t micros_high;
static uint32_t micros_last;

uint64_t hal_micros(void)
{
    uint32_t now = board_micros();
    if (now < micros_last) {
        micros_high += 1ull << 32;
    }
    micros_last = now;
    return micros_high | now;
}

/* For newlib's time(), which Lua uses to seed math.random and string hashing. */
int _gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    int64_t us = clock_valid() ? clock_utc_ms() * 1000 : (int64_t)hal_micros();
    tv->tv_sec = (time_t)(us / 1000000);
    tv->tv_usec = (suseconds_t)(us % 1000000);
    return 0;
}

/* Extra boot entropy from the BLE controller, folded into the first reads. */
static uint8_t boot_extra[16];
static unsigned boot_extra_left;

void hal_random(uint8_t *buf, size_t n)
{
    while (n) {
        uint8_t chunk = n > 64 ? 64 : (uint8_t)n;
        trng_read_rand_num(buf, chunk);
        for (unsigned i = 0; i < chunk && boot_extra_left; i++) {
            buf[i] ^= boot_extra[--boot_extra_left];
        }
        buf += chunk;
        n -= chunk;
    }
}

/* ---- storage ---- */

#define STORE_FLASH_OFFSET 0x001A5000u
#define STORE_SIZE 0x32000u                         /* 200 KiB, 50 sectors */
#define STORE_XIP ((const uint8_t *)(0x08000000u + STORE_FLASH_OFFSET))

uint32_t hal_flash_size(void)
{
    return STORE_SIZE;
}

static bool in_range(uint32_t off, size_t n)
{
    return off <= STORE_SIZE && n <= STORE_SIZE - off;
}

#if LAMP_FLASH_WRITE

bool hal_flash_read(uint32_t off, void *buf, size_t n)
{
    if (!in_range(off, n)) {
        return false;
    }
    memcpy(buf, STORE_XIP + off, n);
    return true;
}

bool hal_flash_erase(uint32_t off)
{
    if (off % HAL_FLASH_SECTOR || !in_range(off, HAL_FLASH_SECTOR)) {
        return false;
    }
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    flash_erase(QSPI0, STORE_FLASH_OFFSET + off, HAL_FLASH_SECTOR);
    __set_PRIMASK(primask);
    lamp_flash_writes++;
    for (size_t i = 0; i < HAL_FLASH_SECTOR; i++) {
        if (STORE_XIP[off + i] != 0xFF) {
            return false;
        }
    }
    return true;
}

bool hal_flash_write(uint32_t off, const void *buf, size_t n)
{
    if (!in_range(off, n)) {
        return false;
    }
    /* flash_write() reads its source with the cache off; copy out of XIP-able memory. */
    static uint8_t page[256];
    const uint8_t *p = buf;
    while (n) {
        size_t chunk = 256 - ((STORE_FLASH_OFFSET + off) & 0xFF);
        if (chunk > n) {
            chunk = n;
        }
        memcpy(page, p, chunk);
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        flash_write(QSPI0, STORE_FLASH_OFFSET + off, chunk, page);
        __set_PRIMASK(primask);
        if (memcmp(STORE_XIP + off, page, chunk) != 0) {
            return false;
        }
        off += chunk;
        p += chunk;
        n -= chunk;
    }
    lamp_flash_writes++;
    return true;
}

#else   /* RAM shadow */

#define SHADOW_SECTORS 16
static uint8_t shadow[SHADOW_SECTORS][HAL_FLASH_SECTOR];
static int8_t shadow_of[STORE_SIZE / HAL_FLASH_SECTOR];    /* sector -> shadow index + 1 */
static unsigned shadow_used;

static uint8_t *shadow_sector(uint32_t sector, bool create)
{
    if (shadow_of[sector]) {
        return shadow[shadow_of[sector] - 1];
    }
    if (!create || shadow_used == SHADOW_SECTORS) {
        return NULL;
    }
    shadow_of[sector] = (int8_t)(++shadow_used);
    uint8_t *s = shadow[shadow_used - 1];
    memcpy(s, STORE_XIP + sector * HAL_FLASH_SECTOR, HAL_FLASH_SECTOR);
    return s;
}

bool hal_flash_read(uint32_t off, void *buf, size_t n)
{
    if (!in_range(off, n)) {
        return false;
    }
    uint8_t *out = buf;
    while (n) {
        uint32_t sector = off / HAL_FLASH_SECTOR, in = off % HAL_FLASH_SECTOR;
        size_t chunk = HAL_FLASH_SECTOR - in;
        if (chunk > n) {
            chunk = n;
        }
        const uint8_t *s = shadow_sector(sector, false);
        memcpy(out, s ? s + in : STORE_XIP + off, chunk);
        out += chunk;
        off += chunk;
        n -= chunk;
    }
    return true;
}

bool hal_flash_erase(uint32_t off)
{
    if (off % HAL_FLASH_SECTOR || !in_range(off, HAL_FLASH_SECTOR)) {
        return false;
    }
    uint8_t *s = shadow_sector(off / HAL_FLASH_SECTOR, true);
    if (!s) {
        printf("lamp: RAM flash shadow full\r\n");
        return false;
    }
    memset(s, 0xFF, HAL_FLASH_SECTOR);
    return true;
}

bool hal_flash_write(uint32_t off, const void *buf, size_t n)
{
    if (!in_range(off, n)) {
        return false;
    }
    const uint8_t *in = buf;
    while (n) {
        uint32_t sector = off / HAL_FLASH_SECTOR, pos = off % HAL_FLASH_SECTOR;
        size_t chunk = HAL_FLASH_SECTOR - pos;
        if (chunk > n) {
            chunk = n;
        }
        uint8_t *s = shadow_sector(sector, true);
        if (!s) {
            return false;
        }
        for (size_t i = 0; i < chunk; i++) {
            s[pos + i] &= in[i];        /* NOR: writes only clear bits */
        }
        in += chunk;
        off += chunk;
        n -= chunk;
    }
    lamp_flash_writes++;
    return true;
}

#endif

/* ---- Lua CPU budget ---- */

/* 1 kHz: arms the Lua hook when a callback overruns (vm_budget_tick). */
void SysTick_Handler(void)
{
    vm_budget_tick(board_micros());
}

static void budget_timer_init(void)
{
    SysTick->LOAD = BOARD_SPLL_HZ / 1000 - 1     /* core clock = SPLL, undivided */;
    SysTick->VAL = 0;
    NVIC_SetPriority(SysTick_IRQn, 3);     /* below the UART receive interrupts */
    SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_TICKINT_Msk | SysTick_CTRL_ENABLE_Msk;
}

/* ---- LEDs ---- */

void hal_led_set(unsigned zone, const uint16_t ch[5])
{
    if (zone < ZONE_COUNT) {
        led_set_zone((enum led_chain)zones[zone].chain, zones[zone].index, ch);
    }
}

void hal_led_show(void)
{
    led_show();
}

/* ---- console ---- */

void hal_console(const char *line)
{
    printf("%s\r\n", line);
}

/* ---- the Wi-Fi module link ---- */

static uint8_t nl_rx_buf[NETLINK_MAX_PAYLOAD];
static struct packet_parser nl_parser;
static bool tcp_open[NETLINK_CHANNELS + 1];

/* Remembered so they can be repeated if the Realtek restarts. */
static char want_ssid[33], want_psk[65], want_name[33];
static bool want_join, want_name_set;

static void nl_send(uint8_t type, const void *payload, uint16_t len)
{
    static uint8_t frame[NETLINK_MAX_PAYLOAD + PACKET_OVERHEAD];
    size_t n = packet_encode(frame, sizeof(frame), type, payload, len);
    if (n) {
        uart2_write(frame, n);
    }
}

static void nl_hello(bool reply)
{
    uint8_t p[2 + 16] = {NETLINK_VERSION, reply};
    size_t vl = strlen(LAMP_FW_VERSION);
    memcpy(p + 2, LAMP_FW_VERSION, vl);
    nl_send(NL_HELLO, p, (uint16_t)(2 + vl));
}

static void nl_join(void)
{
    uint8_t p[2 + 32 + 64];
    size_t sl = strlen(want_ssid), pl = strlen(want_psk);
    p[0] = (uint8_t)sl;
    memcpy(p + 1, want_ssid, sl);
    p[1 + sl] = (uint8_t)pl;
    memcpy(p + 2 + sl, want_psk, pl);
    nl_send(NL_WIFI_JOIN, p, (uint16_t)(2 + sl + pl));
    memset(p, 0, sizeof(p));
}

static void nl_name(void)
{
    nl_send(NL_MDNS_NAME, want_name, (uint16_t)strlen(want_name));
}

static void tcp_all_closed(void)
{
    for (int c = 1; c <= NETLINK_CHANNELS; c++) {
        if (tcp_open[c]) {
            tcp_open[c] = false;
            lamp_chan_closed(c);
        }
    }
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void nl_handle(uint8_t type, const uint8_t *p, uint16_t len)
{
    lamp_nl_packets++;
    switch (type) {
    case NL_HELLO:
        if (len >= 2) {
            lamp_rtl_hellos++;
            log_printf("wifi: module up, netlink v%u %.*s", p[0], len - 2, (const char *)p + 2);
            tcp_all_closed();
            if (!p[1]) {
                nl_hello(true);
            }
            if (want_name_set) {
                nl_name();
            }
            if (want_join) {
                nl_join();
            }
            nl_send(NL_RAND_REQ, NULL, 0);
        }
        break;
    case NL_WIFI_STATUS:
        if (len >= 6) {
            lamp_wifi_status((enum wifi_state)p[0], get32(p + 1), (int8_t)p[5]);
        }
        break;
    case NL_TIME:
        if (len >= 8) {
            int64_t ms = (int64_t)((uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32));
            lamp_time(ms);
        }
        break;
    case NL_RAND:
        lamp_entropy(p, len);
        break;
    case NL_LOG:
        /* Into the lamp's log, so `h12d0 logs` shows the Wi-Fi module's messages too. */
        log_printf("wifi: %.*s", len, (const char *)p);
        break;
    case NL_CH_OPEN:
        if (len >= 1 && p[0] >= 1 && p[0] <= NETLINK_CHANNELS) {
            if (tcp_open[p[0]]) {
                lamp_chan_closed(p[0]);
            }
            tcp_open[p[0]] = true;
            lamp_chan_open(p[0]);
        }
        break;
    case NL_CH_DATA:
        if (len >= 1 && p[0] >= 1 && p[0] <= NETLINK_CHANNELS && tcp_open[p[0]]) {
            lamp_chan_data(p[0], p + 1, len - 1);
        }
        break;
    case NL_CH_CLOSE:
        if (len >= 1 && p[0] >= 1 && p[0] <= NETLINK_CHANNELS && tcp_open[p[0]]) {
            tcp_open[p[0]] = false;
            lamp_chan_closed(p[0]);
        }
        break;
    default:
        break;
    }
}

static void nl_poll(void)
{
    uint8_t b;
    for (unsigned budget = 4096; budget && uart2_read(&b); budget--) {
        if (packet_feed(&nl_parser, b)) {
            nl_handle(nl_parser.type, nl_parser.payload, nl_parser.len);
        }
    }
    lamp_nl_crc_errors = nl_parser.crc_errors;
}

void hal_wifi_join(const char *ssid, const char *psk)
{
    strncpy(want_ssid, ssid, sizeof(want_ssid) - 1);
    strncpy(want_psk, psk, sizeof(want_psk) - 1);
    want_join = true;
    nl_join();
}

void hal_wifi_set_name(const char *name)
{
    strncpy(want_name, name, sizeof(want_name) - 1);
    want_name_set = true;
    nl_name();
}

/* ---- channels ---- */

static bool ble_ok;
static bool ble_chan;

void hal_chan_send(int chan, const void *data, size_t len)
{
    if (chan == LAMP_CHAN_BLE) {
        if (ble_chan) {
            ble_write(data, len);
        }
        return;
    }
    if (chan < 1 || chan > NETLINK_CHANNELS || !tcp_open[chan]) {
        return;
    }
    static uint8_t p[1 + NETLINK_DATA_MAX];
    const uint8_t *d = data;
    while (len) {
        size_t n = len > NETLINK_DATA_MAX ? NETLINK_DATA_MAX : len;
        p[0] = (uint8_t)chan;
        memcpy(p + 1, d, n);
        nl_send(NL_CH_DATA, p, (uint16_t)(1 + n));
        d += n;
        len -= n;
    }
}

void hal_chan_close(int chan)
{
    if (chan == LAMP_CHAN_BLE) {
        ble_disconnect();
        return;
    }
    if (chan >= 1 && chan <= NETLINK_CHANNELS && tcp_open[chan]) {
        tcp_open[chan] = false;
        uint8_t c = (uint8_t)chan;
        nl_send(NL_CH_CLOSE, &c, 1);
    }
}

void hal_ble_advertise(const char *name)
{
    if (ble_ok) {
        ble_advertise(name);
    }
}

static void ble_service(void)
{
    ble_poll();
    bool up = ble_connected();
    if (up != ble_chan) {
        ble_chan = up;
        if (up) {
            lamp_chan_open(LAMP_CHAN_BLE);
        } else {
            lamp_chan_closed(LAMP_CHAN_BLE);
        }
    }
    if (ble_chan) {
        uint8_t buf[256];
        size_t n = 0;
        while (n < sizeof(buf) && ble_read(&buf[n])) {
            n++;
        }
        if (n) {
            lamp_chan_data(LAMP_CHAN_BLE, buf, n);
        }
    }
}

int main(void)
{
    /* A stack overflow (deep Lua C recursion, say) faults instead of corrupting the heap. */
    extern uint32_t _stack_limit;
    __set_MSPLIM((uint32_t)&_stack_limit);

    board_init();
    printf("\r\nH12D0 lamp %s (%s flash)\r\n", LAMP_FW_VERSION, LAMP_FLASH_WRITE ? "writable" : "RAM-shadowed");

    led_init();
    led_clear();
    led_show();
    led_power_on();

    __SYSTEM_TRNG_CLK_ENABLE();
    trng_init();

    packet_parser_init(&nl_parser, nl_rx_buf, sizeof(nl_rx_buf));
    uart2_init(NETLINK_BAUD);
    nl_hello(false);

    ble_ok = ble_init(NULL);
    if (ble_ok) {
        uint8_t r[8];
        for (unsigned i = 0; i < sizeof(boot_extra); i += 8) {
            if (ble_random(r)) {
                memcpy(boot_extra + i, r, 8);
                boot_extra_left = i + 8;
            }
        }
    }

    lamp_init();
    budget_timer_init();

    for (;;) {
        lamp_loops++;
        nl_poll();
        if (ble_ok) {
            ble_service();
        }
        lamp_poll();
    }
}
