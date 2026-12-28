#include "config.h"

#include <string.h>

#include "codec.h"

#ifndef LAMP_DEFAULT_MAX_LEVEL
#define LAMP_DEFAULT_MAX_LEVEL 0.02f    /* dim by default during development */
#endif

enum {
    T_PROVISIONED = 1,
    T_IDENTITY,
    T_NAME,
    T_SSID,
    T_PSK,
    T_LOCATION,
    T_TZ,
    T_MAX_LEVEL,
    T_KEY,
    T_BLE_ALWAYS,
};

void config_defaults(struct config *c)
{
    memset(c, 0, sizeof(*c));
    c->max_level = LAMP_DEFAULT_MAX_LEVEL;
    strcpy(c->tz, "UTC0");
}

static void tlv(struct wr *w, uint8_t tag, const void *data, size_t n)
{
    wr_u8(w, tag);
    wr_u16(w, (uint16_t)n);
    wr_bytes(w, data, n);
}

static void tlv_str(struct wr *w, uint8_t tag, const char *s)
{
    tlv(w, tag, s, strlen(s));
}

size_t config_encode(const struct config *c, uint8_t *out, size_t cap)
{
    struct wr w;
    wr_init(&w, out, cap);
    uint8_t one = 1;
    if (c->provisioned) {
        tlv(&w, T_PROVISIONED, &one, 1);
    }
    tlv(&w, T_IDENTITY, c->identity_seed, 32);
    tlv_str(&w, T_NAME, c->name);
    tlv_str(&w, T_SSID, c->ssid);
    tlv_str(&w, T_PSK, c->psk);
    if (c->has_location) {
        uint8_t b[16];
        struct wr lw;
        wr_init(&lw, b, sizeof(b));
        wr_f64(&lw, c->lat);
        wr_f64(&lw, c->lon);
        tlv(&w, T_LOCATION, b, 16);
    }
    tlv_str(&w, T_TZ, c->tz);
    uint32_t ml;
    memcpy(&ml, &c->max_level, 4);
    uint8_t mlb[4] = {(uint8_t)ml, (uint8_t)(ml >> 8), (uint8_t)(ml >> 16), (uint8_t)(ml >> 24)};
    tlv(&w, T_MAX_LEVEL, mlb, 4);
    if (c->ble_always) {
        tlv(&w, T_BLE_ALWAYS, &one, 1);
    }
    for (unsigned i = 0; i < c->nkeys; i++) {
        uint8_t b[1 + 32 + sizeof(c->keys[i].comment)];
        size_t cl = strlen(c->keys[i].comment);
        b[0] = c->keys[i].role;
        memcpy(b + 1, c->keys[i].pub, 32);
        memcpy(b + 33, c->keys[i].comment, cl);
        tlv(&w, T_KEY, b, 33 + cl);
    }
    return w.err ? 0 : w.pos;
}

static bool copy_str(char *dst, size_t cap, const uint8_t *p, size_t n)
{
    if (n >= cap) {
        return false;
    }
    memcpy(dst, p, n);
    dst[n] = 0;
    return true;
}

bool config_decode(struct config *c, const uint8_t *in, size_t n)
{
    config_defaults(c);
    struct rd r;
    rd_init(&r, in, n);
    while (rd_left(&r)) {
        uint8_t tag = rd_u8(&r);
        uint16_t len = rd_u16(&r);
        const uint8_t *p = rd_bytes(&r, len);
        if (!p) {
            return false;
        }
        bool ok = true;
        switch (tag) {
        case T_PROVISIONED:
            c->provisioned = len == 1 && p[0];
            break;
        case T_IDENTITY:
            ok = len == 32;
            if (ok) {
                memcpy(c->identity_seed, p, 32);
            }
            break;
        case T_NAME:
            ok = copy_str(c->name, sizeof(c->name), p, len);
            break;
        case T_SSID:
            ok = copy_str(c->ssid, sizeof(c->ssid), p, len);
            break;
        case T_PSK:
            ok = copy_str(c->psk, sizeof(c->psk), p, len);
            break;
        case T_LOCATION: {
            struct rd lr;
            rd_init(&lr, p, len);
            c->lat = rd_f64(&lr);
            c->lon = rd_f64(&lr);
            ok = !lr.err;
            c->has_location = ok;
            break;
        }
        case T_TZ:
            ok = copy_str(c->tz, sizeof(c->tz), p, len);
            break;
        case T_MAX_LEVEL:
            ok = len == 4;
            if (ok) {
                uint32_t v = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
                memcpy(&c->max_level, &v, 4);
            }
            break;
        case T_BLE_ALWAYS:
            c->ble_always = len == 1 && p[0];
            break;
        case T_KEY:
            ok = len >= 33 && c->nkeys < CONFIG_MAX_KEYS;
            if (ok) {
                struct auth_key *k = &c->keys[c->nkeys++];
                k->role = p[0];
                memcpy(k->pub, p + 1, 32);
                ok = copy_str(k->comment, sizeof(k->comment), p + 33, len - 33);
            }
            break;
        default:
            break;      /* unknown tags from newer firmware are skipped */
        }
        if (!ok) {
            return false;
        }
    }
    return !r.err;
}

int config_find_key(const struct config *c, const uint8_t pub[32])
{
    for (unsigned i = 0; i < c->nkeys; i++) {
        if (memcmp(c->keys[i].pub, pub, 32) == 0) {
            return (int)i;
        }
    }
    return -1;
}

bool config_add_key(struct config *c, uint8_t role, const uint8_t pub[32], const char *comment)
{
    int i = config_find_key(c, pub);
    if (i < 0) {
        if (c->nkeys >= CONFIG_MAX_KEYS) {
            return false;
        }
        i = c->nkeys++;
    }
    struct auth_key *k = &c->keys[i];
    k->role = role;
    memcpy(k->pub, pub, 32);
    strncpy(k->comment, comment ? comment : "", sizeof(k->comment) - 1);
    k->comment[sizeof(k->comment) - 1] = 0;
    return true;
}

unsigned config_admin_count(const struct config *c)
{
    unsigned n = 0;
    for (unsigned i = 0; i < c->nkeys; i++) {
        n += c->keys[i].role == 1;
    }
    return n;
}
