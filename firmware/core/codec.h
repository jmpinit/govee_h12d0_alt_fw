#ifndef LAMP_CODEC_H
#define LAMP_CODEC_H

/*
 * Bounds-checked little-endian reader and writer for the session messages
 * (docs/secure-protocol.md). Values are tagged:
 *
 *   00 nil | 01 false | 02 true | 03 int (i64) | 04 number (f64) | 05 string (u16 len, bytes)
 *
 * A map is u8 count, then count × (u8 name len, name, value).
 * Any read past the end sets `err`; check it once at the end.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { V_NIL, V_FALSE, V_TRUE, V_INT, V_NUM, V_STR };

struct value {
    uint8_t type;
    int64_t i;
    double n;
    const char *s;      /* points into the message, not terminated */
    uint16_t len;
};

struct rd {
    const uint8_t *p;
    size_t n, pos;
    bool err;
};

struct wr {
    uint8_t *p;
    size_t cap, pos;
    bool err;
};

static inline void rd_init(struct rd *r, const void *p, size_t n)
{
    r->p = (const uint8_t *)p;
    r->n = n;
    r->pos = 0;
    r->err = false;
}

static inline const uint8_t *rd_bytes(struct rd *r, size_t n)
{
    if (r->err || r->n - r->pos < n) {
        r->err = true;
        return NULL;
    }
    const uint8_t *p = r->p + r->pos;
    r->pos += n;
    return p;
}

static inline size_t rd_left(const struct rd *r)
{
    return r->err ? 0 : r->n - r->pos;
}

static inline uint8_t rd_u8(struct rd *r)
{
    const uint8_t *p = rd_bytes(r, 1);
    return p ? p[0] : 0;
}

static inline uint16_t rd_u16(struct rd *r)
{
    const uint8_t *p = rd_bytes(r, 2);
    return p ? (uint16_t)(p[0] | p[1] << 8) : 0;
}

static inline uint32_t rd_u32(struct rd *r)
{
    const uint8_t *p = rd_bytes(r, 4);
    return p ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24 : 0;
}

static inline uint64_t rd_u64(struct rd *r)
{
    uint64_t lo = rd_u32(r);
    return lo | (uint64_t)rd_u32(r) << 32;
}

static inline double rd_f64(struct rd *r)
{
    uint64_t u = rd_u64(r);
    double d;
    memcpy(&d, &u, 8);
    return d;
}

/* u8-length string; copies into out (cap includes the terminator). */
static inline bool rd_str8(struct rd *r, char *out, size_t cap)
{
    uint8_t n = rd_u8(r);
    const uint8_t *p = rd_bytes(r, n);
    if (!p || n >= cap) {
        r->err = true;
        if (cap) {
            out[0] = 0;
        }
        return false;
    }
    memcpy(out, p, n);
    out[n] = 0;
    return true;
}

static inline bool rd_value(struct rd *r, struct value *v)
{
    v->type = rd_u8(r);
    switch (v->type) {
    case V_NIL:
    case V_FALSE:
    case V_TRUE:
        break;
    case V_INT:
        v->i = (int64_t)rd_u64(r);
        break;
    case V_NUM:
        v->n = rd_f64(r);
        break;
    case V_STR:
        v->len = rd_u16(r);
        v->s = (const char *)rd_bytes(r, v->len);
        break;
    default:
        r->err = true;
    }
    return !r->err;
}

static inline void wr_init(struct wr *w, void *p, size_t cap)
{
    w->p = (uint8_t *)p;
    w->cap = cap;
    w->pos = 0;
    w->err = false;
}

static inline uint8_t *wr_bytes(struct wr *w, const void *src, size_t n)
{
    if (w->err || w->cap - w->pos < n) {
        w->err = true;
        return NULL;
    }
    uint8_t *p = w->p + w->pos;
    if (src && n) {
        memcpy(p, src, n);
    }
    w->pos += n;
    return p;
}

static inline void wr_u8(struct wr *w, uint8_t v)
{
    wr_bytes(w, &v, 1);
}

static inline void wr_u16(struct wr *w, uint16_t v)
{
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    wr_bytes(w, b, 2);
}

static inline void wr_u32(struct wr *w, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    wr_bytes(w, b, 4);
}

static inline void wr_u64(struct wr *w, uint64_t v)
{
    wr_u32(w, (uint32_t)v);
    wr_u32(w, (uint32_t)(v >> 32));
}

static inline void wr_f64(struct wr *w, double d)
{
    uint64_t u;
    memcpy(&u, &d, 8);
    wr_u64(w, u);
}

static inline void wr_str8(struct wr *w, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if (n > 255) {
        w->err = true;
        return;
    }
    wr_u8(w, (uint8_t)n);
    wr_bytes(w, s, n);
}

static inline void wr_v_nil(struct wr *w) { wr_u8(w, V_NIL); }
static inline void wr_v_bool(struct wr *w, bool b) { wr_u8(w, b ? V_TRUE : V_FALSE); }
static inline void wr_v_int(struct wr *w, int64_t i) { wr_u8(w, V_INT); wr_u64(w, (uint64_t)i); }
static inline void wr_v_num(struct wr *w, double n) { wr_u8(w, V_NUM); wr_f64(w, n); }

static inline void wr_v_strn(struct wr *w, const char *s, size_t n)
{
    if (n > 0xFFFF) {
        w->err = true;
        return;
    }
    wr_u8(w, V_STR);
    wr_u16(w, (uint16_t)n);
    wr_bytes(w, s, n);
}

static inline void wr_v_str(struct wr *w, const char *s)
{
    wr_v_strn(w, s, s ? strlen(s) : 0);
}

#endif
