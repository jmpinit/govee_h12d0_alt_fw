#include "store.h"

#include <string.h>

#include "hal.h"

#define S HAL_FLASH_SECTOR
#define HEADER 16u

struct layout {
    uint32_t magic;
    uint32_t off[2];
    uint32_t size;      /* per slot */
};

/* Sector map: 0-1 config, 2 boot log, 3-4 params, 5-20 and 21-36 programs. */
static const struct layout layouts[STORE_KINDS] = {
    [STORE_CONFIG] = {0x4746434Cu /* "LCFG" */, {0 * S, 1 * S}, S},
    [STORE_PARAMS] = {0x5241504Cu /* "LPAR" */, {3 * S, 4 * S}, S},
    [STORE_PROGRAM] = {0x4752504Cu /* "LPRG" */, {5 * S, 21 * S}, 16 * S},
};
#define BOOT_LOG (2 * S)

#define BOOT_BEGIN 0xB0070000u
#define BOOT_STABLE 0x57AB1E00u

uint32_t crc32_update(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = data;
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) {
            crc = crc & 1 ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
        }
    }
    return ~crc;
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

/* Checks a slot's header and body CRC. Returns its sequence number and length. */
static bool slot_valid(const struct layout *l, int slot, uint32_t *seq, uint32_t *len)
{
    uint8_t h[HEADER];
    if (!hal_flash_read(l->off[slot], h, HEADER) || get32(h) != l->magic) {
        return false;
    }
    *seq = get32(h + 4);
    *len = get32(h + 8);
    if (*len > l->size - HEADER) {
        return false;
    }
    uint32_t crc = 0;
    uint8_t buf[256];
    for (uint32_t done = 0; done < *len;) {
        uint32_t n = *len - done < sizeof(buf) ? *len - done : sizeof(buf);
        if (!hal_flash_read(l->off[slot] + HEADER + done, buf, n)) {
            return false;
        }
        crc = crc32_update(crc, buf, n);
        done += n;
    }
    return crc == get32(h + 12);
}

/* The slot holding the newest valid record, or -1. */
static int newest(const struct layout *l, uint32_t *seq, uint32_t *len)
{
    uint32_t s[2], n[2];
    bool v[2] = {slot_valid(l, 0, &s[0], &n[0]), slot_valid(l, 1, &s[1], &n[1])};
    int best = -1;
    if (v[0] && v[1]) {
        best = (int32_t)(s[1] - s[0]) > 0 ? 1 : 0;
    } else if (v[0] || v[1]) {
        best = v[0] ? 0 : 1;
    }
    if (best >= 0) {
        *seq = s[best];
        *len = n[best];
    }
    return best;
}

long store_read(enum store_kind kind, void *buf, size_t cap)
{
    const struct layout *l = &layouts[kind];
    uint32_t seq, len;
    int slot = newest(l, &seq, &len);
    if (slot < 0 || len > cap) {
        return -1;
    }
    if (!hal_flash_read(l->off[slot] + HEADER, buf, len)) {
        return -1;
    }
    return (long)len;
}

/* Erase the sectors of a slot that a record of `bytes` (header included) needs. */
static bool erase_slot(const struct layout *l, int slot, uint32_t bytes)
{
    for (uint32_t o = 0; o < bytes; o += S) {
        if (!hal_flash_erase(l->off[slot] + o)) {
            return false;
        }
    }
    return true;
}

bool store_write(enum store_kind kind, const void *data, size_t len)
{
    const struct layout *l = &layouts[kind];
    if (len > l->size - HEADER) {
        return false;
    }
    uint32_t seq = 0, old_len;
    int cur = newest(l, &seq, &old_len);
    int slot = cur == 0 ? 1 : 0;
    if (!erase_slot(l, slot, HEADER + (uint32_t)len)) {
        return false;
    }
    if (len && !hal_flash_write(l->off[slot] + HEADER, data, len)) {
        return false;
    }
    uint8_t h[HEADER];
    put32(h, l->magic);
    put32(h + 4, cur < 0 ? 1 : seq + 1);
    put32(h + 8, (uint32_t)len);
    put32(h + 12, crc32_update(0, data, len));
    if (!hal_flash_write(l->off[slot], h, HEADER)) {
        return false;
    }
    uint32_t s2, n2;
    return slot_valid(l, slot, &s2, &n2);
}

bool store_erase(enum store_kind kind)
{
    const struct layout *l = &layouts[kind];
    /* Erasing the first sector of each slot kills its header. */
    return hal_flash_erase(l->off[0]) && hal_flash_erase(l->off[1]);
}

/*
 * The boot log is a sector of 32-bit words written in order: BOOT_BEGIN at
 * boot, BOOT_STABLE once the boot is stable. Writes only clear bits, so a boot
 * costs no erase until the sector fills.
 */
static uint32_t boot_next;      /* index of the first erased word */

unsigned store_boot_begin(void)
{
    uint32_t words = S / 4, w;
    boot_next = words;
    for (uint32_t i = 0; i < words; i++) {
        if (!hal_flash_read(BOOT_LOG + 4 * i, &w, 4)) {
            return 0;
        }
        if (w == 0xFFFFFFFFu) {
            boot_next = i;
            break;
        }
    }
    unsigned unstable = 0;
    for (uint32_t i = boot_next; i-- > 0;) {
        hal_flash_read(BOOT_LOG + 4 * i, &w, 4);
        if (w == BOOT_STABLE) {
            break;
        }
        if (w == BOOT_BEGIN) {
            unstable++;
        }
    }
    if (boot_next + 2 > words) {
        hal_flash_erase(BOOT_LOG);
        boot_next = 0;
        /* Keep the count of unstable boots across the erase. */
        for (unsigned i = 0; i < unstable && boot_next + 2 < words; i++) {
            uint32_t b = BOOT_BEGIN;
            hal_flash_write(BOOT_LOG + 4 * boot_next++, &b, 4);
        }
    }
    uint32_t b = BOOT_BEGIN;
    hal_flash_write(BOOT_LOG + 4 * boot_next++, &b, 4);
    return unstable + 1;
}

void store_boot_stable(void)
{
    if (boot_next < S / 4) {
        uint32_t b = BOOT_STABLE;
        hal_flash_write(BOOT_LOG + 4 * boot_next++, &b, 4);
    }
}
