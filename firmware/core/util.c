#include "util.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hal.h"
#include "monocypher.h"
#include "session.h"

/* ---- entropy ---- */

static uint8_t pool[64];
static uint64_t pool_ctr;

static void pool_mix(const char *label, const void *data, size_t n)
{
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 64);
    crypto_blake2b_update(&c, pool, 64);
    crypto_blake2b_update(&c, (const uint8_t *)label, strlen(label));
    crypto_blake2b_update(&c, (const uint8_t *)&pool_ctr, sizeof(pool_ctr));
    crypto_blake2b_update(&c, data, n);
    crypto_blake2b_final(&c, pool);
    pool_ctr++;
}

void entropy_init(void)
{
    uint8_t seed[64];
    hal_random(seed, sizeof(seed));
    uint64_t t = hal_micros();
    pool_mix("seed", seed, sizeof(seed));
    pool_mix("time", &t, sizeof(t));
    crypto_wipe(seed, sizeof(seed));
}

void entropy_add(const void *data, size_t n)
{
    uint64_t t = hal_micros();
    pool_mix("add", data, n);
    pool_mix("time", &t, sizeof(t));
}

void lamp_random(uint8_t *buf, size_t n)
{
    /* Fresh hardware bytes every time, then output from a ratcheted pool. */
    uint8_t hw[32];
    hal_random(hw, sizeof(hw));
    pool_mix("hw", hw, sizeof(hw));
    crypto_wipe(hw, sizeof(hw));
    while (n) {
        uint8_t block[64];
        crypto_blake2b_ctx c;
        crypto_blake2b_init(&c, 64);
        crypto_blake2b_update(&c, pool, 64);
        crypto_blake2b_update(&c, (const uint8_t *)"out", 3);
        crypto_blake2b_update(&c, (const uint8_t *)&pool_ctr, sizeof(pool_ctr));
        crypto_blake2b_final(&c, block);
        pool_mix("next", NULL, 0);
        size_t k = n < 64 ? n : 64;
        memcpy(buf, block, k);
        crypto_wipe(block, sizeof(block));
        buf += k;
        n -= k;
    }
}

/* ---- log ---- */

#define LOG_ENTRIES 64
static struct log_entry log_ring[LOG_ENTRIES];
static uint32_t log_seq;

void log_printf(const char *fmt, ...)
{
    struct log_entry *e = &log_ring[log_seq % LOG_ENTRIES];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->text, sizeof(e->text), fmt, ap);
    va_end(ap);
    e->seq = ++log_seq;
    e->utc_ms = clock_valid() ? clock_utc_ms() : 0;
    hal_console(e->text);
}

unsigned log_since(uint32_t since, const struct log_entry **out, unsigned max)
{
    uint32_t first = log_seq > LOG_ENTRIES ? log_seq - LOG_ENTRIES + 1 : 1;
    if (since + 1 > first) {
        first = since + 1;
    }
    unsigned n = 0;
    for (uint32_t s = first; s <= log_seq && n < max; s++) {
        out[n++] = &log_ring[(s - 1) % LOG_ENTRIES];
    }
    return n;
}

/* ---- clock ---- */

static bool clk_valid;
static int64_t clk_offset_us;           /* utc_us = hal_micros() + offset */
static enum clock_source clk_src;
static uint32_t clk_rejected;
static int64_t clk_pending_us;          /* a large NTP step waiting for confirmation */
static bool clk_pending;

#define NTP_STEP_LIMIT_US (3600LL * 1000000)

void clock_set_utc(int64_t utc_ms, enum clock_source src)
{
    int64_t offset = utc_ms * 1000 - (int64_t)hal_micros();
    if (src == CLOCK_NTP && clk_valid) {
        int64_t step = offset - clk_offset_us;
        if (step > NTP_STEP_LIMIT_US || step < -NTP_STEP_LIMIT_US) {
            /* Accept a big jump only if the next sample agrees with it. */
            int64_t d = offset - clk_pending_us;
            if (!clk_pending || d > 2000000 || d < -2000000) {
                clk_pending = true;
                clk_pending_us = offset;
                clk_rejected++;
                log_printf("clock: NTP step of %lld s held for confirmation", (long long)(step / 1000000));
                return;
            }
        }
    }
    clk_pending = false;
    bool was = clk_valid;
    clk_offset_us = offset;
    clk_valid = true;
    clk_src = src;
    if (!was) {
        log_printf("clock: set from %s", src == CLOCK_NTP ? "NTP" : "admin");
    }
}

bool clock_valid(void)
{
    return clk_valid;
}

int64_t clock_utc_ms(void)
{
    return ((int64_t)hal_micros() + clk_offset_us) / 1000;
}

enum clock_source clock_source(void)
{
    return clk_src;
}

uint32_t clock_rejected(void)
{
    return clk_rejected;
}

/* ---- program time ---- */

static bool pv_active;
static int64_t pv_real0_ms, pv_pt0_ms, pv_utc0_ms, pv_end_pt_ms;
static float pv_speed = 1.0f;
static int64_t pt_base_ms, pt_real_base_ms;     /* continuity across mode changes */

static int64_t real_ms(void)
{
    return (int64_t)(hal_micros() / 1000);
}

int64_t ptime_ms(void)
{
    if (pv_active) {
        return pv_pt0_ms + (int64_t)((double)(real_ms() - pv_real0_ms) * pv_speed);
    }
    return pt_base_ms + (real_ms() - pt_real_base_ms);
}

int64_t ptime_utc_ms(void)
{
    if (pv_active) {
        return pv_utc0_ms + (ptime_ms() - pv_pt0_ms);
    }
    return clock_utc_ms();
}

bool ptime_utc_valid(void)
{
    return pv_active || clk_valid;
}

void ptime_preview(int64_t start_utc_ms, float speed, int64_t duration_ms)
{
    int64_t now = ptime_ms();
    pv_active = true;
    pv_real0_ms = real_ms();
    pv_pt0_ms = now;
    pv_utc0_ms = start_utc_ms;
    pv_speed = speed;
    pv_end_pt_ms = now + duration_ms;
}

void ptime_preview_stop(void)
{
    if (!pv_active) {
        return;
    }
    int64_t now = ptime_ms();
    pv_active = false;
    pt_base_ms = now;
    pt_real_base_ms = real_ms();
}

bool ptime_previewing(void)
{
    return pv_active;
}

bool ptime_poll(void)
{
    if (pv_active && ptime_ms() >= pv_end_pt_ms) {
        ptime_preview_stop();
        return true;
    }
    return false;
}
