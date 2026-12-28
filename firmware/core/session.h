#ifndef LAMP_SESSION_H
#define LAMP_SESSION_H

/*
 * Secure channel between a client and the lamp (docs/secure-protocol.md).
 * Transport-agnostic: feed it the raw bytes of a stream (TCP or BLE) and it
 * calls back with authenticated, decrypted messages.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SESSION_MAX_MSG 2048u               /* plaintext bytes per message */
#define SESSION_TAG 16u
#define SESSION_MAX_FRAME (SESSION_MAX_MSG + SESSION_TAG)

enum session_mode { SESSION_AUTH = 0, SESSION_ENROLL = 1 };
enum role { ROLE_NONE = 0, ROLE_ADMIN = 1, ROLE_INPUT = 2 };
enum session_state { SS_HELLO, SS_AUTH, SS_OPEN, SS_CLOSED };

/* Handshake result codes sent in the final handshake message. */
enum { HS_OK = 0, HS_UNKNOWN_KEY = 1, HS_NO_ENROLL = 2 };

struct session {
    int chan;
    uint8_t state;
    uint8_t mode;
    uint8_t role;
    uint8_t client_pub[32];
    uint8_t sas[32];                /* short authentication string source (enroll) */
    uint64_t started_us, last_rx_us;

    /* private */
    uint8_t ss[32];
    uint8_t h[32];
    uint8_t k_hs_c[32];
    uint8_t k_rx[32], k_tx[32];
    uint64_t n_rx, n_tx;
    uint16_t want;
    uint16_t have;
    uint8_t buf[2 + SESSION_MAX_FRAME];
};

/* Provided by the lamp core. */
extern uint8_t lamp_identity_sk[64];       /* Ed25519 seed || public key */
extern uint8_t lamp_identity_pk[32];
enum role lamp_lookup_key(const uint8_t pub[32]);
bool lamp_enroll_allowed(void);
void lamp_random(uint8_t *buf, size_t n);   /* from the seeded entropy pool */
void lamp_session_opened(struct session *s);
void lamp_session_message(struct session *s, const uint8_t *msg, size_t n);

void session_start(struct session *s, int chan);

/* Feed transport bytes. Returns false once the session is closed. */
bool session_rx(struct session *s, const uint8_t *data, size_t n);

/* Encrypt and send one message (≤ SESSION_MAX_MSG). */
bool session_send(struct session *s, const void *msg, size_t n);

/* Wipe keys. Doesn't touch the transport. */
void session_close(struct session *s);

#endif
