// "netcop": the RTL8720CF side of the lamp firmware (docs/lamp-firmware.md).
//
// An untrusted pipe. It joins the network the FR3091E-C asks for, keeps
// time with SNTP, advertises _h12d0._tcp over mDNS, and moves bytes between
// up to four TCP connections on port 4242 and numbered channels on the UART
// link (firmware/core/netlink_proto.h, packet framing as firmware/core/packet.c).
// It stores nothing: the FR sends the credentials after every start. All
// session crypto happens on the FR, end to end with the client.
//
// UART0 (TX PA14, RX PA13) to the FR at NETLINK_BAUD; log on UART2 (115200).

#include <Arduino.h>
#include <WiFi.h>
#include <mDNS.h>

extern "C" {
#include <lwip/apps/sntp.h>
#include <lwip/apps/mdns.h>
#include <lwip/dhcp.h>
#include <lwip/tcpip.h>
#include <lwip_netconf.h>
#include <wifi_conf.h>
#include <errno.h>
// Not <lwip/sockets.h>: its compatibility macros (send, read, write) clash with ours.
extern "C" int lwip_recv(int s, void *mem, size_t len, int flags);
#ifndef MSG_PEEK
#define MSG_PEEK 0x01                           // lwIP values
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x08
#endif
// By path: adding firmware/core to the include path would shadow the SDK's hal.h.
#include "../../firmware/core/netlink_proto.h"
#include "../../firmware/core/packet.h"
}

#define NETCOP_VERSION "netcop 0.2.1"
#define TIME_REPORT_MS (10u * 60u * 1000u)
#define IDLE_TIMEOUT_MS (20u * 60u * 1000u)     // the FR closes idle sessions sooner
#define JOIN_TIMEOUT_MS 30000u
#define JOIN_SETTLE_MS 250u
#define JOIN_RETRY_MS 15000u

/*
 * The FR link on UART0 (TX PA14, RX PA13) with our own driver, not Serial0.
 * LibreTiny's Serial only takes bytes from the RX interrupt, and the HAL
 * doesn't pass the UART's character-timeout interrupt on, so the last bytes
 * of a burst (below the FIFO trigger level) stayed in the hardware FIFO until
 * the FR sent more. Replies were delivered one packet late, often to the next
 * connection. Here the main loop also drains the FIFO.
 */
extern "C" {
#include <hal_uart.h>
}
static hal_uart_adapter_t fr_uart;
static uint8_t fr_ring[8192];
static volatile uint32_t fr_head, fr_tail, fr_overflows;

static void fr_drain()
{
    char c;
    while (hal_uart_rgetc(&fr_uart, &c)) {
        uint32_t next = (fr_head + 1) % sizeof(fr_ring);
        if (next == fr_tail) {
            fr_overflows++;
            continue;
        }
        fr_ring[fr_head] = (uint8_t)c;
        fr_head = next;
    }
}

static void fr_irq(uint32_t, uint32_t)
{
    fr_drain();
}

static void fr_begin()
{
    hal_uart_init(&fr_uart, 14, 13, nullptr);
    hal_uart_set_baudrate(&fr_uart, NETLINK_BAUD);
    hal_uart_set_format(&fr_uart, 8, 0, 1);     // 8N1
    hal_uart_enter_critical();
    hal_uart_rxind_hook(&fr_uart, fr_irq, 0, 0);
    fr_uart.base_addr->ier_b.erbi = 1;
    fr_uart.base_addr->ier_b.etbei = 0;
    hal_uart_exit_critical();
}

static void fr_write(const uint8_t *p, size_t n)
{
    while (n--) {
        while (!hal_uart_writeable(&fr_uart)) {
        }
        hal_uart_putc(&fr_uart, *p++);
    }
}

static int fr_read()
{
    hal_uart_enter_critical();
    fr_drain();                                 // pick up a burst's tail
    hal_uart_exit_critical();
    if (fr_tail == fr_head) {
        return -1;
    }
    uint8_t c = fr_ring[fr_tail];
    fr_tail = (fr_tail + 1) % sizeof(fr_ring);
    return c;
}
static auto &log_uart = Serial2;

static const char *ip_str(IPAddress ip)
{
    static char s[16];
    snprintf(s, sizeof(s), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    return s;
}

static uint8_t rx_buf[NETLINK_MAX_PAYLOAD];
static packet_parser parser;

static WiFiServer server(NETLINK_TCP_PORT);
static WiFiClient clients[NETLINK_CHANNELS + 1];     // [1..4]
static bool chan_open[NETLINK_CHANNELS + 1];
static uint32_t client_activity[NETLINK_CHANNELS + 1];

static String want_ssid, want_psk, mdns_name;
static bool want_join;
enum JoinPhase { JOIN_IDLE, JOIN_PENDING, JOIN_ASSOCIATING, JOIN_DHCP, JOIN_ONLINE, JOIN_RETRY };
static JoinPhase join_phase;
static uint32_t join_started, join_due;
extern "C" struct netif xnetif[];
static uint8_t reported_state = 0xFF;
static bool server_started, mdns_started, sntp_started;
static uint32_t last_time_report;
static int64_t last_reported_epoch_s;

// ---- link ----

static void send(uint8_t type, const void *payload, uint16_t len)
{
    static uint8_t frame[NETLINK_MAX_PAYLOAD + PACKET_OVERHEAD];
    size_t n = packet_encode(frame, sizeof(frame), type, payload, len);
    if (n) {
        fr_write(frame, n);
    }
}

static void logf(const char *fmt, ...)
{
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if (n > (int)sizeof(line) - 1) {
        n = sizeof(line) - 1;
    }
    log_uart.println(line);
    send(NL_LOG, line, (uint16_t)n);
}

static void send_hello(bool reply)
{
    uint8_t p[2 + sizeof(NETCOP_VERSION)] = {NETLINK_VERSION, reply};
    memcpy(p + 2, NETCOP_VERSION, sizeof(NETCOP_VERSION) - 1);
    send(NL_HELLO, p, sizeof(p) - 1);
}

static void send_status(uint8_t state)
{
    uint8_t p[6] = {state};
    uint32_t ip = state == 2 ? (uint32_t)WiFi.localIP() : 0;
    memcpy(p + 1, &ip, 4);                      // lwIP stores addresses in network order
    p[5] = (uint8_t)(int8_t)(state == 2 ? WiFi.RSSI() : 0);
    send(NL_WIFI_STATUS, p, sizeof(p));
    reported_state = state;
}

/*
 * Whether the peer is still there. Not WiFiClient::connected(): LibreTiny's
 * (like arduino-esp32's) does a zero-length lwip_recv(), which succeeds
 * without setting errno, and then decides from whatever errno an earlier
 * socket call left. After one connection ended with a reset, every new one
 * looked closed: netcop dropped its data and hung up on it.
 */
static bool peer_alive(WiFiClient &c)
{
    int fd = c.fd();
    if (fd < 0) {
        return false;
    }
    uint8_t b;
    errno = 0;
    int r = lwip_recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r > 0) {
        return true;
    }
    if (r == 0) {
        return false;                           // orderly close
    }
    return errno == EWOULDBLOCK || errno == EAGAIN;
}

static void close_channel(int ch, bool tell_fr)
{
    clients[ch].stop();
    clients[ch] = WiFiClient();
    chan_open[ch] = false;
    if (tell_fr) {
        uint8_t c = (uint8_t)ch;
        send(NL_CH_CLOSE, &c, 1);
    }
}

static void close_all(bool tell_fr)
{
    for (int ch = 1; ch <= NETLINK_CHANNELS; ch++) {
        if (chan_open[ch]) {
            close_channel(ch, tell_fr);
        }
    }
}

static void send_random()
{
    uint8_t r[32];
    lt_rand_bytes(r, sizeof(r));                // hardware TRNG
    send(NL_RAND, r, sizeof(r));
}

// ---- Wi-Fi ----

static void stop_network()
{
    close_all(true);
    // mDNS stays up: lwIP restarts and re-announces it on link-up and
    // address changes. See start_services() for why it must never restart.
    // An address from the previous network must never count as a DHCP lease.
    LOCK_TCPIP_CORE();
    dhcp_stop(&xnetif[0]);
    netif_set_link_down(&xnetif[0]);
    netif_set_addr(&xnetif[0], IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
    UNLOCK_TCPIP_CORE();
    if (WiFi.status() == WL_CONNECTED || join_phase == JOIN_ASSOCIATING) {
        wifi_disconnect();
    }
}

static void schedule_join()
{
    stop_network();
    if (want_ssid.length() == 0) {
        logf("leaving the network");
        want_join = false;
        join_phase = JOIN_IDLE;
        send_status(0);
        return;
    }
    want_join = true;
    join_phase = JOIN_PENDING;
    // Drain delayed disconnect notifications before starting a new association.
    join_due = millis() + JOIN_SETTLE_MS;
    send_status(1);
}

static void start_join()
{
    join_started = millis();
    join_phase = JOIN_ASSOCIATING;
    logf("associating with '%s'", want_ssid.c_str());
    // LibreTiny's WiFi.begin() first sets a bogus SSID, then calls wifi_connect.
    // A delayed disconnect event can release the join semaphore before the
    // new authentication finishes. Use the SDK directly and independently
    // observe the link before starting DHCP, even if wifi_connect returns an
    // error. The observed false failure used to skip DHCP entirely.
    int rc = wifi_connect(const_cast<char *>(want_ssid.c_str()),
                          want_psk.length() ? RTW_SECURITY_WPA2_AES_PSK : RTW_SECURITY_OPEN,
                          const_cast<char *>(want_psk.c_str()), want_ssid.length(),
                          want_psk.length(), -1, nullptr);
    logf("association call returned %d (SDK error %d, %lu ms)", rc, wifi_get_last_error(),
         (unsigned long)(millis() - join_started));
}

static void join_failed(const char *phase)
{
    logf("%s timed out (SDK error %d, link %d)", phase, wifi_get_last_error(), (int)WiFi.status());
    stop_network();
    join_phase = JOIN_RETRY;
    join_due = millis() + JOIN_RETRY_MS;
    send_status(3);
}

static void start_services()
{
    if (!server_started) {
        server.begin();
        server.setNoDelay(true);                // accepted sockets get TCP_NODELAY
        server_started = true;
    }
    if (!sntp_started) {
        sntp_setoperatingmode(SNTP_OPMODE_POLL);
        sntp_setservername(0, "pool.ntp.org");
        sntp_setservername(1, "time.google.com");
        sntp_init();
        sntp_started = true;
    }
    // Start mDNS once per boot. MDNS.begin() calls lwIP's mdns_resp_init(),
    // which links a static netif callback into a list without unlinking it;
    // a second call makes that list circular and the next netif event (e.g.
    // netif_set_link_down in stop_network) spins forever under the TCPIP lock.
    if (mdns_name.length() && !mdns_started) {
        if (MDNS.begin(mdns_name.c_str())) {
            MDNS.addService("h12d0", "tcp", NETLINK_TCP_PORT);
            mdns_started = true;
            logf("mDNS %s.local", mdns_name.c_str());
        }
    }
}

static void poll_wifi()
{
    if (!want_join) {
        return;
    }
    if (join_phase == JOIN_PENDING || join_phase == JOIN_RETRY) {
        if ((int32_t)(millis() - join_due) >= 0) {
            send_status(1);
            start_join();
        }
        return;
    }
    bool linked = WiFi.status() == WL_CONNECTED;
    if (join_phase == JOIN_ASSOCIATING && linked) {
        logf("associated, channel %d, RSSI %d; starting DHCP", (int)WiFi.channel(), (int)WiFi.RSSI());
        // wifi_connect may have returned early without marking the lwIP link up.
        LOCK_TCPIP_CORE();
        netif_set_up(&xnetif[0]);
        netif_set_link_up(&xnetif[0]);
        err_t rc = dhcp_start(&xnetif[0]);
        UNLOCK_TCPIP_CORE();
        logf("DHCP start returned %d", (int)rc);
        join_phase = JOIN_DHCP;
        if (rc != ERR_OK) {
            join_failed("DHCP start");
            return;
        }
    }
    bool leased = linked && dhcp_supplied_address(&xnetif[0]) && (uint32_t)WiFi.localIP() != 0;
    if (join_phase == JOIN_DHCP && leased) {
        logf("DHCP lease %s (%lu ms)", ip_str(WiFi.localIP()), (unsigned long)(millis() - join_started));
        start_services();
        join_phase = JOIN_ONLINE;
        send_status(2);
    } else if (join_phase == JOIN_ONLINE && !leased) {
        logf("lost the network (SDK error %d)", wifi_get_last_error());
        schedule_join();
    } else if ((join_phase == JOIN_ASSOCIATING || join_phase == JOIN_DHCP) &&
               millis() - join_started >= JOIN_TIMEOUT_MS) {
        join_failed(join_phase == JOIN_ASSOCIATING ? "association" : "DHCP");
    }
}

static void poll_time()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    if (tv.tv_sec < 1700000000) {               // not synced yet
        return;
    }
    // Report on the first sync, after any step, and periodically.
    int64_t expected = last_reported_epoch_s + (int64_t)(millis() - last_time_report) / 1000;
    bool stepped = last_reported_epoch_s && llabs((int64_t)tv.tv_sec - expected) > 2;
    if (!last_reported_epoch_s || stepped || millis() - last_time_report > TIME_REPORT_MS) {
        int64_t ms = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
        send(NL_TIME, &ms, 8);
        last_reported_epoch_s = tv.tv_sec;
        last_time_report = millis();
    }
}

// ---- TCP ----

static void poll_tcp()
{
    if (!server_started) {
        return;
    }
    WiFiClient incoming = server.available();
    if (incoming.fd() >= 0) {
        int ch = 0;
        for (int i = 1; i <= NETLINK_CHANNELS; i++) {
            if (!chan_open[i]) {
                ch = i;
                break;
            }
        }
        if (!ch) {
            logf("refusing %s: all channels busy", ip_str(incoming.remoteIP()));
            incoming.stop();
        } else {
            clients[ch] = incoming;
            chan_open[ch] = true;
            client_activity[ch] = millis();
            uint8_t p[7] = {(uint8_t)ch};
            uint32_t ip = (uint32_t)incoming.remoteIP();
            uint16_t port = incoming.remotePort();
            memcpy(p + 1, &ip, 4);
            memcpy(p + 5, &port, 2);
            send(NL_CH_OPEN, p, sizeof(p));
        }
    }
    static uint8_t buf[1 + NETLINK_DATA_MAX];
    for (int ch = 1; ch <= NETLINK_CHANNELS; ch++) {
        WiFiClient &c = clients[ch];
        if (!chan_open[ch]) {
            continue;
        }
        int avail = c.available();
        if (avail > 0) {
            int n = c.read(buf + 1, avail > NETLINK_DATA_MAX ? NETLINK_DATA_MAX : avail);
            if (n > 0) {
                buf[0] = (uint8_t)ch;
                send(NL_CH_DATA, buf, (uint16_t)(1 + n));
                client_activity[ch] = millis();
            }
        } else if (!peer_alive(c)) {
            close_channel(ch, true);
        } else if (millis() - client_activity[ch] > IDLE_TIMEOUT_MS) {
            close_channel(ch, true);
        }
    }
}

// ---- messages from the FR ----

static void handle(uint8_t type, const uint8_t *p, uint16_t len)
{
    switch (type) {
    case NL_HELLO:
        if (len >= 2) {
            // The FR (re)started: forget everything it asked for.
            if (!p[1]) {
                stop_network();
                want_join = false;
                join_phase = JOIN_IDLE;
                reported_state = 0xFF;
                // Its clock is gone too; resend ours as soon as SNTP has one,
                // rather than at the next periodic report (up to 10 min).
                last_reported_epoch_s = 0;
                send_hello(true);
            }
        }
        break;
    case NL_WIFI_JOIN: {
        if (len < 2 || p[0] > 32 || 1u + p[0] + 1u > len) {
            break;
        }
        uint8_t sl = p[0], pl = p[1 + sl];
        if (pl > 64 || 2u + sl + pl > len) {
            break;
        }
        char ssid[33] = {0};
        memcpy(ssid, p + 1, sl);
        char psk[65] = {0};
        memcpy(psk, p + 2 + sl, pl);
        if (join_phase == JOIN_PENDING && want_ssid == ssid && want_psk == psk) {
            memset(psk, 0, sizeof(psk));
            break;
        }
        want_ssid = ssid;
        want_psk = psk;
        memset(psk, 0, sizeof(psk));
        schedule_join();
        break;
    }
    case NL_MDNS_NAME: {
        char name[33] = {0};
        memcpy(name, p, len > 32 ? 32 : len);
        if (mdns_name != name) {
            mdns_name = name;
            if (mdns_started) {
                // Rename in place; restarting mDNS would hang (start_services).
                LOCK_TCPIP_CORE();
                err_t rc = mdns_resp_rename_netif(&xnetif[0], name);
                UNLOCK_TCPIP_CORE();
                logf("mDNS renamed %s.local (%d)", name, (int)rc);
            } else if (reported_state == 2) {
                start_services();
            }
        }
        break;
    }
    case NL_RAND_REQ:
        send_random();
        break;
    case NL_CH_DATA:
        if (len >= 1 && p[0] >= 1 && p[0] <= NETLINK_CHANNELS && chan_open[p[0]]) {
            size_t w = clients[p[0]].write(p + 1, len - 1);
            if (w != (size_t)(len - 1)) {
                logf("ch%u: wrote %u of %u bytes; closing", p[0], (unsigned)w, (unsigned)(len - 1));
                close_channel(p[0], true);
            }
            client_activity[p[0]] = millis();
        } else if (len >= 1) {
            logf("ch%u: dropped %u bytes for a closed channel", p[0], (unsigned)(len - 1));
        }
        break;
    case NL_CH_CLOSE:
        if (len >= 1 && p[0] >= 1 && p[0] <= NETLINK_CHANNELS) {
            close_channel(p[0], false);
        }
        break;
    default:
        break;
    }
}

void setup()
{
    log_uart.begin(115200);
    log_uart.println(NETCOP_VERSION);
    fr_begin();
    packet_parser_init(&parser, rx_buf, sizeof(rx_buf));
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);   // explicit retries always include DHCP
    send_hello(false);
}

void loop()
{
    for (int c; (c = fr_read()) >= 0;) {
        if (packet_feed(&parser, (uint8_t)c)) {
            handle(parser.type, parser.payload, parser.len);
        }
    }
    static uint32_t crc_errors, oversize, overflows;
    if (parser.crc_errors != crc_errors || parser.oversize != oversize || fr_overflows != overflows) {
        crc_errors = parser.crc_errors;
        oversize = parser.oversize;
        overflows = fr_overflows;
        logf("netlink: %lu CRC errors, %lu oversize packets, %lu bytes lost to overflow",
             (unsigned long)crc_errors, (unsigned long)oversize, (unsigned long)overflows);
    }
    poll_wifi();
    poll_tcp();
    if (reported_state == 2) {
        poll_time();
    }
    delay(1);
}
