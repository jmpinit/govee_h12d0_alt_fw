#ifndef H12D0_BLE_H
#define H12D0_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * A minimal BLE peripheral on top of raw HCI (docs/lamp-firmware.md): connectable
 * advertising, and a GATT server with one service, a byte pipe laid out like
 * the Nordic UART Service. Bytes the central writes to the RX characteristic
 * come out of ble_read(); ble_write() sends notifications on TX.
 *
 * Everything runs from ble_poll() in the main loop. Only the UART0 receive
 * interrupt (firmware/btctl.c) runs asynchronously.
 */

#define BLE_NUS_SERVICE "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define BLE_NUS_RX "6e400002-b5a3-f393-e0a9-e50e24dcca9e"   /* central -> device */
#define BLE_NUS_TX "6e400003-b5a3-f393-e0a9-e50e24dcca9e"   /* device -> central */

/* Longest advertised name: 31 bytes of advertising data less flags and header. */
#define BLE_NAME_MAX 26

/* Boot the controller and start advertising under `name` (NULL: not yet). */
bool ble_init(const char *name);

/*
 * Advertise under `name` whenever no central is connected, or stop
 * advertising and drop any connection (name == NULL).
 */
bool ble_advertise(const char *name);

/* Drop the current connection, if any. */
void ble_disconnect(void);

/* 8 bytes from the controller's random number generator (HCI LE Rand). */
bool ble_random(uint8_t out[8]);

/* Handle whatever the controller has sent. Call often. */
void ble_poll(void);

bool ble_read(uint8_t *byte);

/*
 * Send as notifications, split to the negotiated MTU. Drops the data if no
 * central is connected or it hasn't enabled notifications.
 */
void ble_write(const void *data, size_t len);

bool ble_connected(void);

struct ble_stats {
    uint32_t connections;
    uint32_t rx_bytes;          /* written to RX by the central */
    uint32_t rx_dropped;        /* lost to a full ble_read() buffer */
    uint32_t tx_dropped;        /* notifications not sent */
    uint32_t hci_errors;        /* malformed H4 packets, failed commands */
    uint16_t mtu;
    uint16_t conn_interval;     /* 1.25 ms units */
    uint16_t ll_tx_octets;      /* link layer payload sizes after data length update */
    uint16_t ll_rx_octets;
    uint16_t param_result;      /* reply to our connection parameter request, 0 = accepted */
};
extern struct ble_stats ble_stats;

#endif
