#include "packet.h"

#include <string.h>

enum { S_SYNC0, S_SYNC1, S_TYPE, S_LEN0, S_LEN1, S_PAYLOAD, S_CRC0, S_CRC1 };

uint16_t packet_crc16(uint16_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= (uint16_t)*p++ << 8;
        for (int i = 0; i < 8; i++) {
            crc = crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1;
        }
    }
    return crc;
}

void packet_parser_init(struct packet_parser *p, uint8_t *buf, uint16_t max)
{
    memset(p, 0, sizeof(*p));
    p->payload = buf;
    p->max = max;
}

void packet_parser_reset(struct packet_parser *p)
{
    p->state = S_SYNC0;
}

bool packet_feed(struct packet_parser *p, uint8_t b)
{
    switch (p->state) {
    case S_SYNC0:
        if (b == PACKET_SYNC0) {
            p->state = S_SYNC1;
        }
        break;
    case S_SYNC1:
        p->state = b == PACKET_SYNC1 ? S_TYPE : b == PACKET_SYNC0 ? S_SYNC1 : S_SYNC0;
        break;
    case S_TYPE:
        p->type = b;
        p->state = S_LEN0;
        break;
    case S_LEN0:
        p->len = b;
        p->state = S_LEN1;
        break;
    case S_LEN1:
        p->len |= b << 8;
        p->pos = 0;
        if (p->len > p->max) {
            p->oversize++;
            p->state = S_SYNC0;
        } else {
            p->state = p->len ? S_PAYLOAD : S_CRC0;
        }
        break;
    case S_PAYLOAD:
        p->payload[p->pos++] = b;
        if (p->pos == p->len) {
            p->state = S_CRC0;
        }
        break;
    case S_CRC0:
        p->crc_rx = b;
        p->state = S_CRC1;
        break;
    case S_CRC1: {
        p->crc_rx |= b << 8;
        p->state = S_SYNC0;
        uint8_t head[3] = {p->type, p->len & 0xFF, p->len >> 8};
        uint16_t crc = packet_crc16(packet_crc16(0xFFFF, head, 3), p->payload, p->len);
        if (crc != p->crc_rx) {
            p->crc_errors++;
            return false;
        }
        return true;
    }
    }
    return false;
}

size_t packet_encode(uint8_t *out, size_t cap, uint8_t type, const void *payload, uint16_t len)
{
    if (cap < PACKET_OVERHEAD + (size_t)len) {
        return 0;
    }
    out[0] = PACKET_SYNC0;
    out[1] = PACKET_SYNC1;
    out[2] = type;
    out[3] = len & 0xFF;
    out[4] = len >> 8;
    if (len) {
        memcpy(out + 5, payload, len);
    }
    uint16_t crc = packet_crc16(0xFFFF, out + 2, 3 + (size_t)len);
    out[5 + len] = crc & 0xFF;
    out[6 + len] = crc >> 8;
    return PACKET_OVERHEAD + len;
}
