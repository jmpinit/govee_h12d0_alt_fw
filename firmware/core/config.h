#ifndef LAMP_CONFIG_H
#define LAMP_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_MAX_KEYS 16

struct auth_key {
    uint8_t role;               /* enum role */
    uint8_t pub[32];            /* Ed25519 */
    char comment[48];
};

struct config {
    bool provisioned;
    uint8_t identity_seed[32];  /* Ed25519 seed of the device identity */
    char name[32];              /* mDNS host name and BLE name */
    char ssid[33];
    char psk[65];
    bool has_location;
    double lat, lon;
    char tz[64];                /* POSIX TZ string, e.g. "PST8PDT,M3.2.0,M11.1.0" */
    float max_level;            /* global output cap, 0..1 */
    bool ble_always;            /* keep BLE advertising once provisioned */
    uint8_t nkeys;
    struct auth_key keys[CONFIG_MAX_KEYS];
};

void config_defaults(struct config *c);

/* Serialise to TLV. Returns the length, 0 if it doesn't fit. */
size_t config_encode(const struct config *c, uint8_t *out, size_t cap);
bool config_decode(struct config *c, const uint8_t *in, size_t n);

/* Returns the key's index or -1. */
int config_find_key(const struct config *c, const uint8_t pub[32]);
bool config_add_key(struct config *c, uint8_t role, const uint8_t pub[32], const char *comment);
unsigned config_admin_count(const struct config *c);

#endif
