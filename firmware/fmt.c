/*
 * snprintf/vsnprintf with long long and floating point, replacing
 * newlib-nano's, which has neither. Lua formats every number through
 * snprintf ("%lld", "%.7g", string.format's conversions, "%a" for %q), so
 * the lamp needs both, and full newlib's printf costs over 100 KiB of RAM.
 *
 * C99 semantics: returns the length the full output would have had and
 * always terminates the buffer if n > 0. Supports flags "-+ #0", width and
 * precision (also "*"), lengths hh h l ll j z t L, and conversions
 * d i u o x X c s p % f F e E g G a A. Decimal float conversions are exact
 * (big-integer expansion, ties to even), matching glibc and macOS.
 *
 * Built for the device only (APP=lamp). FMT_PREFIX renames the entry points
 * so tools/test_fmt.c can compare against the host's libc.
 */

#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef FMT_PREFIX
#define FMT_NAME(x) x
#else
#define FMT_CAT2(a, b) a##b
#define FMT_CAT(a, b) FMT_CAT2(a, b)
#define FMT_NAME(x) FMT_CAT(FMT_PREFIX, x)
#endif

struct out {
    char *buf;
    size_t cap, len;
};

static void put(struct out *o, char c)
{
    if (o->len + 1 < o->cap) {
        o->buf[o->len] = c;
    }
    o->len++;
}

static void puts_n(struct out *o, const char *s, size_t n)
{
    while (n--) {
        put(o, *s++);
    }
}

static void pad(struct out *o, char c, int n)
{
    while (n-- > 0) {
        put(o, c);
    }
}

enum { F_MINUS = 1, F_PLUS = 2, F_SPACE = 4, F_HASH = 8, F_ZERO = 16 };

/*
 * Emit prefix (sign, 0x), then body, padded to width. Zero padding goes
 * between the prefix and the body.
 */
static void emit(struct out *o, int flags, int width, const char *prefix, size_t plen,
                 const char *body, size_t blen, int zeros)
{
    int total = (int)(plen + blen) + (zeros > 0 ? zeros : 0);
    int fill = width > total ? width - total : 0;
    if (!(flags & F_MINUS) && !(flags & F_ZERO)) {
        pad(o, ' ', fill);
    }
    puts_n(o, prefix, plen);
    if (!(flags & F_MINUS) && (flags & F_ZERO)) {
        pad(o, '0', fill);
    }
    pad(o, '0', zeros);
    puts_n(o, body, blen);
    if (flags & F_MINUS) {
        pad(o, ' ', fill);
    }
}

static void fmt_int(struct out *o, unsigned long long v, bool neg, int base, bool upper,
                    int flags, int width, int prec)
{
    char digits[24];
    int n = 0;
    const char *set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    while (v) {
        digits[sizeof(digits) - 1 - n++] = set[v % (unsigned)base];
        v /= (unsigned)base;
    }
    char prefix[3];
    size_t plen = 0;
    if (neg) {
        prefix[plen++] = '-';
    } else if (flags & F_PLUS) {
        prefix[plen++] = '+';
    } else if (flags & F_SPACE) {
        prefix[plen++] = ' ';
    }
    int zeros = prec > n ? prec - n : 0;
    if (flags & F_HASH) {
        if (base == 16 && n) {
            prefix[plen++] = '0';
            prefix[plen++] = upper ? 'X' : 'x';
        } else if (base == 8 && zeros == 0) {
            zeros = 1;
        }
    }
    if (prec >= 0) {
        flags &= ~F_ZERO;           /* a precision disables zero padding */
    } else if (n == 0) {
        zeros = 1;                  /* plain zero */
    }
    emit(o, flags, width, prefix, plen, digits + sizeof(digits) - n, (size_t)n, zeros);
}

/* ---- floating point ----
 *
 * Exact: v = M * 2^E is expanded into decimal digits with a small bignum
 * (integer part by repeated division, fraction by repeated multiplication
 * by 10), then rounded half-to-even at the requested decimal position, as
 * glibc and macOS do.
 */

#define BIG_LIMBS 36                /* 1152 bits: enough for DBL_MAX and the smallest subnormal */

struct big {
    uint32_t w[BIG_LIMBS];          /* little endian */
};

static void big_shl_u64(struct big *b, uint64_t m, int shift)
{
    memset(b, 0, sizeof(*b));
    int limb = shift / 32, bit = shift % 32;
    uint32_t parts[3] = {
        (uint32_t)(m << bit),
        (uint32_t)((m >> 32) << bit) | (bit ? (uint32_t)(m >> (32 - bit)) : 0),
        bit ? (uint32_t)((m >> 32) >> (32 - bit)) : 0,
    };
    for (int i = 0; i < 3 && limb + i < BIG_LIMBS; i++) {
        b->w[limb + i] = parts[i];
    }
}

static bool big_zero(const struct big *b)
{
    for (int i = 0; i < BIG_LIMBS; i++) {
        if (b->w[i]) {
            return false;
        }
    }
    return true;
}

static uint32_t big_divmod(struct big *b, uint32_t d)
{
    uint64_t rem = 0;
    for (int i = BIG_LIMBS - 1; i >= 0; i--) {
        uint64_t cur = (rem << 32) | b->w[i];
        b->w[i] = (uint32_t)(cur / d);
        rem = cur % d;
    }
    return (uint32_t)rem;
}

static void big_mul10(struct big *b)
{
    uint64_t carry = 0;
    for (int i = 0; i < BIG_LIMBS; i++) {
        uint64_t cur = (uint64_t)b->w[i] * 10 + carry;
        b->w[i] = (uint32_t)cur;
        carry = cur >> 32;
    }
}

/* Take the bits at and above bit k (at most 4 of them) out of b. */
static int big_take_above(struct big *b, int k)
{
    int limb = k / 32, bit = k % 32;
    uint64_t v = b->w[limb] | ((limb + 1 < BIG_LIMBS ? (uint64_t)b->w[limb + 1] : 0) << 32);
    int digit = (int)((v >> bit) & 15);
    b->w[limb] &= bit ? (uint32_t)((1u << bit) - 1) : 0;
    if (limb + 1 < BIG_LIMBS) {
        b->w[limb + 1] = 0;
    }
    return digit;
}

/* Decimal expansion of a finite v > 0. */
struct dec {
    char intd[320];                 /* integer digits, most significant first */
    int nint;                       /* 0 if v < 1 */
    int ipos;                       /* next integer digit to hand out */
    struct big frac;                /* fraction numerator over 2^k */
    int k;
};

static void dec_init(struct dec *d, double v)
{
    int e;
    double f = frexp(v, &e);
    uint64_t m = (uint64_t)ldexp(f, 53);
    int E = e - 53;
    d->nint = d->ipos = 0;
    struct big ip;
    if (E >= 0) {
        big_shl_u64(&ip, m, E);
        memset(&d->frac, 0, sizeof(d->frac));
        d->k = 0;
    } else {
        d->k = -E;
        uint64_t ipart = d->k >= 64 ? 0 : m >> d->k;
        uint64_t fpart = d->k >= 64 ? m : m & ((1ull << d->k) - 1);
        big_shl_u64(&ip, ipart, 0);
        big_shl_u64(&d->frac, fpart, 0);
    }
    /* Integer digits, nine at a time from the bottom. */
    char rev[320];
    int n = 0;
    while (!big_zero(&ip)) {
        uint32_t chunk = big_divmod(&ip, 1000000000u);
        for (int i = 0; i < 9; i++) {
            rev[n++] = (char)('0' + chunk % 10);
            chunk /= 10;
        }
    }
    while (n > 0 && rev[n - 1] == '0') {
        n--;
    }
    for (int i = 0; i < n; i++) {
        d->intd[i] = rev[n - 1 - i];
    }
    d->nint = n;
}

/* The next digit, walking down from the most significant integer digit. */
static int dec_next(struct dec *d)
{
    if (d->ipos < d->nint) {
        return d->intd[d->ipos++] - '0';
    }
    if (d->k == 0) {
        return 0;
    }
    big_mul10(&d->frac);
    return big_take_above(&d->frac, d->k);
}

/* Any nonzero digit left? */
static bool dec_rest(const struct dec *d)
{
    for (int i = d->ipos; i < d->nint; i++) {
        if (d->intd[i] != '0') {
            return true;
        }
    }
    return d->k && !big_zero(&d->frac);
}

/* Rounded digits: the digit for 10^q is d[top - q] for 0 <= top - q < len, else 0. */
struct rnd {
    char d[440];
    int top, len;
};

/* Position of v's first significant digit (v > 0). */
static int first_pos(double v)
{
    struct dec d;
    dec_init(&d, v);
    if (d.nint) {
        return d.nint - 1;
    }
    int q = -1;
    while (dec_next(&d) == 0) {
        q--;
    }
    return q;
}

/* v (finite, >= 0) rounded half-to-even at 10^pos. */
static void round_at(struct rnd *r, double v, int pos)
{
    r->len = 0;
    r->top = pos;
    if (v == 0) {
        r->d[0] = '0';
        r->len = 1;
        return;
    }
    struct dec d;
    dec_init(&d, v);
    int hi = d.nint ? d.nint - 1 : -1;
    int last = 0;
    if (pos <= hi) {
        r->top = hi;
        for (int q = hi; q >= pos && r->len < (int)sizeof(r->d) - 1; q--) {
            r->d[r->len++] = (char)('0' + dec_next(&d));
        }
        last = r->d[r->len - 1] - '0';
    } else {
        /* Everything kept is zero; skip down to the digit just below pos. */
        for (int q = hi; q > pos; q--) {
            dec_next(&d);
        }
        r->d[0] = '0';
        r->len = 1;
        r->top = pos;
    }
    int next = dec_next(&d);
    bool sticky = dec_rest(&d);
    if (next > 5 || (next == 5 && (sticky || (last & 1)))) {
        int i = r->len - 1;
        while (i >= 0 && r->d[i] == '9') {
            r->d[i--] = '0';
        }
        if (i >= 0) {
            r->d[i]++;
        } else {
            memmove(r->d + 1, r->d, (size_t)r->len);
            r->d[0] = '1';
            r->len++;
            r->top++;
        }
    }
    /* Drop leading zeros (keep one digit). */
    int lead = 0;
    while (lead < r->len - 1 && r->d[lead] == '0') {
        lead++;
    }
    memmove(r->d, r->d + lead, (size_t)(r->len - lead));
    r->len -= lead;
    r->top -= lead;
}

static char digit_at(const struct rnd *r, int q)
{
    int i = r->top - q;
    return i >= 0 && i < r->len ? r->d[i] : '0';
}

/* %f layout of rounded digits with `prec` places. */
static size_t lay_f(char *b, size_t cap, const struct rnd *r, int prec, bool hash)
{
    size_t n = 0;
    for (int q = r->top > 0 ? r->top : 0; q >= -prec && n + 2 < cap; q--) {
        b[n++] = digit_at(r, q);
        if (q == 0 && (prec > 0 || hash)) {
            b[n++] = '.';
        }
    }
    return n;
}

/* %e layout: d.ddd e+xx with `prec` places, exponent `x`. */
static size_t lay_e(char *b, const struct rnd *r, int x, int prec, bool upper, bool hash)
{
    size_t n = 0;
    b[n++] = digit_at(r, x);
    if (prec > 0 || hash) {
        b[n++] = '.';
    }
    for (int i = 1; i <= prec; i++) {
        b[n++] = digit_at(r, x - i);
    }
    b[n++] = upper ? 'E' : 'e';
    b[n++] = x < 0 ? '-' : '+';
    int ax = x < 0 ? -x : x;
    if (ax >= 100) {
        b[n++] = (char)('0' + ax / 100);
    }
    b[n++] = (char)('0' + ax / 10 % 10);
    b[n++] = (char)('0' + ax % 10);
    return n;
}

/* %e: round to prec + 1 significant digits. Returns the exponent. */
static int round_e(struct rnd *r, double v, int prec)
{
    int x = v == 0 ? 0 : first_pos(v);
    round_at(r, v, x - prec);
    if (v == 0) {
        r->top = 0;
        return 0;
    }
    return r->top;      /* one higher if rounding carried */
}

static void strip_zeros(char *b, size_t *n)
{
    /* Remove trailing zeros of the fraction (before any exponent), and a bare point. */
    size_t epos = *n;
    for (size_t i = 0; i < *n; i++) {
        if (b[i] == 'e' || b[i] == 'E') {
            epos = i;
            break;
        }
    }
    size_t dot = epos;
    for (size_t i = 0; i < epos; i++) {
        if (b[i] == '.') {
            dot = i;
            break;
        }
    }
    if (dot == epos) {
        return;
    }
    size_t end = epos;
    while (end > dot + 1 && b[end - 1] == '0') {
        end--;
    }
    if (end == dot + 1) {
        end = dot;
    }
    memmove(b + end, b + epos, *n - epos);
    *n -= epos - end;
}

/* %a: hexadecimal floating point. */
static size_t body_a(char *b, double v, int prec, bool upper, bool hash)
{
    const char *set = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    size_t n = 0;
    b[n++] = '0';
    b[n++] = upper ? 'X' : 'x';
    int e = 0;
    uint64_t m = 0;            /* 52 fraction bits */
    int lead = 0;
    if (v != 0) {
        double f = frexp(v, &e);    /* v = f * 2^e, 0.5 <= f < 1 */
        e -= 1;                     /* 1.xxx form */
        double m1 = ldexp(f, 53);   /* 2^52 <= m1 < 2^53 */
        uint64_t mi = (uint64_t)m1;
        lead = 1;
        m = mi & ((1ull << 52) - 1);
        /* Subnormals come out normalized too (0x1p-1074), as on macOS. */
    }
    int nd = 13;
    if (prec >= 0 && prec < 13) {
        /* round to prec hex digits, half to even */
        int drop = (13 - prec) * 4;
        uint64_t half = 1ull << (drop - 1), mask = (1ull << drop) - 1;
        uint64_t rem = m & mask;
        m >>= drop;
        if (rem > half || (rem == half && (m & 1))) {
            m++;
            if (m >> (prec * 4)) {
                m = 0;
                lead++;
            }
        }
        nd = prec;
    }
    b[n++] = set[lead];
    char hex[13];
    for (int i = nd - 1; i >= 0; i--) {
        hex[i] = set[m & 15];
        m >>= 4;
    }
    if (prec < 0) {
        while (nd > 0 && hex[nd - 1] == '0') {
            nd--;
        }
    } else {
        nd = prec;
    }
    if (nd > 0 || hash) {
        b[n++] = '.';
    }
    for (int i = 0; i < nd; i++) {
        b[n++] = i < 13 ? hex[i] : '0';
    }
    b[n++] = upper ? 'P' : 'p';
    b[n++] = e < 0 ? '-' : '+';
    int ae = e < 0 ? -e : e;
    char tmp[6];
    int t = 0;
    do {
        tmp[t++] = (char)('0' + ae % 10);
        ae /= 10;
    } while (ae);
    while (t) {
        b[n++] = tmp[--t];
    }
    return n;
}

static void fmt_float(struct out *o, double v, char conv, int flags, int width, int prec)
{
    bool upper = conv >= 'A' && conv <= 'Z';
    char lc = (char)(upper ? conv + 32 : conv);
    bool hash = flags & F_HASH;
    char prefix[1];
    size_t plen = 0;
    if (signbit(v)) {
        prefix[plen++] = '-';
        v = -v;
    } else if (flags & F_PLUS) {
        prefix[plen++] = '+';
    } else if (flags & F_SPACE) {
        prefix[plen++] = ' ';
    }
    if (isnan(v) || isinf(v)) {
        const char *s = isnan(v) ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        if (isnan(v) && plen && prefix[0] != '-') {
            plen = 0;               /* no "+nan", as on macOS */
        }
        emit(o, flags & ~F_ZERO, width, prefix, plen, s, 3, 0);
        return;
    }
    static char b[480];             /* %.99f of DBL_MAX: 309 + 1 + 99 */
    size_t n = 0;
    if (lc == 'a') {
        n = body_a(b, v, prec, upper, hash);
    } else {
        if (prec < 0) {
            prec = 6;
        }
        if (prec > 99) {
            prec = 99;
        }
        struct rnd r;
        if (lc == 'e') {
            int x = round_e(&r, v, prec);
            n = lay_e(b, &r, x, prec, upper, hash);
        } else if (lc == 'f') {
            round_at(&r, v, -prec);
            n = lay_f(b, sizeof(b), &r, prec, hash);
        } else {    /* g */
            int p = prec == 0 ? 1 : prec;
            int x = round_e(&r, v, p - 1);
            if (p > x && x >= -4) {
                n = lay_f(b, sizeof(b), &r, p - 1 - x, hash);
            } else {
                n = lay_e(b, &r, x, p - 1, upper, hash);
            }
            if (!hash) {
                strip_zeros(b, &n);
            }
        }
    }
    emit(o, flags, width, prefix, plen, b, n, 0);
}

int FMT_NAME(vsnprintf)(char *buf, size_t cap, const char *f, va_list ap)
{
    struct out o = {buf, cap, 0};
    while (*f) {
        if (*f != '%') {
            put(&o, *f++);
            continue;
        }
        f++;
        int flags = 0;
        for (;; f++) {
            if (*f == '-') flags |= F_MINUS;
            else if (*f == '+') flags |= F_PLUS;
            else if (*f == ' ') flags |= F_SPACE;
            else if (*f == '#') flags |= F_HASH;
            else if (*f == '0') flags |= F_ZERO;
            else break;
        }
        int width = 0;
        if (*f == '*') {
            width = va_arg(ap, int);
            if (width < 0) {
                flags |= F_MINUS;
                width = -width;
            }
            f++;
        } else {
            while (*f >= '0' && *f <= '9') {
                width = width * 10 + (*f++ - '0');
            }
        }
        int prec = -1;
        if (*f == '.') {
            f++;
            prec = 0;
            if (*f == '*') {
                prec = va_arg(ap, int);
                if (prec < 0) {
                    prec = -1;
                }
                f++;
            } else {
                while (*f >= '0' && *f <= '9') {
                    prec = prec * 10 + (*f++ - '0');
                }
            }
        }
        if (flags & F_MINUS) {
            flags &= ~F_ZERO;
        }
        if (flags & F_PLUS) {
            flags &= ~F_SPACE;
        }
        enum { L_INT, L_CHAR, L_SHORT, L_LONG, L_LLONG, L_SIZE, L_MAX, L_PTRDIFF, L_LDOUBLE } len = L_INT;
        if (*f == 'h') {
            len = L_SHORT;
            if (*++f == 'h') {
                len = L_CHAR;
                f++;
            }
        } else if (*f == 'l') {
            len = L_LONG;
            if (*++f == 'l') {
                len = L_LLONG;
                f++;
            }
        } else if (*f == 'j') {
            len = L_MAX;
            f++;
        } else if (*f == 'z') {
            len = L_SIZE;
            f++;
        } else if (*f == 't') {
            len = L_PTRDIFF;
            f++;
        } else if (*f == 'L') {
            len = L_LDOUBLE;
            f++;
        }
        char c = *f;
        if (c) {
            f++;
        }
        switch (c) {
        case 'd':
        case 'i': {
            long long v;
            switch (len) {
            case L_CHAR: v = (signed char)va_arg(ap, int); break;
            case L_SHORT: v = (short)va_arg(ap, int); break;
            case L_LONG: v = va_arg(ap, long); break;
            case L_LLONG: v = va_arg(ap, long long); break;
            case L_MAX: v = va_arg(ap, intmax_t); break;
            case L_SIZE: v = (long long)va_arg(ap, size_t); break;
            case L_PTRDIFF: v = va_arg(ap, ptrdiff_t); break;
            default: v = va_arg(ap, int); break;
            }
            unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
            fmt_int(&o, u, v < 0, 10, false, flags, width, prec);
            break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            unsigned long long v;
            switch (len) {
            case L_CHAR: v = (unsigned char)va_arg(ap, unsigned); break;
            case L_SHORT: v = (unsigned short)va_arg(ap, unsigned); break;
            case L_LONG: v = va_arg(ap, unsigned long); break;
            case L_LLONG: v = va_arg(ap, unsigned long long); break;
            case L_MAX: v = va_arg(ap, uintmax_t); break;
            case L_SIZE: v = va_arg(ap, size_t); break;
            case L_PTRDIFF: v = (unsigned long long)va_arg(ap, ptrdiff_t); break;
            default: v = va_arg(ap, unsigned); break;
            }
            int base = c == 'u' ? 10 : c == 'o' ? 8 : 16;
            fmt_int(&o, v, false, base, c == 'X', flags & ~(F_PLUS | F_SPACE), width, prec);
            break;
        }
        case 'p': {
            uintptr_t v = (uintptr_t)va_arg(ap, void *);
            fmt_int(&o, v, false, 16, false, (flags | F_HASH) & ~(F_PLUS | F_SPACE), width, prec);
            break;
        }
        case 'c': {
            char ch = (char)va_arg(ap, int);
            emit(&o, flags & ~F_ZERO, width, "", 0, &ch, 1, 0);
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) {
                s = "(null)";
            }
            size_t n = 0;
            while (s[n] && (prec < 0 || n < (size_t)prec)) {
                n++;
            }
            emit(&o, flags & ~F_ZERO, width, "", 0, s, n, 0);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v = len == L_LDOUBLE ? (double)va_arg(ap, long double) : va_arg(ap, double);
            fmt_float(&o, v, c, flags, width, prec);
            break;
        }
        case '%':
            put(&o, '%');
            break;
        default:
            /* Unsupported (including %n): print it as is. */
            put(&o, '%');
            if (c) {
                put(&o, c);
            }
            break;
        }
    }
    if (cap) {
        buf[o.len < cap ? o.len : cap - 1] = '\0';
    }
    return o.len > INT_MAX ? INT_MAX : (int)o.len;
}

int FMT_NAME(snprintf)(char *buf, size_t cap, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = FMT_NAME(vsnprintf)(buf, cap, f, ap);
    va_end(ap);
    return n;
}

#ifndef FMT_PREFIX
/* Lua and the core only call snprintf, but keep sprintf consistent too. */
int vsprintf(char *buf, const char *f, va_list ap)
{
    return vsnprintf(buf, (size_t)INT_MAX, f, ap);
}

int sprintf(char *buf, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(buf, (size_t)INT_MAX, f, ap);
    va_end(ap);
    return n;
}
#endif
