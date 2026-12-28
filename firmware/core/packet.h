#ifndef H12D0_PACKET_H
#define H12D0_PACKET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The framing shared by the live-control links (docs/serial-protocol.md) and
 * the FR3091E-C <-> RTL8720CF link (docs/lamp-firmware.md):
 *
 *   A5 5A | type | len (u16 LE) | payload | CRC-16/CCITT-FALSE (u16 LE)
 *
 * The CRC covers type, len and payload.
 */

#define PACKET_SYNC0 0xA5
#define PACKET_SYNC1 0x5A
#define PACKET_OVERHEAD 7u

struct packet_parser {
    uint8_t *payload;           /* buffer of `max` bytes, supplied by the owner */
    uint16_t max;
    uint8_t state;
    uint8_t type;
    uint16_t len, pos, crc_rx;
    uint32_t crc_errors;
    uint32_t oversize;
};

void packet_parser_init(struct packet_parser *p, uint8_t *buf, uint16_t max);

/* Back to hunting for the preamble, e.g. when a new byte stream starts. */
void packet_parser_reset(struct packet_parser *p);

/*
 * Feed one byte. Returns true when it completes a packet with a valid CRC;
 * p->type, p->len and p->payload then hold it until the next call.
 */
bool packet_feed(struct packet_parser *p, uint8_t b);

/* Encode into out (capacity cap). Returns the frame length, 0 if it won't fit. */
size_t packet_encode(uint8_t *out, size_t cap, uint8_t type, const void *payload, uint16_t len);

uint16_t packet_crc16(uint16_t crc, const uint8_t *p, size_t n);

#endif
