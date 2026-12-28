/*
 * Host simulator for the lamp core (docs/lamp-firmware.md#host-simulator).
 *
 *   build/host/lamp-sim [--port 4242] [--ble-port 4243] [--flash FILE] [--no-ntp] [--show]
 *
 * TCP connections on --port are the Wi-Fi channels. One connection at a time
 * on --ble-port stands in for Bluetooth LE, accepted only while the core is
 * advertising. Storage is a file with NOR flash semantics. Joining any SSID
 * succeeds after 0.3 s unless it starts with "fail". Once "connected", SNTP
 * delivers the host's clock unless --no-ntp.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "engine.h"
#include "hal.h"
#include "lamp.h"
#include "util.h"

#define FLASH_SIZE (200u * 1024u)

static uint8_t flash[FLASH_SIZE];
static const char *flash_path = "build/host/flash.bin";
static int socks[LAMP_CHANNELS] = {-1, -1, -1, -1, -1};
static bool advertising;
static char adv_name[64];
static bool ntp = true, show;
static uint64_t wifi_event_at, ntp_at;
static int wifi_pending;    /* enum wifi_state to report at wifi_event_at */

uint64_t hal_micros(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

void hal_random(uint8_t *buf, size_t n)
{
    static int fd = -1;
    if (fd < 0) {
        fd = open("/dev/urandom", O_RDONLY);
    }
    if (fd < 0 || read(fd, buf, n) != (ssize_t)n) {
        fprintf(stderr, "no randomness\n");
        exit(1);
    }
}

uint32_t hal_flash_size(void)
{
    return FLASH_SIZE;
}

static void flash_save(void)
{
    FILE *f = fopen(flash_path, "wb");
    if (f) {
        fwrite(flash, 1, sizeof(flash), f);
        fclose(f);
    }
}

bool hal_flash_read(uint32_t off, void *buf, size_t n)
{
    if (off > FLASH_SIZE || n > FLASH_SIZE - off) {
        return false;
    }
    memcpy(buf, flash + off, n);
    return true;
}

bool hal_flash_erase(uint32_t off)
{
    if (off % HAL_FLASH_SECTOR || off >= FLASH_SIZE) {
        return false;
    }
    memset(flash + off, 0xFF, HAL_FLASH_SECTOR);
    flash_save();
    return true;
}

bool hal_flash_write(uint32_t off, const void *buf, size_t n)
{
    if (off > FLASH_SIZE || n > FLASH_SIZE - off) {
        return false;
    }
    const uint8_t *p = buf;
    for (size_t i = 0; i < n; i++) {
        flash[off + i] &= p[i];     /* NOR: writes only clear bits */
    }
    flash_save();
    return true;
}

static uint16_t leds[ZONE_COUNT][5];

void hal_led_set(unsigned zone, const uint16_t ch[5])
{
    memcpy(leds[zone], ch, sizeof(leds[zone]));
}

void hal_led_show(void)
{
    static uint64_t last;
    if (!show || hal_micros() - last < 500000) {
        return;
    }
    last = hal_micros();
    /* One block per zone, coloured by its RGB plus the whites, scaled up so dim output is visible. */
    char line[ZONE_COUNT * 32 + 16];
    size_t n = 0;
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        double r = leds[z][0] + leds[z][3] * 0.9 + leds[z][4];
        double g = leds[z][1] + leds[z][3] * 0.95 + leds[z][4] * 0.75;
        double b = leds[z][2] + leds[z][3] + leds[z][4] * 0.45;
        double peak = r > g ? (r > b ? r : b) : (g > b ? g : b);
        double k = peak > 0 ? 255.0 / (peak > 1310 ? peak : 1310) : 0;
        n += (size_t)snprintf(line + n, sizeof(line) - n, "\x1b[38;2;%d;%d;%dm█", (int)(r * k), (int)(g * k), (int)(b * k));
        if (z == 27 || z == 47) {
            n += (size_t)snprintf(line + n, sizeof(line) - n, "\x1b[0m ");
        }
    }
    /* Program clock and mean channel sums per chain (front, outer, back), 0..1 of full scale. */
    double chain[3] = {0, 0, 0};
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        for (int c = 0; c < 5; c++) {
            chain[zones[z].chain] += leds[z][c] / 65535.0;
        }
    }
    char when[32] = "--:--";
    if (ptime_utc_valid()) {
        time_t t = (time_t)(ptime_utc_ms() / 1000);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(when, sizeof(when), "%H:%M", &tm);
    }
    fprintf(stderr, "%s\x1b[0m %s F%.4f O%.4f B%.4f\n", line, when, chain[0] / 28, chain[1] / 20, chain[2] / 12);
}

void hal_chan_send(int chan, const void *data, size_t len)
{
    if (chan < 0 || chan >= LAMP_CHANNELS || socks[chan] < 0) {
        return;
    }
    const uint8_t *p = data;
    while (len) {
        ssize_t k = send(socks[chan], p, len, 0);
        if (k <= 0) {
            if (k < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
        p += k;
        len -= (size_t)k;
    }
}

void hal_chan_close(int chan)
{
    if (chan >= 0 && chan < LAMP_CHANNELS && socks[chan] >= 0) {
        close(socks[chan]);
        socks[chan] = -1;
    }
}

void hal_wifi_join(const char *ssid, const char *psk)
{
    (void)psk;
    if (!ssid[0]) {
        wifi_event_at = 0;
        lamp_wifi_status(WIFI_OFF, 0, 0);
        return;
    }
    wifi_pending = strncmp(ssid, "fail", 4) == 0 ? WIFI_FAILED : WIFI_CONNECTED;
    wifi_event_at = hal_micros() + (wifi_pending == WIFI_FAILED ? 1000000u : 300000u);
    fprintf(stderr, "sim: joining '%s'\n", ssid);
}

void hal_wifi_set_name(const char *name)
{
    fprintf(stderr, "sim: mDNS name %s.local\n", name);
}

void hal_ble_advertise(const char *name)
{
    bool was = advertising;
    advertising = name != NULL;
    if (name && strcmp(name, adv_name) != 0) {
        snprintf(adv_name, sizeof(adv_name), "%s", name);
        fprintf(stderr, "sim: BLE advertising as %s\n", name);
    }
    if (!name && was) {
        adv_name[0] = 0;
        fprintf(stderr, "sim: BLE advertising off\n");
        if (socks[LAMP_CHAN_BLE] >= 0) {
            lamp_chan_closed(LAMP_CHAN_BLE);
            hal_chan_close(LAMP_CHAN_BLE);
        }
    }
}

void hal_console(const char *line)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    fprintf(stderr, "%02d:%02d:%02d.%03d %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000), line);
}

static int listen_on(int port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(s, 4) < 0) {
        perror("listen");
        exit(1);
    }
    return s;
}

static void accept_on(int ls, bool ble)
{
    int c = accept(ls, NULL, NULL);
    if (c < 0) {
        return;
    }
    int one = 1;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int chan = -1;
    if (ble) {
        if (advertising && socks[LAMP_CHAN_BLE] < 0) {
            chan = LAMP_CHAN_BLE;
        }
    } else {
        for (int i = 1; i < LAMP_CHANNELS; i++) {
            if (socks[i] < 0) {
                chan = i;
                break;
            }
        }
    }
    if (chan < 0) {
        close(c);
        return;
    }
    socks[chan] = c;
    lamp_chan_open(chan);
}

int main(int argc, char **argv)
{
    int port = LAMP_TCP_PORT, ble_port = LAMP_TCP_PORT + 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--ble-port") && i + 1 < argc) {
            ble_port = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--flash") && i + 1 < argc) {
            flash_path = argv[++i];
        } else if (!strcmp(argv[i], "--no-ntp")) {
            ntp = false;
        } else if (!strcmp(argv[i], "--show")) {
            show = true;
        } else {
            fprintf(stderr, "usage: %s [--port N] [--ble-port N] [--flash FILE] [--no-ntp] [--show]\n", argv[0]);
            return 2;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    memset(flash, 0xFF, sizeof(flash));
    FILE *f = fopen(flash_path, "rb");
    if (f) {
        if (fread(flash, 1, sizeof(flash), f) != sizeof(flash)) {
            memset(flash, 0xFF, sizeof(flash));
        }
        fclose(f);
    }
    int tcp = listen_on(port), ble = listen_on(ble_port);
    fprintf(stderr, "sim: TCP channels on 127.0.0.1:%d, BLE stand-in on 127.0.0.1:%d, flash %s\n", port, ble_port,
            flash_path);
    lamp_init();
    for (;;) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(tcp, &rd);
        FD_SET(ble, &rd);
        int maxfd = tcp > ble ? tcp : ble;
        for (int i = 0; i < LAMP_CHANNELS; i++) {
            if (socks[i] >= 0) {
                FD_SET(socks[i], &rd);
                if (socks[i] > maxfd) {
                    maxfd = socks[i];
                }
            }
        }
        struct timeval tv = {0, 2000};
        if (select(maxfd + 1, &rd, NULL, NULL, &tv) > 0) {
            for (int i = 0; i < LAMP_CHANNELS; i++) {
                if (socks[i] >= 0 && FD_ISSET(socks[i], &rd)) {
                    uint8_t buf[4096];
                    ssize_t n = recv(socks[i], buf, sizeof(buf), 0);
                    if (n <= 0) {
                        close(socks[i]);
                        socks[i] = -1;
                        lamp_chan_closed(i);
                    } else {
                        lamp_chan_data(i, buf, (size_t)n);
                    }
                }
            }
            /* Release closed channels before accepting a reconnect. */
            if (FD_ISSET(tcp, &rd)) {
                accept_on(tcp, false);
            }
            if (FD_ISSET(ble, &rd)) {
                accept_on(ble, true);
            }
        }
        uint64_t now = hal_micros();
        if (wifi_event_at && now >= wifi_event_at) {
            wifi_event_at = 0;
            lamp_wifi_status((enum wifi_state)wifi_pending, wifi_pending == WIFI_CONNECTED ? 0x0100007Fu : 0,
                             wifi_pending == WIFI_CONNECTED ? -50 : 0);
            if (wifi_pending == WIFI_CONNECTED && ntp) {
                ntp_at = now + 500000u;
            }
        }
        if (ntp_at && now >= ntp_at) {
            ntp_at = 0;
            struct timeval t;
            gettimeofday(&t, NULL);
            lamp_time((int64_t)t.tv_sec * 1000 + t.tv_usec / 1000);
        }
        lamp_poll();
    }
}
