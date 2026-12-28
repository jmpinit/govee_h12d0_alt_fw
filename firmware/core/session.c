#include "session.h"

#include <string.h>

#include "hal.h"
#include "util.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"

/*
 * Wire format (all integers little-endian), each message framed by a u16
 * length on the stream:
 *
 * M1 C->D  "H12D0" ver(1) mode(1) | client ephemeral X25519 (32)
 * M2 D->C  device ephemeral (32) | AEAD(k_hs_d, ad=h0){ device Ed25519 pub (32) | sig (64) }
 * M3 C->D  AEAD(k_hs_c, ad=h1){ client Ed25519 pub (32) | sig (64) }
 * M4 D->C  AEAD(k_d2c, n=0){ status(1) role(1) mode(1) }
 *
 * h0 = H("h12d0 v1" | M1 | device ephemeral), h1 = H(h0 | M2), h2 = H(h1 | M3)
 * device signs "h12d0 v1 device" | h0, client signs "h12d0 v1 client" | h1
 * k = BLAKE2b-256(key = X25519 shared secret, h | label)
 */

#define VERSION 1
static const char MAGIC[5] = {'H', '1', '2', 'D', '0'};
#define M1_LEN (5 + 1 + 1 + 32)
#define M2_LEN (32 + 32 + 64 + SESSION_TAG)
#define M3_LEN (32 + 64 + SESSION_TAG)

static void hash2(uint8_t out[32], const void *a, size_t an, const void *b, size_t bn)
{
    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 32);
    crypto_blake2b_update(&c, a, an);
    crypto_blake2b_update(&c, b, bn);
    crypto_blake2b_final(&c, out);
}

static void kdf(uint8_t out[32], const uint8_t ss[32], const uint8_t h[32], const char *label)
{
    crypto_blake2b_ctx c;
    crypto_blake2b_keyed_init(&c, 32, ss, 32);
    crypto_blake2b_update(&c, h, 32);
    crypto_blake2b_update(&c, (const uint8_t *)label, strlen(label));
    crypto_blake2b_final(&c, out);
}

static void nonce_of(uint8_t nonce[12], uint64_t n)
{
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) {
        nonce[4 + i] = (uint8_t)(n >> (8 * i));
    }
}

/* RFC 8439 ChaCha20-Poly1305: a fresh Monocypher context per message. */
static void seal(const uint8_t key[32], uint64_t n, const uint8_t *ad, size_t adn,
                 const uint8_t *pt, size_t len, uint8_t *out)
{
    uint8_t nonce[12];
    crypto_aead_ctx c;
    nonce_of(nonce, n);
    crypto_aead_init_ietf(&c, key, nonce);
    crypto_aead_write(&c, out, out + len, ad, adn, pt, len);
    crypto_wipe(&c, sizeof(c));
}

static bool open_(const uint8_t key[32], uint64_t n, const uint8_t *ad, size_t adn,
                  const uint8_t *ct, size_t len, uint8_t *out)
{
    uint8_t nonce[12];
    crypto_aead_ctx c;
    nonce_of(nonce, n);
    crypto_aead_init_ietf(&c, key, nonce);
    int r = crypto_aead_read(&c, out, ct + len, ad, adn, ct, len);
    crypto_wipe(&c, sizeof(c));
    return r == 0;
}

static void send_frame(struct session *s, const uint8_t *body, size_t n)
{
    uint8_t len[2] = {(uint8_t)n, (uint8_t)(n >> 8)};
    hal_chan_send(s->chan, len, 2);
    hal_chan_send(s->chan, body, n);
}

void session_start(struct session *s, int chan)
{
    memset(s, 0, sizeof(*s));
    s->chan = chan;
    s->state = SS_HELLO;
    s->started_us = s->last_rx_us = hal_micros();
}

void session_close(struct session *s)
{
    int chan = s->chan;
    crypto_wipe(s, sizeof(*s));
    s->chan = chan;
    s->state = SS_CLOSED;
}

static bool on_m1(struct session *s, const uint8_t *m, size_t n)
{
    if (n != M1_LEN || memcmp(m, MAGIC, 5) != 0 || m[5] != VERSION || m[6] > SESSION_ENROLL) {
        return false;
    }
    s->mode = m[6];
    const uint8_t *client_eph = m + 7;

    uint8_t eph_sk[32], eph_pk[32];
    lamp_random(eph_sk, 32);
    crypto_x25519_public_key(eph_pk, eph_sk);
    crypto_x25519(s->ss, eph_sk, client_eph);
    crypto_wipe(eph_sk, 32);
    static const uint8_t zero[32];
    if (crypto_verify32(s->ss, zero) == 0) {
        return false;       /* low-order point */
    }

    crypto_blake2b_ctx c;
    crypto_blake2b_init(&c, 32);
    crypto_blake2b_update(&c, (const uint8_t *)"h12d0 v1", 8);
    crypto_blake2b_update(&c, m, n);
    crypto_blake2b_update(&c, eph_pk, 32);
    crypto_blake2b_final(&c, s->h);

    uint8_t k_hs_d[32];
    kdf(k_hs_d, s->ss, s->h, "hs d2c");
    kdf(s->k_hs_c, s->ss, s->h, "hs c2d");

    uint8_t signed_msg[15 + 32];
    memcpy(signed_msg, "h12d0 v1 device", 15);
    memcpy(signed_msg + 15, s->h, 32);
    uint8_t pt[32 + 64];
    memcpy(pt, lamp_identity_pk, 32);
    crypto_ed25519_sign(pt + 32, lamp_identity_sk, signed_msg, sizeof(signed_msg));

    uint8_t m2[M2_LEN];
    memcpy(m2, eph_pk, 32);
    seal(k_hs_d, 0, s->h, 32, pt, sizeof(pt), m2 + 32);
    crypto_wipe(k_hs_d, 32);
    hash2(s->h, s->h, 32, m2, sizeof(m2));
    send_frame(s, m2, sizeof(m2));
    s->state = SS_AUTH;
    return true;
}

static bool on_m3(struct session *s, const uint8_t *m, size_t n)
{
    uint8_t pt[32 + 64];
    if (n != M3_LEN || !open_(s->k_hs_c, 0, s->h, 32, m, sizeof(pt), pt)) {
        return false;
    }
    uint8_t signed_msg[15 + 32];
    memcpy(signed_msg, "h12d0 v1 client", 15);
    memcpy(signed_msg + 15, s->h, 32);
    if (crypto_ed25519_check(pt + 32, pt, signed_msg, sizeof(signed_msg)) != 0) {
        return false;
    }
    memcpy(s->client_pub, pt, 32);
    hash2(s->h, s->h, 32, m, n);
    kdf(s->k_rx, s->ss, s->h, "c2d");
    kdf(s->k_tx, s->ss, s->h, "d2c");
    kdf(s->sas, s->ss, s->h, "sas");
    crypto_wipe(s->k_hs_c, 32);

    uint8_t status = HS_OK;
    if (s->mode == SESSION_ENROLL) {
        if (lamp_enroll_allowed()) {
            s->role = ROLE_ADMIN;
        } else {
            status = HS_NO_ENROLL;
        }
    } else {
        s->role = lamp_lookup_key(s->client_pub);
        if (s->role == ROLE_NONE) {
            status = HS_UNKNOWN_KEY;
        }
    }
    uint8_t m4pt[3] = {status, s->role, s->mode};
    uint8_t m4[3 + SESSION_TAG];
    seal(s->k_tx, s->n_tx++, NULL, 0, m4pt, 3, m4);
    send_frame(s, m4, sizeof(m4));
    if (status != HS_OK) {
        const uint8_t *k = s->client_pub;
        log_printf("session %d: refused %s key %02x%02x%02x%02x…", s->chan,
                   status == HS_UNKNOWN_KEY ? "unknown" : "enrollment by", k[0], k[1], k[2], k[3]);
        return false;
    }
    s->state = SS_OPEN;
    lamp_session_opened(s);
    return true;
}

static bool on_data(struct session *s, const uint8_t *m, size_t n)
{
    static uint8_t pt[SESSION_MAX_MSG];
    if (n < SESSION_TAG || n > SESSION_MAX_FRAME) {
        return false;
    }
    size_t len = n - SESSION_TAG;
    if (!open_(s->k_rx, s->n_rx, NULL, 0, m, len, pt)) {
        return false;
    }
    s->n_rx++;
    lamp_session_message(s, pt, len);
    crypto_wipe(pt, len);
    return s->state == SS_OPEN;
}

bool session_rx(struct session *s, const uint8_t *data, size_t n)
{
    while (n && s->state != SS_CLOSED) {
        if (s->have < 2) {
            s->buf[s->have++] = *data++;
            n--;
            if (s->have == 2) {
                s->want = s->buf[0] | s->buf[1] << 8;
                if (s->want == 0 || s->want > SESSION_MAX_FRAME) {
                    session_close(s);
                    break;
                }
            }
            continue;
        }
        size_t take = s->want - (s->have - 2);
        if (take > n) {
            take = n;
        }
        memcpy(s->buf + s->have, data, take);
        s->have += take;
        data += take;
        n -= take;
        if (s->have - 2 < s->want) {
            continue;
        }
        s->last_rx_us = hal_micros();
        bool ok;
        switch (s->state) {
        case SS_HELLO:
            ok = on_m1(s, s->buf + 2, s->want);
            break;
        case SS_AUTH:
            ok = on_m3(s, s->buf + 2, s->want);
            break;
        default:
            ok = on_data(s, s->buf + 2, s->want);
            break;
        }
        s->have = 0;
        if (!ok) {
            session_close(s);
        }
    }
    return s->state != SS_CLOSED;
}

bool session_send(struct session *s, const void *msg, size_t n)
{
    static uint8_t out[SESSION_MAX_FRAME];
    if (s->state != SS_OPEN || n > SESSION_MAX_MSG) {
        return false;
    }
    seal(s->k_tx, s->n_tx++, NULL, 0, msg, n, out);
    send_frame(s, out, n + SESSION_TAG);
    return true;
}
