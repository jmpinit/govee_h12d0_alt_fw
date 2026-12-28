#ifndef LAMP_PROTO_H
#define LAMP_PROTO_H

/* Message types inside a session (docs/secure-protocol.md#messages). */

enum op {
    OP_PING = 0x00,
    OP_STATUS = 0x01,
    OP_TIME_SET = 0x02,
    OP_PROG_BEGIN = 0x10,
    OP_PROG_CHUNK = 0x11,
    OP_PROG_COMMIT = 0x12,
    OP_PROG_GET = 0x13,
    OP_PROG_BUILTIN = 0x14,
    OP_PROG_RESTART = 0x15,
    OP_SCHEMA = 0x20,
    OP_PARAMS_GET = 0x21,
    OP_PARAMS_SET = 0x22,
    OP_INPUTS_GET = 0x23,
    OP_PUSH = 0x30,
    OP_LOGS = 0x40,
    OP_KEYS_LIST = 0x50,
    OP_KEYS_ADD = 0x51,
    OP_KEYS_REMOVE = 0x52,
    OP_SETTINGS_GET = 0x60,
    OP_SETTINGS_SET = 0x61,
    OP_WIFI_SET = 0x62,
    OP_WIFI_RETRY = 0x63,
    OP_PREVIEW = 0x70,
    OP_PREVIEW_STOP = 0x71,
    OP_PROV_INFO = 0x7A,
    OP_PROV_KEY = 0x7B,
    OP_PROV_APPLY = 0x7C,
};

/*
 * Device -> client: a response is the request's op | RESPONSE, then a status.
 * Requests are all below 0x7F, so EVENT can't be mistaken for a response.
 */
#define RESPONSE 0x80
#define EVENT 0x7F
#define EVENT_PROV 0x01

enum status {
    ST_OK = 0,
    ST_BAD_REQUEST = 1,
    ST_FORBIDDEN = 2,
    ST_NOT_FOUND = 3,
    ST_BUSY = 4,
    ST_FAILED = 5,
};

enum prov_event { PROV_JOINING = 1, PROV_CONNECTED = 2, PROV_FAILED = 3, PROV_DONE = 4 };

#endif
