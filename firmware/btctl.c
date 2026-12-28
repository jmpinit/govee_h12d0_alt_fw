/*
 * Bluetooth controller boot and HCI transport (docs/lamp-firmware.md).
 *
 * The boot sequence follows the vendor SDK's examples/common/btdm/controller.c
 * (controller_start()), without FreeRTOS or the flash key-value store:
 *
 *   1. Pulse the controller's reset (PMU pin 1) and drop the 3.3 V IO LDO to
 *      1.9 V for the duration of the boot, as the SDK does.
 *   2. At 115200 baud, wait for the ROM's "freqchip", answer "FR1010OK",
 *      expect "ok".
 *   3. Enable the controller's RAM and exchange memory clocks through its
 *      SWD port, which the SDK's SWD.c bit-bangs on PMU pins 8 and 9.
 *   4. Read a ROM word to tell the rev B and rev C ROMs apart.
 *   5. Switch to 921600 baud, write the matching patch image to the
 *      controller's RAM, then a parameter block ("freq" TLVs "chip") to the
 *      exchange memory at 0x40014000, and start the image.
 *
 * After that UART0 carries H4 HCI at BTCTL_HCI_BAUD with RTS/CTS.
 */

#include "btctl.h"

#include <string.h>

#include "board.h"
#include "fr30xx.h"
#include "SWD.h"

/* Patch images for the controller's two ROM revisions, from the SDK. */
#ifndef BTCTL_REVC_ONLY
extern const uint8_t controller_code_buffer[];        /* rev B ROM */
#endif
extern const uint8_t controller_code_revc_buffer[];   /* rev C ROM */

#define BOOT_OP_WRITE 0x04
#define BOOT_OP_WRITE_ACK 0x05
#define BOOT_OP_READ 0x0A
#define BOOT_OP_BAUD 0x12
#define BOOT_OP_BAUD_ACK 0x13
#define BOOT_OP_RUN 0x2B
#define BOOT_OP_RUN_ACK 0x2C
#define BOOT_BAUD_921600 11

#define EXCHANGE_MEM 0x40014000u

enum controller_param {
    PARAM_BAUDRATE = 0x01,
    PARAM_KEY = 0x02,
    PARAM_BT_ADDR = 0x03,
    PARAM_BLE_ADDR = 0x04,
    PARAM_TX_POWER = 0x05,
    PARAM_CAPABILITIES = 0x08,
    PARAM_LL_PKT_SIZE = 0x0B,
};

/* Feature bits the SDK passes as the "key" parameter when no link keys are stored. */
static const uint8_t internal_param[] = {
    0x41, 0x08, 0xaf, 0x2a, 0x4d, 0xda, 0xcb, 0x2d, 0x5b, 0x87,
};

/* coded PHY off, 10 connections, 2 advertising sets, ..., buffer counts */
static const uint8_t bb_capabilities[] = {0x00, 10, 2, 37, 0x00, 8, 8, 6, 6};

/* tx_len, tx_time, rx_len, rx_time: 251 bytes / 2120 us each way */
static const uint8_t ll_pkt_size[] = {251, 0, 0x48, 0x08, 251, 0, 0x48, 0x08};

#define TX_POWER_0DBM 3

const char *btctl_error;
uint8_t btctl_rom_id;
volatile uint32_t btctl_rx_overruns;
volatile uint32_t btctl_rx_bytes;
/* The first bytes received over HCI, for inspection over SWD. */
volatile uint8_t btctl_trace[512];

#define LSR_DR (1u << 0)
#define LSR_OE (1u << 1)

/* ---- Polled UART0 for the bootloader ---- */

static UART_HandleTypeDef uart0;

static void uart0_config(uint32_t baud)
{
    memset(&uart0, 0, sizeof(uart0));
    uart0.UARTx = UART0;
    uart0.Init.BaudRate = baud;
    uart0.Init.DataLength = UART_DATA_LENGTH_8BIT;
    uart0.Init.StopBits = UART_STOPBITS_1;
    uart0.Init.Parity = UART_PARITY_NONE;
    uart0.Init.FIFO_Mode = UART_FIFO_ENABLE;
    uart_init(&uart0);
}

static void boot_tx(const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len--) {
        while (__UART_IS_TxFIFO_FULL(UART0)) {
        }
        __UART_WRITE_FIFO(UART0, *p++);
    }
}

static bool boot_rx(uint8_t *p, size_t len, uint32_t timeout_us)
{
    uint32_t t0 = board_micros();
    while (len) {
        if (UART0->LSR.LSR_DWORD & LSR_DR) {
            *p++ = (uint8_t)UART0->DATA_DLL.DATA;
            len--;
        } else if (board_micros() - t0 > timeout_us) {
            return false;
        }
    }
    return true;
}

/* Send opcode | addr | len | data, expect a 7-byte reply starting with ack. */
static bool boot_cmd(uint8_t op, uint32_t addr, const void *data, uint16_t len, uint8_t ack)
{
    uint8_t head[7] = {op, addr, addr >> 8, addr >> 16, addr >> 24, len, len >> 8};
    uint8_t reply[7];
    boot_tx(head, sizeof(head));
    boot_tx(data, len);
    return boot_rx(reply, sizeof(reply), 200000) && reply[0] == ack;
}

static bool boot_write(uint32_t dst, const uint8_t *src, uint32_t len)
{
    while (len) {
        uint16_t n = len > 256 ? 256 : len;
        if (!boot_cmd(BOOT_OP_WRITE, dst, src, n, BOOT_OP_WRITE_ACK)) {
            return false;
        }
        dst += n;
        src += n;
        len -= n;
    }
    return true;
}

static uint8_t *put_param(uint8_t *p, uint8_t type, const void *value, uint16_t len)
{
    *p++ = type;
    *p++ = len;
    *p++ = len >> 8;
    memcpy(p, value, len);
    return p + len;
}

static bool boot_sequence(const uint8_t ble_addr[6])
{
    uint8_t buf[12];

    /* 2. Handshake with the ROM bootloader. */
    memset(buf, 0, sizeof(buf));
    uint32_t t0 = board_micros();
    while (memcmp(buf, "freqchip", 8)) {
        memmove(buf, buf + 1, 7);
        if (!boot_rx(&buf[7], 1, 500000) || board_micros() - t0 > 1000000) {
            btctl_error = "no 'freqchip' from controller ROM";
            return false;
        }
    }
    boot_tx("FR1010OK", 8);
    if (!boot_rx(buf, 2, 200000) || memcmp(buf, "ok", 2)) {
        btctl_error = "controller ROM didn't acknowledge";
        return false;
    }

    /* 3. Enable the controller's cache and exchange memory clocks. */
    SWD_W_SystemReg();

    /* 4. Read 4 bytes at 0x00000004 (the ROM's reset vector). */
    uint8_t read_req[7] = {BOOT_OP_READ, 4, 0, 0, 0, 4, 0};
    boot_tx(read_req, sizeof(read_req));
    if (!boot_rx(buf, 11, 200000)) {
        btctl_error = "ROM read timed out";
        return false;
    }
    btctl_rom_id = buf[7];
    const uint8_t *image;
    if (btctl_rom_id == 0x79) {
        image = controller_code_revc_buffer;
#ifndef BTCTL_REVC_ONLY
    } else if (btctl_rom_id == 0x75) {
        image = controller_code_buffer;
#endif
    } else {
        btctl_error = "unknown controller ROM";
        return false;
    }

    /* 5. 921600 baud for the upload. */
    uint8_t baud_req[7] = {BOOT_OP_BAUD, BOOT_BAUD_921600, 0, 0, 0, 0, 0};
    boot_tx(baud_req, sizeof(baud_req));
    if (!boot_rx(buf, 7, 200000) || buf[0] != BOOT_OP_BAUD_ACK) {
        btctl_error = "baud change refused";
        return false;
    }
    while (!(UART0->USR.TFE)) {
    }
    uart0.Init.BaudRate = 921600;
    uart_config_baudRate(&uart0);
    system_delay_us(5000);

    /* Image: 16-byte container header, then {dst, len, data} segments. */
    const uint8_t *seg = image + 16;
    uint32_t dst, len;
    memcpy(&dst, seg, 4);
    memcpy(&len, seg + 4, 4);
    if (!boot_write(dst, seg + 8, len)) {
        btctl_error = "image upload failed";
        return false;
    }
    uint32_t entry = dst;
    seg += 8 + len;

    uint8_t params[128];
    uint8_t *p = params;
    uint32_t hci_baud = BTCTL_HCI_BAUD;
    uint8_t tx_power = TX_POWER_0DBM;
    memcpy(p, "freq", 4);
    p += 4;
    p = put_param(p, PARAM_BAUDRATE, &hci_baud, 4);
    p = put_param(p, PARAM_KEY, internal_param, sizeof(internal_param));
    p = put_param(p, PARAM_BT_ADDR, ble_addr, 6);
    p = put_param(p, PARAM_BLE_ADDR, ble_addr, 6);
    p = put_param(p, PARAM_TX_POWER, &tx_power, 1);
    p = put_param(p, PARAM_CAPABILITIES, bb_capabilities, sizeof(bb_capabilities));
    p = put_param(p, PARAM_LL_PKT_SIZE, ll_pkt_size, sizeof(ll_pkt_size));
    memcpy(p, "chip", 4);
    p += 4;
    if (!boot_write(EXCHANGE_MEM, params, p - params)) {
        btctl_error = "parameter upload failed";
        return false;
    }

    if (!boot_cmd(BOOT_OP_RUN, entry, NULL, 0, BOOT_OP_RUN_ACK)) {
        btctl_error = "controller didn't start";
        return false;
    }

    /* A second segment, if present, is written after the image starts. */
    memcpy(&dst, seg, 4);
    memcpy(&len, seg + 4, 4);
    if (len) {
        btctl_error = "second image segment not supported";
        return false;
    }
    return true;
}

bool btctl_boot(const uint8_t ble_addr[6])
{
    NVIC_DisableIRQ(UART0_IRQn);
    btctl_error = NULL;

    /* 1. Reset the controller. */
    pmu_set_pin_dir(PMU_PIN_1, PMU_GPIO_MODE_OUTPUT);
    pmu_set_pin_value(PMU_PIN_1, 0);
    system_delay_us(1000);
    pmu_set_pin_dir(PMU_PIN_1, PMU_GPIO_MODE_INPUT);
    enum_PMU_3V3_ioldo_voltage_t ioldo = pmu_get_3V3_ioldo_voltage();
    pmu_set_3V3_ioldo_voltage(PMU_3V3_IOLDO_1_9V);

    GPIO_InitTypeDef pins = {
        .Pin = GPIO_PIN_0 | GPIO_PIN_1 | GPIO_PIN_2 | GPIO_PIN_3,
        .Mode = GPIO_MODE_AF_PP,
        .Pull = GPIO_PULLUP,
        .Alternate = GPIO_FUNCTION_1,
    };
    __SYSTEM_GPIOA_CLK_ENABLE();
    gpio_init(GPIOA, &pins);
    __SYSTEM_UART0_CLK_ENABLE();
    uart0_config(115200);
    __UART_AUTO_FLOW_CONTROL_DISABLE(UART0);
    UART0->MCR.RTS = 0;

    bool ok = boot_sequence(ble_addr);

    system_delay_us(10000);
    pmu_set_3V3_ioldo_voltage(ioldo);
    if (!ok) {
        return false;
    }

    /* MCU -> controller "MCU awake" signal (BBG_EN on PMU pin 8), as in the SDK. */
    ool_write(PMU_REG_DIAG_CTRL, 0x82);
    ool_write(PMU_REG_PIN_IOMUX_H, 0x03);

    /* HCI transport. */
    __SYSTEM_UART0_RESET();
    uart0_config(BTCTL_HCI_BAUD);
    UART0->FCR_IID.FCR = (1u << 0) | (1u << 6);  /* FIFO on, RX trigger 1/4 */
    __UART_AUTO_FLOW_CONTROL_ENABLE(UART0);
    UART0->IER_DLH.IER.ERBFI = 1;
    NVIC_ClearPendingIRQ(UART0_IRQn);
    NVIC_SetPriority(UART0_IRQn, 1);
    NVIC_EnableIRQ(UART0_IRQn);
    return true;
}

/* ---- Interrupt-driven HCI receive ---- */

#define RING_SIZE 8192u              /* power of two */
static volatile uint8_t ring[RING_SIZE];
static volatile uint32_t ring_head, ring_tail;

/* Vector name as in the SDK startup file. */
void uart0_irq(void)
{
    for (;;) {
        uint32_t lsr = UART0->LSR.LSR_DWORD;
        if (lsr & LSR_OE) {
            btctl_rx_overruns++;
        }
        if (!(lsr & LSR_DR)) {
            break;
        }
        uint8_t b = (uint8_t)UART0->DATA_DLL.DATA;
        if (btctl_rx_bytes < sizeof(btctl_trace)) {
            btctl_trace[btctl_rx_bytes] = b;
        }
        uint32_t head = ring_head;
        uint32_t next = (head + 1) & (RING_SIZE - 1);
        if (next == ring_tail) {
            btctl_rx_overruns++;
        } else {
            ring[head] = b;
            ring_head = next;
        }
        btctl_rx_bytes++;
    }
    (void)UART0->USR;
}

bool btctl_read(uint8_t *byte)
{
    uint32_t tail = ring_tail;
    if (tail == ring_head) {
        return false;
    }
    *byte = ring[tail];
    ring_tail = (tail + 1) & (RING_SIZE - 1);
    return true;
}

void btctl_write(const void *data, size_t len)
{
    boot_tx(data, len);
}
