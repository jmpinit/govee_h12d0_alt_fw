#ifndef H12D0_NETLINK_PROTO_H
#define H12D0_NETLINK_PROTO_H

/*
 * Messages between the FR3091E-C ("lamp") and the RTL8720CF ("netcop") over
 * UART2 / UART0 at NETLINK_BAUD, 8N1, no flow control, in packet.h framing.
 * Shared by firmware/netlink.c and wifi_firmware/src/main.cpp.
 * See docs/lamp-firmware.md.
 *
 * The Realtek is an untrusted pipe: it moves bytes between TCP connections
 * and numbered channels, and never sees session keys. Integers are little
 * endian.
 */

#define NETLINK_BAUD 1500000
#define NETLINK_VERSION 1
#define NETLINK_MAX_PAYLOAD 1100    /* > 1024 data + header */
#define NETLINK_DATA_MAX 1024       /* bytes per NL_CH_DATA */
#define NETLINK_CHANNELS 4          /* TCP channels 1..4 */
#define NETLINK_TCP_PORT 4242

enum netlink_type {
    /*
     * Both ways. Sent by each side when it starts, and answered with its own
     * NL_HELLO unless it was itself a reply: u8 version, u8 is_reply,
     * then a version string. Receiving one means the other side restarted:
     * the Realtek closes every connection and leaves the network, the FR
     * forgets every TCP channel.
     */
    NL_HELLO = 0x01,

    /* FR -> Realtek */
    NL_WIFI_JOIN = 0x10,    /* u8 ssid_len, ssid, u8 psk_len, psk. Empty ssid: leave */
    NL_MDNS_NAME = 0x11,    /* host name, advertised as NAME.local with _h12d0._tcp */
    NL_RAND_REQ = 0x12,     /* -> NL_RAND */

    /* Realtek -> FR */
    NL_WIFI_STATUS = 0x18,  /* u8 state (lamp.h enum wifi_state), u32 ip (network order), i8 rssi */
    NL_TIME = 0x19,         /* i64 UTC ms from SNTP */
    NL_RAND = 0x1A,         /* 32 bytes from the Realtek TRNG */
    NL_LOG = 0x1B,          /* a line of text for the FR's console */

    /* Channels, both ways except NL_CH_OPEN */
    NL_CH_OPEN = 0x20,      /* Realtek -> FR: u8 chan, u32 peer ip, u16 peer port */
    NL_CH_DATA = 0x21,      /* u8 chan, bytes */
    NL_CH_CLOSE = 0x22,     /* u8 chan. Either side; the other doesn't reply */
};

#endif
