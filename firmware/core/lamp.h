#ifndef LAMP_H
#define LAMP_H

/*
 * The portable lamp core (docs/lamp-firmware.md). The platform calls these;
 * the core calls back through hal.h.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LAMP_FW_VERSION "0.2.0"
#define LAMP_TCP_CHANNELS 4
#define LAMP_CHANNELS (1 + LAMP_TCP_CHANNELS)
#define LAMP_CHAN_BLE 0
#define LAMP_TCP_PORT 4242

enum wifi_state { WIFI_OFF, WIFI_JOINING, WIFI_CONNECTED, WIFI_FAILED };

/* Physical device state exposed to lighting programs and status clients. */
struct lamp_state {
    enum wifi_state wifi;
    bool provisioned, provisioning, wifi_configured, time_valid, preview;
};

struct lamp_state lamp_get_state(void);
const char *lamp_phase_name(struct lamp_state state);
const char *lamp_wifi_state_name(enum wifi_state state);

void lamp_init(void);
void lamp_poll(void);

void lamp_chan_open(int chan);
void lamp_chan_data(int chan, const uint8_t *data, size_t n);
void lamp_chan_closed(int chan);

void lamp_wifi_status(enum wifi_state state, uint32_t ip, int rssi);
void lamp_time(int64_t utc_ms);             /* SNTP */
void lamp_entropy(const void *data, size_t n);

#endif
