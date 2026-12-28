/*
 * Minimal BLE peripheral over raw HCI (docs/lamp-firmware.md).
 *
 * Just enough of a host stack for one connection: H4 framing, ACL flow
 * control, L2CAP reassembly, and an ATT server for a fixed GATT database.
 * Pairing is refused. The controller itself (link layer, radio) is the
 * vendor's, booted by firmware/btctl.c.
 */

#include "ble.h"

#include <stdio.h>
#include <string.h>

#include "board.h"
#include "btctl.h"

struct ble_stats ble_stats;

/* For inspection over SWD: the last command that failed, and its status. */
volatile uint16_t ble_fail_opcode;
volatile uint8_t ble_fail_status;

/* ---- Small helpers ---- */

static uint16_t get16(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = v;
    p[1] = v >> 8;
}

/* ---- GATT database ---- */

#define ATT_MTU_MAX 247u
#define ATT_MTU_MIN 23u

/* 128-bit UUIDs, least significant byte first as on air. */
#define NUS_UUID(b12) {0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, \
                       0x93, 0xf3, 0xa3, 0xb5, b12, 0x00, 0x40, 0x6e}
static const uint8_t uuid_nus[16] = NUS_UUID(0x01);
static const uint8_t uuid_rx[16] = NUS_UUID(0x02);
static const uint8_t uuid_tx[16] = NUS_UUID(0x03);
static const uint8_t uuid_base[16] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                                      0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

static const uint8_t t_primary[2] = {0x00, 0x28};
static const uint8_t t_char[2] = {0x03, 0x28};
static const uint8_t t_cccd[2] = {0x02, 0x29};
static const uint8_t t_name[2] = {0x00, 0x2a};
static const uint8_t t_appearance[2] = {0x01, 0x2a};

static const uint8_t v_gap[2] = {0x00, 0x18};
static const uint8_t v_gatt[2] = {0x01, 0x18};
static const uint8_t v_appearance[2] = {0x00, 0x00};

enum {
    H_GAP = 1, H_NAME_DECL, H_NAME, H_APPEARANCE_DECL, H_APPEARANCE,
    H_GATT,
    H_NUS, H_RX_DECL, H_RX, H_TX_DECL, H_TX, H_TX_CCCD,
    H_COUNT
};

#define PROP_READ 0x02
#define PROP_WRITE_NO_RSP 0x04
#define PROP_WRITE 0x08
#define PROP_NOTIFY 0x10

static const uint8_t v_name_decl[] = {PROP_READ, H_NAME, 0, 0x00, 0x2a};
static const uint8_t v_appearance_decl[] = {PROP_READ, H_APPEARANCE, 0, 0x01, 0x2a};
static uint8_t v_rx_decl[3 + 16] = {PROP_WRITE | PROP_WRITE_NO_RSP, H_RX, 0};
static uint8_t v_tx_decl[3 + 16] = {PROP_NOTIFY, H_TX, 0};
static uint8_t v_cccd[2];
static char v_name[27];

#define A_READ 1
#define A_WRITE 2

struct attr {
    const uint8_t *type;
    uint8_t type_len;           /* 2 or 16 */
    const uint8_t *value;
    uint16_t len;
    uint8_t flags;
};

static struct attr db[H_COUNT];  /* indexed by handle, [0] unused */

static void db_init(const char *name)
{
    memcpy(v_rx_decl + 3, uuid_rx, 16);
    memcpy(v_tx_decl + 3, uuid_tx, 16);
    strncpy(v_name, name, BLE_NAME_MAX);

    db[H_GAP] = (struct attr){t_primary, 2, v_gap, 2, A_READ};
    db[H_NAME_DECL] = (struct attr){t_char, 2, v_name_decl, sizeof(v_name_decl), A_READ};
    db[H_NAME] = (struct attr){t_name, 2, (const uint8_t *)v_name, strlen(v_name), A_READ};
    db[H_APPEARANCE_DECL] = (struct attr){t_char, 2, v_appearance_decl, sizeof(v_appearance_decl), A_READ};
    db[H_APPEARANCE] = (struct attr){t_appearance, 2, v_appearance, 2, A_READ};
    db[H_GATT] = (struct attr){t_primary, 2, v_gatt, 2, A_READ};
    db[H_NUS] = (struct attr){t_primary, 2, uuid_nus, 16, A_READ};
    db[H_RX_DECL] = (struct attr){t_char, 2, v_rx_decl, sizeof(v_rx_decl), A_READ};
    db[H_RX] = (struct attr){uuid_rx, 16, NULL, 0, A_WRITE};
    db[H_TX_DECL] = (struct attr){t_char, 2, v_tx_decl, sizeof(v_tx_decl), A_READ};
    db[H_TX] = (struct attr){uuid_tx, 16, NULL, 0, 0};
    db[H_TX_CCCD] = (struct attr){t_cccd, 2, v_cccd, 2, A_READ | A_WRITE};
}

/* Compare UUIDs, either of which may be the 16-bit short form. */
static bool uuid_eq(const uint8_t *a, unsigned alen, const uint8_t *b, unsigned blen)
{
    if (alen == blen) {
        return memcmp(a, b, alen) == 0;
    }
    if (alen == 16) {
        const uint8_t *t = a;
        a = b;
        b = t;
    }
    /* a is 16-bit, b is 128-bit */
    return memcmp(b, uuid_base, 12) == 0 && b[12] == a[0] && b[13] == a[1] &&
           b[14] == 0 && b[15] == 0;
}

static bool is_primary(unsigned h)
{
    return db[h].type == t_primary;
}

static unsigned group_end(unsigned h)
{
    unsigned e = h + 1;
    while (e < H_COUNT && !is_primary(e)) {
        e++;
    }
    return e - 1;
}

/* ---- HCI transport state ---- */

#define H4_CMD 0x01
#define H4_ACL 0x02
#define H4_EVT 0x04

#define NO_CONN 0xFFFFu

static struct {
    uint16_t handle;
    uint16_t mtu;
} conn = {NO_CONN, ATT_MTU_MIN};

static uint16_t acl_max_len = 27;
static uint8_t acl_total = 1, acl_credits = 1;
static unsigned poll_depth;

/* Synchronous command bookkeeping (init only). */
static uint16_t pending_opcode;
static bool pending_done;
static uint8_t pending_status;
static uint8_t pending_ret[16];

static void hci_send_cmd(uint16_t opcode, const void *params, uint8_t len)
{
    uint8_t head[4] = {H4_CMD, opcode, opcode >> 8, len};
    btctl_write(head, sizeof(head));
    btctl_write(params, len);
}

/* Returns the command's status byte, or 0xFF on timeout. */
static uint32_t hci_timeout_us = 500000;
volatile uint32_t ble_reset_us;     /* how long the first HCI Reset took */

static uint8_t hci_cmd(uint16_t opcode, const void *params, uint8_t len)
{
    pending_opcode = opcode;
    pending_done = false;
    hci_send_cmd(opcode, params, len);
    uint32_t t0 = board_micros();
    while (!pending_done) {
        ble_poll();
        if (board_micros() - t0 > hci_timeout_us) {
            pending_opcode = 0;
            ble_stats.hci_errors++;
            return 0xFF;
        }
    }
    pending_opcode = 0;
    return pending_status;
}

/* ---- ACL transmit queue, drained as the controller returns buffers ---- */

#define TXQ_N 16u
#define TXQ_ENTRY (1 + 4 + 4 + ATT_MTU_MAX)

static uint8_t txq[TXQ_N][TXQ_ENTRY];
static uint16_t txq_len[TXQ_N];
static unsigned txq_head, txq_tail;

static unsigned txq_free(void)
{
    return TXQ_N - 1 - ((txq_head - txq_tail) % TXQ_N);
}

static void txq_flush(void)
{
    while (acl_credits && txq_tail != txq_head) {
        btctl_write(txq[txq_tail], txq_len[txq_tail]);
        txq_tail = (txq_tail + 1) % TXQ_N;
        acl_credits--;
    }
}

static unsigned fragments(unsigned l2cap_len)
{
    return (l2cap_len + acl_max_len - 1) / acl_max_len;
}

/* Queue one L2CAP PDU, split into ACL packets. False if it doesn't fit. */
static bool l2cap_send(uint16_t cid, const uint8_t *data, uint16_t len)
{
    if (conn.handle == NO_CONN) {
        return false;
    }
    uint8_t pdu[4 + ATT_MTU_MAX];
    uint16_t total = 4 + len;
    if (total > sizeof(pdu) || fragments(total) > txq_free()) {
        ble_stats.tx_dropped++;
        return false;
    }
    put16(pdu, len);
    put16(pdu + 2, cid);
    memcpy(pdu + 4, data, len);

    uint16_t off = 0;
    while (off < total) {
        uint16_t n = total - off > acl_max_len ? acl_max_len : total - off;
        uint8_t *e = txq[txq_head];
        uint16_t pb = off ? 0x1000 : 0x0000;   /* continuation : first non-flushable */
        e[0] = H4_ACL;
        put16(e + 1, conn.handle | pb);
        put16(e + 3, n);
        memcpy(e + 5, pdu + off, n);
        txq_len[txq_head] = 5 + n;
        txq_head = (txq_head + 1) % TXQ_N;
        off += n;
    }
    txq_flush();
    return true;
}

/* ---- Received application data ---- */

#define RX_RING 4096u
static uint8_t rx_ring[RX_RING];
static unsigned rx_head, rx_tail;

static void rx_push(const uint8_t *p, unsigned n)
{
    ble_stats.rx_bytes += n;
    while (n--) {
        unsigned next = (rx_head + 1) % RX_RING;
        if (next == rx_tail) {
            ble_stats.rx_dropped++;
            continue;
        }
        rx_ring[rx_head] = *p++;
        rx_head = next;
    }
}

bool ble_read(uint8_t *byte)
{
    if (rx_tail == rx_head) {
        return false;
    }
    *byte = rx_ring[rx_tail];
    rx_tail = (rx_tail + 1) % RX_RING;
    return true;
}

/* ---- ATT server ---- */

#define CID_ATT 0x0004
#define CID_SIGNAL 0x0005
#define CID_SMP 0x0006

enum {
    ATT_ERROR_RSP = 0x01,
    ATT_MTU_REQ = 0x02, ATT_MTU_RSP,
    ATT_FIND_INFO_REQ = 0x04, ATT_FIND_INFO_RSP,
    ATT_FIND_BY_TYPE_REQ = 0x06, ATT_FIND_BY_TYPE_RSP,
    ATT_READ_BY_TYPE_REQ = 0x08, ATT_READ_BY_TYPE_RSP,
    ATT_READ_REQ = 0x0A, ATT_READ_RSP,
    ATT_READ_BLOB_REQ = 0x0C, ATT_READ_BLOB_RSP,
    ATT_READ_BY_GROUP_REQ = 0x10, ATT_READ_BY_GROUP_RSP,
    ATT_WRITE_REQ = 0x12, ATT_WRITE_RSP,
    ATT_NOTIFY = 0x1B,
    ATT_CONFIRM = 0x1E,
    ATT_WRITE_CMD = 0x52,
};

enum {
    ERR_INVALID_HANDLE = 0x01,
    ERR_READ_NOT_PERMITTED = 0x02,
    ERR_WRITE_NOT_PERMITTED = 0x03,
    ERR_INVALID_PDU = 0x04,
    ERR_REQ_NOT_SUPPORTED = 0x06,
    ERR_INVALID_OFFSET = 0x07,
    ERR_NOT_FOUND = 0x0A,
    ERR_INVALID_LENGTH = 0x0D,
    ERR_UNSUPPORTED_GROUP = 0x10,
};

static void att_error(uint8_t req, uint16_t handle, uint8_t err)
{
    uint8_t r[5] = {ATT_ERROR_RSP, req, handle, handle >> 8, err};
    l2cap_send(CID_ATT, r, sizeof(r));
}

/* Parse start/end handles; sends the error itself. */
static bool att_range(uint8_t op, const uint8_t *p, unsigned *start, unsigned *end)
{
    *start = get16(p);
    *end = get16(p + 2);
    if (*start == 0 || *start > *end) {
        att_error(op, *start, ERR_INVALID_HANDLE);
        return false;
    }
    if (*end >= H_COUNT) {
        *end = H_COUNT - 1;
    }
    return true;
}

static void att_write(unsigned h, const uint8_t *v, unsigned n)
{
    if (h == H_RX) {
        rx_push(v, n);
    } else if (h == H_TX_CCCD && n == 2) {
        memcpy(v_cccd, v, 2);
    }
}

static void att_handle(const uint8_t *p, unsigned len)
{
    uint8_t r[ATT_MTU_MAX];
    unsigned mtu = conn.mtu, rl = 0, start, end;
    uint8_t op = p[0];

    if (len < 1) {
        return;
    }

    switch (op) {
    case ATT_MTU_REQ: {
        if (len != 3) {
            att_error(op, 0, ERR_INVALID_PDU);
            return;
        }
        unsigned client = get16(p + 1);
        conn.mtu = client < ATT_MTU_MIN ? ATT_MTU_MIN : client > ATT_MTU_MAX ? ATT_MTU_MAX : client;
        ble_stats.mtu = conn.mtu;
        r[0] = ATT_MTU_RSP;
        put16(r + 1, ATT_MTU_MAX);
        rl = 3;
        break;
    }

    case ATT_FIND_INFO_REQ: {
        if (len != 5) {
            att_error(op, 0, ERR_INVALID_PDU);
            return;
        }
        if (!att_range(op, p + 1, &start, &end)) {
            return;
        }
        if (start >= H_COUNT) {
            att_error(op, start, ERR_NOT_FOUND);
            return;
        }
        unsigned tl = db[start].type_len;
        r[0] = ATT_FIND_INFO_RSP;
        r[1] = tl == 2 ? 1 : 2;
        rl = 2;
        for (unsigned h = start; h <= end && db[h].type_len == tl && rl + 2 + tl <= mtu; h++) {
            put16(r + rl, h);
            memcpy(r + rl + 2, db[h].type, tl);
            rl += 2 + tl;
        }
        break;
    }

    case ATT_FIND_BY_TYPE_REQ: {
        if (len < 7) {
            att_error(op, 0, ERR_INVALID_PDU);
            return;
        }
        if (!att_range(op, p + 1, &start, &end)) {
            return;
        }
        const uint8_t *val = p + 7;
        unsigned vl = len - 7;
        r[0] = ATT_FIND_BY_TYPE_RSP;
        rl = 1;
        if (get16(p + 5) == 0x2800) {
            for (unsigned h = start; h <= end && rl + 4 <= mtu; h++) {
                if (is_primary(h) && uuid_eq(db[h].value, db[h].len, val, vl)) {
                    put16(r + rl, h);
                    put16(r + rl + 2, group_end(h));
                    rl += 4;
                }
            }
        }
        if (rl == 1) {
            att_error(op, start, ERR_NOT_FOUND);
            return;
        }
        break;
    }

    case ATT_READ_BY_TYPE_REQ:
    case ATT_READ_BY_GROUP_REQ: {
        if (len != 7 && len != 21) {
            att_error(op, 0, ERR_INVALID_PDU);
            return;
        }
        if (!att_range(op, p + 1, &start, &end)) {
            return;
        }
        const uint8_t *type = p + 5;
        unsigned tl = len - 5;
        bool group = op == ATT_READ_BY_GROUP_REQ;
        if (group && !uuid_eq(type, tl, t_primary, 2)) {
            att_error(op, start, ERR_UNSUPPORTED_GROUP);
            return;
        }
        unsigned hdr = group ? 4 : 2, entry = 0;
        r[0] = op + 1;
        rl = 2;
        for (unsigned h = start; h <= end; h++) {
            if (!uuid_eq(db[h].type, db[h].type_len, type, tl)) {
                continue;
            }
            if (!(db[h].flags & A_READ)) {
                if (rl == 2) {
                    att_error(op, h, ERR_READ_NOT_PERMITTED);
                    return;
                }
                break;
            }
            unsigned vl = db[h].len;
            unsigned max = mtu - 2 - hdr;
            if (max > 253 - hdr) {
                max = 253 - hdr;
            }
            if (vl > max) {
                vl = max;
            }
            if (entry == 0) {
                entry = hdr + vl;
            } else if (hdr + vl != entry || rl + entry > mtu) {
                break;
            }
            put16(r + rl, h);
            if (group) {
                put16(r + rl + 2, group_end(h));
            }
            memcpy(r + rl + hdr, db[h].value, vl);
            rl += entry;
        }
        if (rl == 2) {
            att_error(op, start, ERR_NOT_FOUND);
            return;
        }
        r[1] = entry;
        break;
    }

    case ATT_READ_REQ:
    case ATT_READ_BLOB_REQ: {
        unsigned need = op == ATT_READ_REQ ? 3 : 5;
        if (len != need) {
            att_error(op, 0, ERR_INVALID_PDU);
            return;
        }
        unsigned h = get16(p + 1);
        unsigned off = op == ATT_READ_BLOB_REQ ? get16(p + 3) : 0;
        if (h == 0 || h >= H_COUNT) {
            att_error(op, h, ERR_INVALID_HANDLE);
            return;
        }
        if (!(db[h].flags & A_READ)) {
            att_error(op, h, ERR_READ_NOT_PERMITTED);
            return;
        }
        if (off > db[h].len) {
            att_error(op, h, ERR_INVALID_OFFSET);
            return;
        }
        unsigned n = db[h].len - off;
        if (n > mtu - 1) {
            n = mtu - 1;
        }
        r[0] = op + 1;
        memcpy(r + 1, db[h].value + off, n);
        rl = 1 + n;
        break;
    }

    case ATT_WRITE_REQ:
    case ATT_WRITE_CMD: {
        if (len < 3) {
            if (op == ATT_WRITE_REQ) {
                att_error(op, 0, ERR_INVALID_PDU);
            }
            return;
        }
        unsigned h = get16(p + 1);
        uint8_t err = 0;
        if (h == 0 || h >= H_COUNT) {
            err = ERR_INVALID_HANDLE;
        } else if (!(db[h].flags & A_WRITE)) {
            err = ERR_WRITE_NOT_PERMITTED;
        } else if (h == H_TX_CCCD && len != 5) {
            err = ERR_INVALID_LENGTH;
        } else {
            att_write(h, p + 3, len - 3);
        }
        if (op == ATT_WRITE_CMD) {
            return;
        }
        if (err) {
            att_error(op, h, err);
            return;
        }
        r[0] = ATT_WRITE_RSP;
        rl = 1;
        break;
    }

    case ATT_CONFIRM:
        return;

    default:
        if (!(op & 0x40)) {      /* commands get no reply */
            att_error(op, 0, ERR_REQ_NOT_SUPPORTED);
        }
        return;
    }
    l2cap_send(CID_ATT, r, rl);
}

/*
 * Ask for a shorter connection interval than the central's default (macOS
 * picks 30 ms). Apple's accessory guidelines want min >= 15 ms and
 * max >= min + 15 ms.
 */
static void request_conn_params(void)
{
    uint8_t r[12] = {0x12, 0x01, 8, 0};     /* connection parameter update request */
    put16(r + 4, 12);                       /* min interval, 15 ms */
    put16(r + 6, 24);                       /* max interval, 30 ms */
    put16(r + 8, 0);                        /* latency */
    put16(r + 10, 400);                     /* supervision timeout, 4 s */
    ble_stats.param_result = 0xFFFF;
    l2cap_send(CID_SIGNAL, r, sizeof(r));
}

/* LE signalling: reject the requests we don't implement. */
static void signal_handle(const uint8_t *p, unsigned len)
{
    if (len < 4) {
        return;
    }
    uint8_t code = p[0], id = p[1];
    switch (code) {
    case 0x13:  /* connection parameter update response */
        if (len >= 6) {
            ble_stats.param_result = get16(p + 4);
        }
        break;
    case 0x06:  /* disconnection request */
    case 0x12:  /* connection parameter update request */
    case 0x14:  /* LE credit based connection request */
    case 0x17:  /* credit based connection request */
    case 0x19:  /* credit based reconfigure request */
    {
        uint8_t r[6] = {0x01, id, 2, 0, 0, 0};   /* command not understood */
        l2cap_send(CID_SIGNAL, r, sizeof(r));
        break;
    }
    default:
        break;
    }
}

static void smp_handle(const uint8_t *p, unsigned len)
{
    if (len >= 1 && p[0] == 0x01) {     /* pairing request */
        uint8_t r[2] = {0x05, 0x05};    /* pairing failed: pairing not supported */
        l2cap_send(CID_SMP, r, sizeof(r));
    }
}

/* ---- ACL receive and L2CAP reassembly ---- */

static uint8_t l2_buf[4 + ATT_MTU_MAX + 8];
static unsigned l2_len, l2_need;

static void acl_handle(const uint8_t *p, unsigned len)
{
    if (len < 4) {
        return;
    }
    uint16_t hf = get16(p);
    unsigned dl = get16(p + 2);
    const uint8_t *d = p + 4;
    if ((hf & 0x0FFF) != conn.handle || dl + 4 > len) {
        return;
    }
    if (((hf >> 12) & 3) != 1) {        /* start of a PDU */
        if (dl < 4) {
            return;
        }
        l2_need = 4 + get16(d);
        l2_len = 0;
        if (l2_need > sizeof(l2_buf)) {
            l2_need = 0;
            ble_stats.hci_errors++;
            return;
        }
    } else if (!l2_need) {
        return;
    }
    if (l2_len + dl > l2_need) {
        l2_need = 0;
        ble_stats.hci_errors++;
        return;
    }
    memcpy(l2_buf + l2_len, d, dl);
    l2_len += dl;
    if (l2_len < l2_need) {
        return;
    }
    l2_need = 0;
    uint16_t cid = get16(l2_buf + 2);
    const uint8_t *pdu = l2_buf + 4;
    unsigned pl = l2_len - 4;
    if (cid == CID_ATT) {
        att_handle(pdu, pl);
    } else if (cid == CID_SIGNAL) {
        signal_handle(pdu, pl);
    } else if (cid == CID_SMP) {
        smp_handle(pdu, pl);
    }
}

/* ---- HCI events ---- */

static bool adv_wanted = true;      /* advertise whenever not connected */
static bool ble_ready;              /* ble_init() finished */

static void advertise(bool on)
{
    uint8_t enable = on;
    hci_send_cmd(0x200A, &enable, 1);    /* LE Set Advertising Enable */
}

static void connected(uint16_t handle, uint16_t interval)
{
    conn.handle = handle;
    conn.mtu = ATT_MTU_MIN;
    memset(v_cccd, 0, sizeof(v_cccd));
    l2_need = 0;
    ble_stats.connections++;
    ble_stats.mtu = conn.mtu;
    ble_stats.conn_interval = interval;
    ble_stats.ll_tx_octets = ble_stats.ll_rx_octets = 27;
    printf("BLE: connected, handle %u, interval %u.%02u ms\r\n", handle,
           interval * 5 / 4, interval * 125 % 100);
    request_conn_params();
}

static void event_handle(const uint8_t *p, unsigned len)
{
    if (len < 2 || len - 2 < p[1]) {
        return;
    }
    uint8_t code = p[0];
    const uint8_t *e = p + 2;
    unsigned el = p[1];

    switch (code) {
    case 0x0E:  /* Command Complete */
        if (el >= 4 && get16(e + 1) == pending_opcode && pending_opcode) {
            pending_status = e[3];
            unsigned n = el - 3 > sizeof(pending_ret) ? sizeof(pending_ret) : el - 3;
            memcpy(pending_ret, e + 3, n);
            pending_done = true;
        }
        break;

    case 0x0F:  /* Command Status */
        if (el >= 4 && get16(e + 2) == pending_opcode && pending_opcode) {
            pending_status = e[0];
            pending_done = true;
        }
        break;

    case 0x13:  /* Number Of Completed Packets */
        for (unsigned i = 0; i < e[0] && 1 + 4 * i + 4 <= el; i++) {
            unsigned c = acl_credits + get16(e + 1 + 4 * i + 2);
            acl_credits = c > acl_total ? acl_total : c;
        }
        break;

    case 0x05:  /* Disconnection Complete */
        if (el >= 4 && get16(e + 1) == conn.handle) {
            printf("BLE: disconnected, reason 0x%02x\r\n", e[3]);
            conn.handle = NO_CONN;
            txq_head = txq_tail = 0;
            acl_credits = acl_total;
            if (adv_wanted) {
                advertise(true);
            }
        }
        break;

    case 0x3E:  /* LE Meta */
        switch (e[0]) {
        case 0x01:  /* Connection Complete */
            if (el >= 19 && e[1] == 0) {
                connected(get16(e + 2), get16(e + 12));
            }
            break;
        case 0x0A:  /* Enhanced Connection Complete */
            if (el >= 31 && e[1] == 0) {
                connected(get16(e + 2), get16(e + 24));
            }
            break;
        case 0x03:  /* Connection Update Complete */
            if (el >= 10 && e[1] == 0) {
                ble_stats.conn_interval = get16(e + 4);
            }
            break;
        case 0x07:  /* Data Length Change */
            if (el >= 11) {
                ble_stats.ll_tx_octets = get16(e + 3);
                ble_stats.ll_rx_octets = get16(e + 7);
            }
            break;
        case 0x05: {    /* Long Term Key Request: we never pair */
            uint8_t h[2] = {e[1], e[2]};
            hci_send_cmd(0x201B, h, 2);
            break;
        }
        case 0x06: {    /* Remote Connection Parameter Request: accept */
            if (el >= 11) {
                uint8_t r[14];
                memcpy(r, e + 1, 10);            /* handle, min, max, latency, timeout */
                memset(r + 10, 0, 4);            /* CE lengths */
                hci_send_cmd(0x2020, r, sizeof(r));
            }
            break;
        }
        default:
            break;
        }
        break;

    default:
        break;
    }
}

/* ---- H4 framing ---- */

static uint8_t h4_buf[4 + 1024];
static unsigned h4_len, h4_need;
static uint8_t h4_type;
static bool h4_skip;

static void h4_byte(uint8_t b)
{
    if (h4_type == 0) {
        if (b == H4_EVT || b == H4_ACL) {
            h4_type = b;
            h4_len = 0;
            h4_need = b == H4_EVT ? 2 : 4;
            h4_skip = false;
        } else {
            ble_stats.hci_errors++;
        }
        return;
    }
    if (!h4_skip) {
        h4_buf[h4_len] = b;
    }
    h4_len++;
    if (h4_len < h4_need) {
        return;
    }
    unsigned hdr = h4_type == H4_EVT ? 2 : 4;
    if (h4_len == hdr) {
        unsigned body = h4_type == H4_EVT ? h4_buf[1] : get16(h4_buf + 2);
        h4_need = hdr + body;
        if (h4_need > sizeof(h4_buf)) {
            h4_skip = true;
            ble_stats.hci_errors++;
        }
        if (body) {
            return;
        }
    }
    if (!h4_skip) {
        if (h4_type == H4_EVT) {
            event_handle(h4_buf, h4_len);
        } else {
            acl_handle(h4_buf, h4_len);
        }
    }
    h4_type = 0;
}

void ble_poll(void)
{
    poll_depth++;
    uint8_t b;
    for (unsigned budget = 4096; budget && btctl_read(&b); budget--) {
        h4_byte(b);
    }
    txq_flush();
    poll_depth--;
}

bool ble_connected(void)
{
    return conn.handle != NO_CONN;
}

void ble_write(const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len) {
        if (!ble_connected() || !(v_cccd[0] & 1)) {
            ble_stats.tx_dropped++;
            return;
        }
        unsigned n = conn.mtu - 3;
        if (n > len) {
            n = len;
        }
        uint8_t pdu[ATT_MTU_MAX];
        pdu[0] = ATT_NOTIFY;
        put16(pdu + 1, H_TX);
        memcpy(pdu + 3, p, n);
        /* Wait for queue space, unless called from inside ble_poll(). */
        uint32_t t0 = board_micros();
        while (fragments(4 + 3 + n) > txq_free() && poll_depth == 0 &&
               board_micros() - t0 < 200000) {
            ble_poll();
        }
        if (!l2cap_send(CID_ATT, pdu, 3 + n)) {
            return;
        }
        p += n;
        len -= n;
    }
}

/* ---- Initialisation ---- */

static bool cmd_ok(const char *what, uint16_t opcode, const void *params, uint8_t len)
{
    uint8_t status = hci_cmd(opcode, params, len);
    if (status) {
        ble_fail_opcode = opcode;
        ble_fail_status = status;
        printf("BLE: %s failed, status 0x%02x\r\n", what, status);
        return false;
    }
    return true;
}

static void set_name(const char *name)
{
    memset(v_name, 0, sizeof(v_name));
    strncpy(v_name, name, BLE_NAME_MAX);
    db[H_NAME].len = strlen(v_name);
}

/* Flags and the complete local name. */
static bool set_adv_data(void)
{
    uint8_t adv[32] = {0};
    unsigned nl = strlen(v_name);
    adv[1] = 2;  adv[2] = 0x01; adv[3] = 0x06;             /* flags: LE general, no BR/EDR */
    adv[4] = nl + 1; adv[5] = 0x09;                         /* complete local name */
    memcpy(adv + 6, v_name, nl);
    adv[0] = 3 + 2 + nl;
    return cmd_ok("advertising data", 0x2008, adv, sizeof(adv));
}

void ble_disconnect(void)
{
    if (conn.handle != NO_CONN) {
        uint8_t p[3] = {conn.handle, conn.handle >> 8, 0x13};  /* remote user terminated */
        hci_send_cmd(0x0406, p, sizeof(p));
    }
}

bool ble_advertise(const char *name)
{
    if (!ble_ready) {
        return false;
    }
    if (!name) {
        adv_wanted = false;
        uint8_t off = 0;
        cmd_ok("advertising disable", 0x200A, &off, 1);
        ble_disconnect();
        printf("BLE: advertising off\r\n");
        return true;
    }
    bool renamed = strncmp(name, v_name, BLE_NAME_MAX) != 0;
    if (renamed) {
        set_name(name);
        if (!set_adv_data()) {
            return false;
        }
    }
    if (!adv_wanted || renamed) {
        printf("BLE: advertising as \"%s\"\r\n", v_name);
    }
    adv_wanted = true;
    if (conn.handle == NO_CONN) {
        uint8_t on = 1;
        /* "Command disallowed" if it's already on, which is fine. */
        hci_cmd(0x200A, &on, 1);
    }
    return true;
}

bool ble_random(uint8_t out[8])
{
    if (!ble_ready || hci_cmd(0x2018, NULL, 0) != 0) {    /* LE Rand */
        return false;
    }
    memcpy(out, pending_ret + 1, 8);
    return true;
}

bool ble_init(const char *name)
{
    /* Random static address (top two bits set), least significant byte first. */
    static const uint8_t addr[6] = {0x01, 0xD0, 0x12, 0x00, 0x5A, 0xC2};

    adv_wanted = name != NULL;
    db_init(name ? name : "H12D0");
    if (!btctl_boot(addr)) {
        printf("BLE: controller boot failed: %s\r\n", btctl_error);
        return false;
    }
    printf("BLE: controller running, ROM id 0x%02x\r\n", btctl_rom_id);

    /* The controller emits a burst of vendor events while it starts up and
     * may take a while to answer the first command. */
    hci_timeout_us = 3000000;
    uint32_t t0 = board_micros();
    bool reset_ok = cmd_ok("reset", 0x0C03, NULL, 0);
    ble_reset_us = board_micros() - t0;
    hci_timeout_us = 500000;
    if (!reset_ok) {
        return false;
    }
    printf("BLE: HCI reset took %lu ms\r\n", (unsigned long)(ble_reset_us / 1000));

    if (cmd_ok("read version", 0x1001, NULL, 0)) {
        printf("BLE: HCI version %u rev 0x%04x, LMP %u, manufacturer 0x%04x\r\n",
               pending_ret[1], get16(pending_ret + 2), pending_ret[4], get16(pending_ret + 5));
    }

    /* Default events plus LE Meta (bit 61). */
    static const uint8_t evmask[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x20};
    cmd_ok("set event mask", 0x0C01, evmask, 8);
    /* LE: connection complete ... remote connection parameter request, data length change. */
    static const uint8_t le_evmask[8] = {0x7F, 0, 0, 0, 0, 0, 0, 0};
    cmd_ok("set LE event mask", 0x2001, le_evmask, 8);

    if (cmd_ok("LE read buffer size", 0x2002, NULL, 0) && get16(pending_ret + 1)) {
        acl_max_len = get16(pending_ret + 1);
        acl_total = pending_ret[3];
    } else if (cmd_ok("read buffer size", 0x1005, NULL, 0)) {
        acl_max_len = get16(pending_ret + 1);
        acl_total = get16(pending_ret + 4);
    }
    if (acl_total == 0) {
        acl_total = 1;
    }
    if (acl_max_len > 4 + ATT_MTU_MAX) {
        acl_max_len = 4 + ATT_MTU_MAX;
    }
    acl_credits = acl_total;
    printf("BLE: ACL buffers %u x %u bytes\r\n", acl_total, acl_max_len);

    static const uint8_t data_len[4] = {251, 0, 0x48, 0x08};  /* 251 bytes, 2120 us */
    cmd_ok("suggested data length", 0x2024, data_len, 4);

    cmd_ok("set random address", 0x2005, addr, 6);

    static const uint8_t adv_params[15] = {
        0xA0, 0x00, 0xA0, 0x00,     /* 100 ms interval */
        0x00,                       /* ADV_IND: connectable, scannable */
        0x01,                       /* own address: random */
        0x00, 0, 0, 0, 0, 0, 0,     /* peer (unused) */
        0x07,                       /* all three channels */
        0x00,                       /* no filter */
    };
    if (!cmd_ok("advertising parameters", 0x2006, adv_params, sizeof(adv_params))) {
        return false;
    }

    if (!set_adv_data()) {
        return false;
    }

    uint8_t scan_rsp[32] = {0};
    scan_rsp[0] = 18;
    scan_rsp[1] = 17; scan_rsp[2] = 0x07;                   /* complete 128-bit UUID list */
    memcpy(scan_rsp + 3, uuid_nus, 16);
    cmd_ok("scan response data", 0x2009, scan_rsp, sizeof(scan_rsp));

    ble_ready = true;
    if (!adv_wanted) {
        return true;
    }
    uint8_t on = 1;
    if (!cmd_ok("advertising enable", 0x200A, &on, 1)) {
        return false;
    }
    printf("BLE: advertising as \"%s\"\r\n", v_name);
    return true;
}
