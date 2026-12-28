/*
 * The lamp core: configuration, sessions and their commands, provisioning,
 * Wi-Fi policy and the program's lifecycle (docs/lamp-firmware.md).
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "codec.h"
#include "config.h"
#include "engine.h"
#include "hal.h"
#include "lamp.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "proto.h"
#include "session.h"
#include "store.h"
#include "util.h"
#include "vm.h"

#include "sunrise_lua.h"

#define BUILTIN_NAME "sunrise"
#define HANDSHAKE_TIMEOUT_US (10u * 1000000u)
#define IDLE_TIMEOUT_US (15ull * 60u * 1000000u)
#define STABLE_BOOT_US (3u * 1000000u)
#define FACTORY_RESET_BOOTS 5
#define PROV_JOIN_TIMEOUT_US (40u * 1000000u)
#define WIFI_FALLBACK_TIMEOUT_US (60u * 1000000u)
#define WIFI_STATUS_TIMEOUT_US (45u * 1000000u)
#define PARAMS_SAVE_DELAY_US (2u * 1000000u)
#define LOGS_PER_REPLY 12

uint8_t lamp_identity_sk[64];
uint8_t lamp_identity_pk[32];

static struct config cfg;

static struct session sessions[LAMP_CHANNELS];
static bool chan_open[LAMP_CHANNELS];

/* The running program's source (name record + source), and an upload in progress. */
static uint8_t prog_buf[STORE_PROGRAM_MAX];
static size_t prog_len;
static uint8_t upload_buf[STORE_PROGRAM_MAX];
static struct {
    struct session *owner;
    size_t total, received, hdr;
} upload;
static uint8_t params_buf[STORE_PARAMS_MAX];
static long params_len;
static uint64_t params_save_at;

static struct {
    enum wifi_state state;
    uint32_t ip;
    int rssi;
    uint64_t status_deadline;
    /* A WIFI_SET that hasn't proven itself yet; revert to cfg's on failure. */
    bool trial;
    char trial_ssid[33], trial_psk[65];
    uint64_t trial_deadline;
} wifi;

/* Provisioning: the enrolling session and the config it will commit. */
static struct {
    struct session *s;
    struct config pending;
    bool joining;
    uint64_t deadline;
} prov;

static float sas_colors[ZONE_COUNT][CHANNELS];
static bool sas_shown;
static uint64_t ble_policy_at;
static bool boot_stable_marked;
static uint64_t boot_us;

struct lamp_state lamp_get_state(void)
{
    return (struct lamp_state){
        .wifi = wifi.state,
        .provisioned = cfg.provisioned,
        .provisioning = !cfg.provisioned && prov.s != NULL,
        .wifi_configured = cfg.ssid[0] || wifi.trial || (prov.joining && prov.pending.ssid[0]),
        .time_valid = clock_valid(),
        .preview = ptime_previewing(),
    };
}

const char *lamp_phase_name(struct lamp_state state)
{
    if (!state.provisioned) {
        return state.provisioning ? "provisioning" : "setup";
    }
    if (state.wifi == WIFI_JOINING) {
        return "wifi_joining";
    }
    if (state.wifi == WIFI_FAILED) {
        return "wifi_failed";
    }
    return state.time_valid ? "ready" : "waiting_time";
}

/* ---- helpers ---- */

static void derive_identity(void)
{
    uint8_t seed[32];
    memcpy(seed, cfg.identity_seed, 32);
    crypto_ed25519_key_pair(lamp_identity_sk, lamp_identity_pk, seed);   /* wipes seed */
}

static void default_name(char *out, size_t cap)
{
    snprintf(out, cap, "h12d0-%02x%02x", lamp_identity_pk[0], lamp_identity_pk[1]);
}

static void apply_tz(void)
{
    setenv("TZ", cfg.tz[0] ? cfg.tz : "UTC0", 1);
    tzset();
}

static bool save_config(void)
{
    static uint8_t buf[STORE_CONFIG_MAX];
    size_t n = config_encode(&cfg, buf, sizeof(buf));
    bool ok = n && store_write(STORE_CONFIG, buf, n);
    crypto_wipe(buf, sizeof(buf));
    if (!ok) {
        log_printf("config: write failed");
    }
    return ok;
}

static bool ble_wanted(void)
{
    return !cfg.provisioned || cfg.ble_always || !cfg.ssid[0] || wifi.state != WIFI_CONNECTED;
}

static void ble_policy(void)
{
    if (!ble_wanted()) {
        hal_ble_advertise(NULL);
    } else {
        hal_ble_advertise(cfg.provisioned ? cfg.name : "H12D0-setup");
    }
}

bool lamp_location(double *lat, double *lon)
{
    if (!cfg.has_location) {
        return false;
    }
    *lat = cfg.lat;
    *lon = cfg.lon;
    return true;
}

enum role lamp_lookup_key(const uint8_t pub[32])
{
    int i = config_find_key(&cfg, pub);
    return i < 0 ? ROLE_NONE : (enum role)cfg.keys[i].role;
}

bool lamp_enroll_allowed(void)
{
    return !cfg.provisioned && !prov.s;
}

/* ---- program lifecycle ---- */

static void start_builtin(void)
{
    vm_start((const char *)sunrise_lua, sizeof(sunrise_lua), BUILTIN_NAME, true,
             params_len > 0 ? params_buf : NULL, params_len > 0 ? (size_t)params_len : 0);
}

/* A program record is a str8 name followed by the source; no source means the built-in. */
static void start_stored(void)
{
    long n = store_read(STORE_PROGRAM, prog_buf, sizeof(prog_buf));
    if (n <= 0 || prog_buf[0] + 1 > n) {
        start_builtin();
        return;
    }
    prog_len = (size_t)n;
    size_t nl = prog_buf[0];
    char name[32];
    memcpy(name, prog_buf + 1, nl < 31 ? nl : 31);
    name[nl < 31 ? nl : 31] = 0;
    if ((size_t)n == 1 + nl) {
        start_builtin();
        return;
    }
    vm_start((const char *)prog_buf + 1 + nl, (size_t)n - 1 - nl, name, false,
             params_len > 0 ? params_buf : NULL, params_len > 0 ? (size_t)params_len : 0);
}

void lamp_params_changed(void)
{
    params_save_at = hal_micros() + PARAMS_SAVE_DELAY_US;
}

static void save_params(void)
{
    size_t n = vm_params_encode(params_buf, sizeof(params_buf));
    if (n && store_write(STORE_PARAMS, params_buf, n)) {
        params_len = (long)n;
    } else {
        log_printf("params: write failed");
    }
}

void lamp_program_failed(void)
{
    if (!vm_builtin()) {
        start_builtin();
    }
}

/* ---- Wi-Fi ---- */

static void wifi_join_cfg(void)
{
    wifi.ip = 0;
    wifi.rssi = 0;
    if (cfg.ssid[0]) {
        wifi.state = WIFI_JOINING;
        wifi.status_deadline = hal_micros() + WIFI_STATUS_TIMEOUT_US;
        hal_wifi_join(cfg.ssid, cfg.psk);
    } else {
        wifi.state = WIFI_OFF;
        wifi.status_deadline = 0;
        hal_wifi_join("", "");
    }
    ble_policy_at = hal_micros() + 1000000u;
}

static void prov_event(uint8_t ev, const char *text)
{
    if (!prov.s || prov.s->state != SS_OPEN) {
        return;
    }
    uint8_t buf[128];
    struct wr w;
    wr_init(&w, buf, sizeof(buf));
    wr_u8(&w, EVENT);
    wr_u8(&w, EVENT_PROV);
    wr_u8(&w, ev);
    wr_v_str(&w, text);
    session_send(prov.s, buf, w.pos);
}

static void prov_commit(void)
{
    prov.pending.provisioned = true;
    struct config old = cfg;
    cfg = prov.pending;
    if (!save_config()) {
        cfg = old;
        prov_event(PROV_FAILED, "could not save the configuration");
        return;
    }
    apply_tz();
    engine_set_max_level(cfg.max_level);
    hal_wifi_set_name(cfg.name);
    prov.joining = false;
    engine_override(NULL);
    sas_shown = false;
    log_printf("provisioned as %s", cfg.name);
    prov_event(PROV_DONE, cfg.name);
    /* Give the client time to read the result before BLE advertising changes. */
    ble_policy_at = hal_micros() + 3000000u;
    start_stored();
}

static void ip_string(uint32_t ip, char *out, size_t cap)
{
    snprintf(out, cap, "%u.%u.%u.%u", (unsigned)(ip & 0xFF), (unsigned)(ip >> 8 & 0xFF),
             (unsigned)(ip >> 16 & 0xFF), (unsigned)(ip >> 24));
}

void lamp_wifi_status(enum wifi_state state, uint32_t ip, int rssi)
{
    if (state < WIFI_OFF || state > WIFI_FAILED) {
        log_printf("wifi: invalid status %d", state);
        return;
    }
    enum wifi_state was = wifi.state;
    wifi.state = state;
    wifi.ip = ip;
    wifi.rssi = rssi;
    wifi.status_deadline = state == WIFI_JOINING ? hal_micros() + WIFI_STATUS_TIMEOUT_US : 0;
    if ((was == WIFI_CONNECTED) != (state == WIFI_CONNECTED)) {
        ble_policy_at = hal_micros() + (state == WIFI_CONNECTED ? 3000000u : 1u);
    }
    if (state != was) {
        char ips[16];
        ip_string(ip, ips, sizeof(ips));
        log_printf("wifi: %s%s%s", state == WIFI_CONNECTED ? "connected " : state == WIFI_JOINING ? "joining" : state == WIFI_FAILED ? "failed" : "off",
                   state == WIFI_CONNECTED ? ips : "", "");
    }
    if (prov.joining) {
        if (state == WIFI_CONNECTED) {
            char ips[16];
            ip_string(ip, ips, sizeof(ips));
            prov_event(PROV_CONNECTED, ips);
            prov_commit();
        } else if (state == WIFI_FAILED) {
            prov.joining = false;
            prov_event(PROV_FAILED, "could not join the network");
            hal_wifi_join("", "");
        }
    }
    if (wifi.trial) {
        if (state == WIFI_CONNECTED) {
            wifi.trial = false;
            strcpy(cfg.ssid, wifi.trial_ssid);
            strcpy(cfg.psk, wifi.trial_psk);
            save_config();
            log_printf("wifi: new network saved");
        } else if (state == WIFI_FAILED) {
            wifi.trial = false;
            log_printf("wifi: new network failed, reverting");
            wifi_join_cfg();
        }
    }
}

void lamp_time(int64_t utc_ms)
{
    bool was = clock_valid();
    clock_set_utc(utc_ms, CLOCK_NTP);
    if (!was && clock_valid() && !ptime_previewing()) {
        vm_time_changed();
    }
}

void lamp_entropy(const void *data, size_t n)
{
    entropy_add(data, n);
}

/* ---- SAS and setup indication ---- */

/* Palette for the short authentication string; the client shows the same. */
static const float sas_palette[6][CHANNELS] = {
    {1, 0, 0, 0, 0},        /* red */
    {0, 1, 0, 0, 0},        /* green */
    {0, 0, 1, 0, 0},        /* blue */
    {1, 0.6f, 0, 0, 0},     /* yellow */
    {0, 0, 0, 1, 0},        /* white */
    {1, 0, 1, 0, 0},        /* magenta */
};
#define SAS_DIGITS 5

/*
 * Show the SAS on the outer ring: five segments of four zones, clockwise from
 * the top. Everything else stays dark.
 */
static void show_sas(const uint8_t sas[32])
{
    memset(sas_colors, 0, sizeof(sas_colors));
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        if (zones[z].chain != 1) {
            continue;
        }
        float rel = fmodf(zones[z].angle - 270.0f + 36.0f + 720.0f, 360.0f);  /* 0 at segment 0's start */
        unsigned seg = (unsigned)(rel / 72.0f) % SAS_DIGITS;
        memcpy(sas_colors[z], sas_palette[sas[seg] % 6], sizeof(sas_colors[z]));
    }
    engine_override(sas_colors);
    sas_shown = true;
}

/* ---- sessions ---- */

void lamp_session_opened(struct session *s)
{
    static const char *const roles[] = {"none", "admin", "input"};
    uint8_t *k = s->client_pub;
    log_printf("session %d: %s %s key %02x%02x%02x%02x…", s->chan, s->mode == SESSION_ENROLL ? "enroll" : "auth",
               roles[s->role], k[0], k[1], k[2], k[3]);
    if (s->mode == SESSION_ENROLL) {
        prov.s = s;
        prov.joining = false;
        prov.pending = cfg;
        prov.pending.nkeys = 0;
        config_add_key(&prov.pending, ROLE_ADMIN, s->client_pub, "enrolled");
        if (!prov.pending.name[0]) {
            default_name(prov.pending.name, sizeof(prov.pending.name));
        }
        show_sas(s->sas);
    }
}

static void session_ended(struct session *s)
{
    if (prov.s == s) {
        prov.s = NULL;
        if (prov.joining) {
            hal_wifi_join("", "");
        }
        prov.joining = false;
        if (sas_shown) {
            engine_override(NULL);
            sas_shown = false;
        }
    }
    if (upload.owner == s) {
        upload.owner = NULL;
    }
}

void lamp_chan_open(int chan)
{
    if (chan < 0 || chan >= LAMP_CHANNELS) {
        return;
    }
    if (chan_open[chan]) {
        session_ended(&sessions[chan]);
    }
    chan_open[chan] = true;
    session_start(&sessions[chan], chan);
}

void lamp_chan_closed(int chan)
{
    if (chan < 0 || chan >= LAMP_CHANNELS || !chan_open[chan]) {
        return;
    }
    session_ended(&sessions[chan]);
    session_close(&sessions[chan]);
    chan_open[chan] = false;
}

void lamp_chan_data(int chan, const uint8_t *data, size_t n)
{
    if (chan < 0 || chan >= LAMP_CHANNELS || !chan_open[chan]) {
        return;
    }
    struct session *s = &sessions[chan];
    if (!session_rx(s, data, n)) {
        session_ended(s);
        chan_open[chan] = false;
        hal_chan_close(chan);
    }
}

/* ---- command replies ---- */

static uint8_t reply_buf[SESSION_MAX_MSG];

static void reply_begin(struct wr *w, uint8_t op, uint8_t status)
{
    wr_init(w, reply_buf, sizeof(reply_buf));
    wr_u8(w, op | RESPONSE);
    wr_u8(w, status);
}

static void reply_send(struct session *s, struct wr *w)
{
    if (w->err) {
        reply_begin(w, reply_buf[0] & 0x7F, ST_FAILED);
        wr_v_str(w, "reply too large");
    }
    session_send(s, reply_buf, w->pos);
}

static void reply_status(struct session *s, uint8_t op, uint8_t status, const char *msg)
{
    struct wr w;
    reply_begin(&w, op, status);
    if (msg) {
        wr_v_str(&w, msg);
    }
    reply_send(s, &w);
}

static void map_str(struct wr *w, const char *k, const char *v)
{
    wr_str8(w, k);
    wr_v_str(w, v);
}

static void map_int(struct wr *w, const char *k, int64_t v)
{
    wr_str8(w, k);
    wr_v_int(w, v);
}

static void map_num(struct wr *w, const char *k, double v)
{
    wr_str8(w, k);
    wr_v_num(w, v);
}

static void map_bool(struct wr *w, const char *k, bool v)
{
    wr_str8(w, k);
    wr_v_bool(w, v);
}

const char *lamp_wifi_state_name(enum wifi_state s)
{
    static const char *const names[] = {"off", "joining", "connected", "failed"};
    return names[s];
}

static void cmd_status(struct session *s)
{
    static const char *const roles[] = {"none", "admin", "input"};
    static const char *const states[] = {"stopped", "running", "faulted"};
    static const char *const sources[] = {"none", "ntp", "admin"};
    struct wr w;
    reply_begin(&w, OP_STATUS, ST_OK);
    wr_u8(&w, 21);
    map_str(&w, "fw", LAMP_FW_VERSION);
    map_str(&w, "name", cfg.name);
    map_bool(&w, "provisioned", cfg.provisioned);
    map_bool(&w, "time_valid", clock_valid());
    map_int(&w, "utc_ms", clock_valid() ? clock_utc_ms() : 0);
    map_str(&w, "time_source", sources[clock_source()]);
    map_int(&w, "uptime_ms", (int64_t)((hal_micros() - boot_us) / 1000));
    map_str(&w, "wifi", lamp_wifi_state_name(wifi.state));
    map_str(&w, "phase", lamp_phase_name(lamp_get_state()));
    char ips[16];
    ip_string(wifi.ip, ips, sizeof(ips));
    map_str(&w, "ip", ips);
    map_int(&w, "rssi", wifi.rssi);
    map_str(&w, "program", vm_name());
    map_bool(&w, "builtin", vm_builtin());
    map_str(&w, "program_state", states[vm_status()]);
    map_str(&w, "program_error", vm_status() == VM_FAULTED ? vm_error() : "");
    map_int(&w, "faults", vm_fault_count());
    map_int(&w, "lua_mem", (int64_t)vm_mem_used());
    map_num(&w, "max_level", cfg.max_level);
    map_bool(&w, "preview", ptime_previewing());
    map_str(&w, "role", roles[s->role]);
    map_num(&w, "power_scale", engine_power_scale);
    reply_send(s, &w);
}

static void cmd_settings_get(struct session *s)
{
    struct wr w;
    reply_begin(&w, OP_SETTINGS_GET, ST_OK);
    wr_u8(&w, 7);
    map_str(&w, "name", cfg.name);
    wr_str8(&w, "lat");
    cfg.has_location ? wr_v_num(&w, cfg.lat) : wr_v_nil(&w);
    wr_str8(&w, "lon");
    cfg.has_location ? wr_v_num(&w, cfg.lon) : wr_v_nil(&w);
    map_str(&w, "tz", cfg.tz);
    map_num(&w, "max_level", cfg.max_level);
    map_bool(&w, "ble_always", cfg.ble_always);
    map_str(&w, "ssid", cfg.ssid);
    reply_send(s, &w);
}

static bool valid_hostname(const char *s, size_t n)
{
    if (n == 0 || n > 31 || s[0] == '-' || s[n - 1] == '-') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool valid_tz(const char *s, size_t n)
{
    if (n == 0 || n > 63) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (s[i] < 0x20 || s[i] > 0x7E) {
            return false;
        }
    }
    return true;
}

static bool num_of(const struct value *v, double *out)
{
    if (v->type == V_INT) {
        *out = (double)v->i;
    } else if (v->type == V_NUM) {
        *out = v->n;
    } else {
        return false;
    }
    return isfinite(*out);
}

/*
 * Apply a settings map to c. Shared by SETTINGS_SET and PROV_APPLY. Returns
 * NULL or an error. `prov_ok` admits the provisioning-only keys.
 */
static const char *apply_settings(struct config *c, struct rd *r, bool prov_ok, int64_t *time_ms)
{
    static char err[64];
    unsigned count = rd_u8(r);
    double lat = c->lat, lon = c->lon;
    bool has_loc = c->has_location, loc_set = false;
    for (unsigned i = 0; i < count; i++) {
        char key[24];
        struct value v = {0};
        if (!rd_str8(r, key, sizeof(key)) || !rd_value(r, &v)) {
            return "malformed map";
        }
        double d;
        if (strcmp(key, "name") == 0) {
            if (v.type != V_STR || !valid_hostname(v.s, v.len)) {
                return "name: 1-31 of a-z 0-9 -";
            }
            memcpy(c->name, v.s, v.len);
            c->name[v.len] = 0;
        } else if (strcmp(key, "lat") == 0 || strcmp(key, "lon") == 0) {
            loc_set = true;
            if (v.type == V_NIL) {
                has_loc = false;
            } else if (!num_of(&v, &d)) {
                return "lat/lon must be numbers";
            } else {
                has_loc = true;
                *(key[1] == 'a' ? &lat : &lon) = d;
            }
        } else if (strcmp(key, "tz") == 0) {
            if (v.type != V_STR || !valid_tz(v.s, v.len)) {
                return "tz: a POSIX TZ string";
            }
            memcpy(c->tz, v.s, v.len);
            c->tz[v.len] = 0;
        } else if (strcmp(key, "max_level") == 0) {
            if (!num_of(&v, &d) || d < 0 || d > 1) {
                return "max_level: 0..1";
            }
            c->max_level = (float)d;
        } else if (strcmp(key, "ble_always") == 0) {
            if (v.type != V_TRUE && v.type != V_FALSE) {
                return "ble_always: true or false";
            }
            c->ble_always = v.type == V_TRUE;
        } else if (prov_ok && (strcmp(key, "ssid") == 0 || strcmp(key, "psk") == 0)) {
            bool ssid = key[0] == 's' && key[1] == 's';
            size_t cap = ssid ? sizeof(c->ssid) : sizeof(c->psk);
            if (v.type != V_STR || v.len >= cap) {
                return ssid ? "ssid: up to 32 bytes" : "psk: up to 64 bytes";
            }
            char *dst = ssid ? c->ssid : c->psk;
            memcpy(dst, v.s, v.len);
            dst[v.len] = 0;
        } else if (prov_ok && strcmp(key, "time_ms") == 0) {
            if (v.type != V_INT) {
                return "time_ms: integer";
            }
            *time_ms = v.i;
        } else {
            snprintf(err, sizeof(err), "unknown setting '%s'", key);
            return err;
        }
    }
    if (loc_set && has_loc) {
        if (!(lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180)) {
            return "lat/lon out of range";
        }
    }
    c->lat = lat;
    c->lon = lon;
    c->has_location = has_loc;
    return r->err ? "malformed map" : NULL;
}

static void cmd_settings_set(struct session *s, struct rd *r)
{
    struct config c = cfg;
    int64_t t = 0;
    const char *e = apply_settings(&c, r, false, &t);
    if (e) {
        reply_status(s, OP_SETTINGS_SET, ST_BAD_REQUEST, e);
        return;
    }
    bool name_changed = strcmp(c.name, cfg.name) != 0;
    bool ble_changed = c.ble_always != cfg.ble_always;
    struct config old = cfg;
    cfg = c;
    if (!save_config()) {
        cfg = old;
        reply_status(s, OP_SETTINGS_SET, ST_FAILED, "flash write failed");
        return;
    }
    apply_tz();
    engine_set_max_level(cfg.max_level);
    if (name_changed) {
        hal_wifi_set_name(cfg.name);
    }
    if (name_changed || ble_changed) {
        ble_policy_at = hal_micros() + 1000000u;
    }
    vm_time_changed();      /* location or time zone may have changed */
    reply_status(s, OP_SETTINGS_SET, ST_OK, NULL);
}

static void cmd_keys_list(struct session *s)
{
    struct wr w;
    reply_begin(&w, OP_KEYS_LIST, ST_OK);
    wr_u8(&w, cfg.nkeys);
    for (unsigned i = 0; i < cfg.nkeys; i++) {
        wr_u8(&w, cfg.keys[i].role);
        wr_bytes(&w, cfg.keys[i].pub, 32);
        wr_str8(&w, cfg.keys[i].comment);
    }
    reply_send(s, &w);
}

static void cmd_keys_add(struct session *s, struct rd *r)
{
    uint8_t role = rd_u8(r);
    const uint8_t *pub = rd_bytes(r, 32);
    char comment[48];
    rd_str8(r, comment, sizeof(comment));
    if (r->err || (role != ROLE_ADMIN && role != ROLE_INPUT)) {
        reply_status(s, OP_KEYS_ADD, ST_BAD_REQUEST, "role, key, comment");
        return;
    }
    int i = config_find_key(&cfg, pub);
    if (i >= 0 && cfg.keys[i].role == ROLE_ADMIN && role != ROLE_ADMIN && config_admin_count(&cfg) == 1) {
        reply_status(s, OP_KEYS_ADD, ST_FAILED, "would remove the last admin key");
        return;
    }
    struct config old = cfg;
    if (!config_add_key(&cfg, role, pub, comment)) {
        reply_status(s, OP_KEYS_ADD, ST_FAILED, "key list full");
        return;
    }
    if (!save_config()) {
        cfg = old;
        reply_status(s, OP_KEYS_ADD, ST_FAILED, "flash write failed");
        return;
    }
    reply_status(s, OP_KEYS_ADD, ST_OK, NULL);
}

static void cmd_keys_remove(struct session *s, struct rd *r)
{
    const uint8_t *pub = rd_bytes(r, 32);
    int i = r->err ? -1 : config_find_key(&cfg, pub);
    if (i < 0) {
        reply_status(s, OP_KEYS_REMOVE, ST_NOT_FOUND, "no such key");
        return;
    }
    if (cfg.keys[i].role == ROLE_ADMIN && config_admin_count(&cfg) == 1) {
        reply_status(s, OP_KEYS_REMOVE, ST_FAILED, "can't remove the last admin key");
        return;
    }
    struct config old = cfg;
    memmove(&cfg.keys[i], &cfg.keys[i + 1], (cfg.nkeys - i - 1) * sizeof(cfg.keys[0]));
    cfg.nkeys--;
    if (!save_config()) {
        cfg = old;
        reply_status(s, OP_KEYS_REMOVE, ST_FAILED, "flash write failed");
        return;
    }
    reply_status(s, OP_KEYS_REMOVE, ST_OK, NULL);
    /* Drop open sessions of the removed key. */
    for (int c = 0; c < LAMP_CHANNELS; c++) {
        if (chan_open[c] && sessions[c].state == SS_OPEN && memcmp(sessions[c].client_pub, pub, 32) == 0 &&
            &sessions[c] != s) {
            lamp_chan_closed(c);
            hal_chan_close(c);
        }
    }
}

static void cmd_wifi_set(struct session *s, struct rd *r)
{
    char ssid[33], psk[65];
    if (!rd_str8(r, ssid, sizeof(ssid)) || !rd_str8(r, psk, sizeof(psk))) {
        reply_status(s, OP_WIFI_SET, ST_BAD_REQUEST, "ssid (≤32), psk (≤64)");
        return;
    }
    if (!ssid[0]) {
        /* Leave Wi-Fi: BLE takes over as the only transport. */
        cfg.ssid[0] = cfg.psk[0] = 0;
        save_config();
        reply_status(s, OP_WIFI_SET, ST_OK, NULL);
        wifi_join_cfg();
        ble_policy_at = hal_micros() + 1000000u;
        return;
    }
    reply_status(s, OP_WIFI_SET, ST_OK, NULL);
    if (!cfg.ssid[0]) {
        /* Nothing to fall back to. */
        strcpy(cfg.ssid, ssid);
        strcpy(cfg.psk, psk);
        save_config();
        wifi_join_cfg();
        return;
    }
    wifi.trial = true;
    strcpy(wifi.trial_ssid, ssid);
    strcpy(wifi.trial_psk, psk);
    wifi.trial_deadline = hal_micros() + WIFI_FALLBACK_TIMEOUT_US;
    wifi.state = WIFI_JOINING;
    wifi.ip = 0;
    wifi.rssi = 0;
    wifi.status_deadline = hal_micros() + WIFI_STATUS_TIMEOUT_US;
    ble_policy_at = hal_micros() + 1u;
    hal_wifi_join(ssid, psk);
}

static void cmd_logs(struct session *s, struct rd *r)
{
    uint32_t since = rd_u32(r);
    const struct log_entry *e[LOGS_PER_REPLY];
    unsigned n = log_since(since, e, LOGS_PER_REPLY);
    struct wr w;
    reply_begin(&w, OP_LOGS, ST_OK);
    wr_u8(&w, (uint8_t)n);
    for (unsigned i = 0; i < n; i++) {
        wr_u32(&w, e[i]->seq);
        wr_u64(&w, (uint64_t)e[i]->utc_ms);
        wr_v_str(&w, e[i]->text);
    }
    reply_send(s, &w);
}

static void cmd_map_values(struct session *s, uint8_t op, struct rd *r)
{
    unsigned count = rd_u8(r);
    for (unsigned i = 0; i < count; i++) {
        char name[VM_NAME_MAX];
        struct value v = {0};
        if (!rd_str8(r, name, sizeof(name)) || !rd_value(r, &v)) {
            reply_status(s, op, ST_BAD_REQUEST, "malformed map");
            return;
        }
        const char *e = op == OP_PUSH ? vm_push(name, &v) : vm_param_set(name, &v);
        if (e) {
            char msg[96];
            snprintf(msg, sizeof(msg), "%s: %s", name, e);
            reply_status(s, op, ST_BAD_REQUEST, msg);
            return;
        }
    }
    reply_status(s, op, ST_OK, NULL);
}

static void cmd_prog_begin(struct session *s, struct rd *r)
{
    uint32_t total = rd_u32(r);
    char name[32];
    rd_str8(r, name, sizeof(name));
    size_t nl = strlen(name);
    if (r->err || nl == 0 || total == 0 || 1 + nl + total > sizeof(upload_buf)) {
        reply_status(s, OP_PROG_BEGIN, ST_BAD_REQUEST, "size or name");
        return;
    }
    if (upload.owner && upload.owner != s) {
        reply_status(s, OP_PROG_BEGIN, ST_BUSY, "another upload is in progress");
        return;
    }
    upload.owner = s;
    upload_buf[0] = (uint8_t)nl;
    memcpy(upload_buf + 1, name, nl);
    upload.hdr = 1 + nl;
    upload.total = total;
    upload.received = 0;
    reply_status(s, OP_PROG_BEGIN, ST_OK, NULL);
}

static void cmd_prog_chunk(struct session *s, struct rd *r)
{
    uint32_t off = rd_u32(r);
    size_t n = rd_left(r);
    const uint8_t *data = rd_bytes(r, n);
    if (upload.owner != s) {
        reply_status(s, OP_PROG_CHUNK, ST_BAD_REQUEST, "no upload");
        return;
    }
    if (r->err || off != upload.received || off + n > upload.total) {
        reply_status(s, OP_PROG_CHUNK, ST_BAD_REQUEST, "chunks must arrive in order");
        return;
    }
    memcpy(upload_buf + upload.hdr + off, data, n);
    upload.received += n;
    reply_status(s, OP_PROG_CHUNK, ST_OK, NULL);
}

static void cmd_prog_commit(struct session *s)
{
    if (upload.owner != s || upload.received != upload.total) {
        reply_status(s, OP_PROG_COMMIT, ST_BAD_REQUEST, "upload incomplete");
        return;
    }
    upload.owner = NULL;
    static char err[160];
    if (!vm_check((const char *)upload_buf + upload.hdr, upload.total, err, sizeof(err))) {
        reply_status(s, OP_PROG_COMMIT, ST_FAILED, err);
        return;
    }
    size_t len = upload.hdr + upload.total;
    if (!store_write(STORE_PROGRAM, upload_buf, len)) {
        reply_status(s, OP_PROG_COMMIT, ST_FAILED, "flash write failed");
        return;
    }
    log_printf("program uploaded (%u bytes)", (unsigned)upload.total);
    reply_status(s, OP_PROG_COMMIT, ST_OK, NULL);
    start_stored();
}

static void cmd_prog_get(struct session *s, struct rd *r)
{
    uint32_t off = rd_u32(r);
    const uint8_t *src;
    size_t len;
    if (vm_builtin()) {
        src = sunrise_lua;
        len = sizeof(sunrise_lua);
    } else {
        size_t nl = prog_buf[0];
        src = prog_buf + 1 + nl;
        len = prog_len - 1 - nl;
    }
    if (off > len) {
        reply_status(s, OP_PROG_GET, ST_BAD_REQUEST, "offset");
        return;
    }
    size_t n = len - off < 1024 ? len - off : 1024;
    struct wr w;
    reply_begin(&w, OP_PROG_GET, ST_OK);
    wr_u32(&w, (uint32_t)len);
    wr_str8(&w, vm_name());
    wr_bytes(&w, src + off, n);
    reply_send(s, &w);
}

static void cmd_prog_builtin(struct session *s)
{
    static uint8_t rec[1 + sizeof(BUILTIN_NAME)];
    rec[0] = (uint8_t)strlen(BUILTIN_NAME);
    memcpy(rec + 1, BUILTIN_NAME, rec[0]);
    if (!store_write(STORE_PROGRAM, rec, 1 + rec[0])) {
        reply_status(s, OP_PROG_BUILTIN, ST_FAILED, "flash write failed");
        return;
    }
    reply_status(s, OP_PROG_BUILTIN, ST_OK, NULL);
    start_builtin();
}

static void cmd_preview(struct session *s, struct rd *r)
{
    int64_t start = (int64_t)rd_u64(r);
    double speed = rd_f64(r);
    uint32_t duration_s = rd_u32(r);
    if (r->err || !(speed >= 1 && speed <= 10000) || duration_s == 0 || duration_s > 7 * 86400) {
        reply_status(s, OP_PREVIEW, ST_BAD_REQUEST, "start_ms, speed 1..10000, duration 1 s..7 d");
        return;
    }
    ptime_preview(start, (float)speed, (int64_t)duration_s * 1000);
    log_printf("preview: %gx for %u program seconds", speed, (unsigned)duration_s);
    reply_status(s, OP_PREVIEW, ST_OK, NULL);
    vm_restart();
}

static void cmd_prov_apply(struct session *s, struct rd *r)
{
    int64_t t = 0;
    const char *e = apply_settings(&prov.pending, r, true, &t);
    if (e) {
        reply_status(s, OP_PROV_APPLY, ST_BAD_REQUEST, e);
        return;
    }
    if (t) {
        clock_set_utc(t, CLOCK_ADMIN);
    }
    reply_status(s, OP_PROV_APPLY, ST_OK, NULL);
    // The client has confirmed the SAS before sending its settings.
    engine_override(NULL);
    sas_shown = false;
    if (!prov.pending.ssid[0]) {
        prov_commit();      /* BLE only */
        return;
    }
    prov.joining = true;
    prov.deadline = hal_micros() + PROV_JOIN_TIMEOUT_US;
    prov_event(PROV_JOINING, prov.pending.ssid);
    wifi.state = WIFI_JOINING;
    wifi.status_deadline = hal_micros() + WIFI_STATUS_TIMEOUT_US;
    hal_wifi_join(prov.pending.ssid, prov.pending.psk);
}

static bool admin_only(uint8_t op)
{
    return op != OP_PING && op != OP_STATUS && op != OP_PUSH && op != OP_SCHEMA && op != OP_INPUTS_GET;
}

void lamp_session_message(struct session *s, const uint8_t *msg, size_t n)
{
    if (n < 1) {
        return;
    }
    uint8_t op = msg[0];
    struct rd r;
    rd_init(&r, msg + 1, n - 1);

    bool prov_op = op >= OP_PROV_INFO && op <= OP_PROV_APPLY;
    if (s->mode == SESSION_ENROLL) {
        if (!prov_op && op != OP_PING) {
            reply_status(s, op, ST_FORBIDDEN, "enroll session: provisioning only");
            return;
        }
    } else if (prov_op || (admin_only(op) && s->role != ROLE_ADMIN)) {
        reply_status(s, op, ST_FORBIDDEN, "not allowed for this key");
        return;
    }

    switch (op) {
    case OP_PING:
        reply_status(s, op, ST_OK, NULL);
        break;
    case OP_STATUS:
        cmd_status(s);
        break;
    case OP_TIME_SET: {
        int64_t t = (int64_t)rd_u64(&r);
        if (r.err || t < 1600000000000LL) {
            reply_status(s, op, ST_BAD_REQUEST, "utc_ms");
            break;
        }
        clock_set_utc(t, CLOCK_ADMIN);
        reply_status(s, op, ST_OK, NULL);
        if (!ptime_previewing()) {
            vm_time_changed();
        }
        break;
    }
    case OP_PROG_BEGIN:
        cmd_prog_begin(s, &r);
        break;
    case OP_PROG_CHUNK:
        cmd_prog_chunk(s, &r);
        break;
    case OP_PROG_COMMIT:
        cmd_prog_commit(s);
        break;
    case OP_PROG_GET:
        cmd_prog_get(s, &r);
        break;
    case OP_PROG_BUILTIN:
        cmd_prog_builtin(s);
        break;
    case OP_PROG_RESTART:
        reply_status(s, op, ST_OK, NULL);
        vm_restart();
        break;
    case OP_SCHEMA: {
        struct wr w;
        reply_begin(&w, op, ST_OK);
        vm_write_schema(&w);
        reply_send(s, &w);
        break;
    }
    case OP_PARAMS_GET:
    case OP_INPUTS_GET: {
        struct wr w;
        reply_begin(&w, op, ST_OK);
        op == OP_PARAMS_GET ? vm_write_params(&w) : vm_write_inputs(&w);
        reply_send(s, &w);
        break;
    }
    case OP_PARAMS_SET:
    case OP_PUSH:
        cmd_map_values(s, op, &r);
        break;
    case OP_LOGS:
        cmd_logs(s, &r);
        break;
    case OP_KEYS_LIST:
        cmd_keys_list(s);
        break;
    case OP_KEYS_ADD:
        cmd_keys_add(s, &r);
        break;
    case OP_KEYS_REMOVE:
        cmd_keys_remove(s, &r);
        break;
    case OP_SETTINGS_GET:
        cmd_settings_get(s);
        break;
    case OP_SETTINGS_SET:
        cmd_settings_set(s, &r);
        break;
    case OP_WIFI_SET:
        cmd_wifi_set(s, &r);
        break;
    case OP_WIFI_RETRY:
        if (n != 1 || !cfg.ssid[0]) {
            reply_status(s, op, ST_BAD_REQUEST, "no saved Wi-Fi network or unexpected payload");
            break;
        }
        wifi.trial = false;
        reply_status(s, op, ST_OK, NULL);
        log_printf("wifi: retrying saved network");
        wifi_join_cfg();
        break;
    case OP_PREVIEW:
        cmd_preview(s, &r);
        break;
    case OP_PREVIEW_STOP:
        ptime_preview_stop();
        reply_status(s, op, ST_OK, NULL);
        vm_restart();
        break;
    case OP_PROV_INFO: {
        struct wr w;
        reply_begin(&w, op, ST_OK);
        wr_u8(&w, 2);
        map_str(&w, "fw", LAMP_FW_VERSION);
        map_str(&w, "name", prov.pending.name);
        reply_send(s, &w);
        break;
    }
    case OP_PROV_KEY: {
        uint8_t role = rd_u8(&r);
        const uint8_t *pub = rd_bytes(&r, 32);
        char comment[48];
        rd_str8(&r, comment, sizeof(comment));
        if (r.err || (role != ROLE_ADMIN && role != ROLE_INPUT)) {
            reply_status(s, op, ST_BAD_REQUEST, "role, key, comment");
        } else if (!config_add_key(&prov.pending, role, pub, comment)) {
            reply_status(s, op, ST_FAILED, "key list full");
        } else {
            reply_status(s, op, ST_OK, NULL);
        }
        break;
    }
    case OP_PROV_APPLY:
        cmd_prov_apply(s, &r);
        break;
    default:
        reply_status(s, op, ST_BAD_REQUEST, "unknown operation");
        break;
    }
}

/* ---- init and poll ---- */

static void factory_reset(void)
{
    log_printf("factory reset");
    store_erase(STORE_CONFIG);
    store_erase(STORE_PARAMS);
    store_erase(STORE_PROGRAM);
}

void lamp_init(void)
{
    boot_us = hal_micros();
    entropy_init();
    engine_init();

    unsigned unstable = store_boot_begin();
    if (unstable >= FACTORY_RESET_BOOTS) {
        factory_reset();
    }

    static uint8_t buf[STORE_CONFIG_MAX];
    long n = store_read(STORE_CONFIG, buf, sizeof(buf));
    if (n <= 0 || !config_decode(&cfg, buf, (size_t)n)) {
        config_defaults(&cfg);
    }
    crypto_wipe(buf, sizeof(buf));
    if (!cfg.provisioned) {
        /* A fresh identity for every setup attempt; it's kept once provisioned. */
        config_defaults(&cfg);
        lamp_random(cfg.identity_seed, 32);
    }
    derive_identity();
    if (!cfg.name[0]) {
        default_name(cfg.name, sizeof(cfg.name));
    }
    apply_tz();
    engine_set_max_level(cfg.max_level);
    log_printf("H12D0 lamp %s, %s, %u unstable boot(s)", LAMP_FW_VERSION,
               cfg.provisioned ? cfg.name : "not provisioned", unstable);

    params_len = store_read(STORE_PARAMS, params_buf, sizeof(params_buf));
    if (cfg.provisioned) {
        hal_wifi_set_name(cfg.name);
        wifi_join_cfg();
        start_stored();
    } else {
        start_builtin();
    }
    ble_policy();
}

void lamp_poll(void)
{
    uint64_t now = hal_micros();

    if (!boot_stable_marked && now - boot_us > STABLE_BOOT_US) {
        boot_stable_marked = true;
        store_boot_stable();
    }

    for (int c = 0; c < LAMP_CHANNELS; c++) {
        struct session *s = &sessions[c];
        if (!chan_open[c]) {
            continue;
        }
        bool timeout = s->state == SS_OPEN ? now - s->last_rx_us > IDLE_TIMEOUT_US
                                           : now - s->started_us > HANDSHAKE_TIMEOUT_US;
        if (timeout) {
            lamp_chan_closed(c);
            hal_chan_close(c);
        }
    }

    if (prov.joining && now > prov.deadline) {
        prov.joining = false;
        prov_event(PROV_FAILED, "timed out joining the network");
        hal_wifi_join("", "");
    }
    if (wifi.status_deadline && wifi.status_deadline < now) {
        log_printf("wifi: no status from network processor");
        lamp_wifi_status(WIFI_FAILED, 0, 0);
    }
    if (wifi.trial && now > wifi.trial_deadline) {
        wifi.trial = false;
        log_printf("wifi: new network timed out, reverting");
        wifi_join_cfg();
    }
    if (ble_policy_at && now > ble_policy_at) {
        ble_policy_at = 0;
        ble_policy();
    }
    if (params_save_at && now > params_save_at) {
        params_save_at = 0;
        save_params();
    }
    if (ptime_poll()) {
        log_printf("preview finished");
        vm_restart();
    }

    vm_tick();
    engine_poll();
}
