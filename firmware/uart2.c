/*
 * UART2 (PB0 TX, PB1 RX, AF1) to the RTL8720CF Wi-Fi module, with an
 * interrupt-driven receive ring like serial.c. The UART clock is the 24 MHz
 * CORE_HSCLK chosen in board.c, so 1.5 Mbaud is an exact divisor of 1.
 */

#include "uart2.h"

#include "fr30xx.h"

#define RING_SIZE 8192u             /* power of two */

static volatile uint8_t ring[RING_SIZE];
static volatile uint32_t ring_head;  /* written by the interrupt */
static volatile uint32_t ring_tail;  /* written by uart2_read() */

volatile uint32_t uart2_rx_overruns;
volatile uint32_t uart2_rx_bytes;
volatile uint32_t uart2_tx_bytes;

#define LSR_DR (1u << 0)
#define LSR_OE (1u << 1)
#define UART_CLOCK_HZ 24000000u

void uart2_irq(void)
{
    for (;;) {
        uint32_t lsr = UART2->LSR.LSR_DWORD;
        if (lsr & LSR_OE) {
            uart2_rx_overruns++;
        }
        if (!(lsr & LSR_DR)) {
            break;
        }
        uint8_t b = (uint8_t)UART2->DATA_DLL.DATA;
        uint32_t head = ring_head;
        uint32_t next = (head + 1) & (RING_SIZE - 1);
        if (next == ring_tail) {
            uart2_rx_overruns++;
        } else {
            ring[head] = b;
            ring_head = next;
        }
        uart2_rx_bytes++;
    }
    (void)UART2->USR;
}

void uart2_init(uint32_t baud)
{
    GPIO_InitTypeDef pins = {
        .Pin = GPIO_PIN_0 | GPIO_PIN_1,
        .Mode = GPIO_MODE_AF_PP,
        .Pull = GPIO_PULLUP,
        .Alternate = GPIO_FUNCTION_1,
    };
    __SYSTEM_GPIOB_CLK_ENABLE();
    gpio_init(GPIOB, &pins);
    __SYSTEM_UART2_CLK_ENABLE();

    NVIC_DisableIRQ(UART2_IRQn);
    /* Divisor in 1/64ths: integer part in DLL/DLH, fraction in DLF (see wifiprobe.c). */
    uint32_t div64 = (UART_CLOCK_HZ * 4u + baud / 2) / baud;
    UART2->IER_DLH.IER.ERBFI = 0;
    UART2->LCR.LCR_W = 0x83;        /* DLAB, 8N1 */
    UART2->DATA_DLL.DLL = (div64 / 64) & 0xff;
    UART2->IER_DLH.DLH = (div64 / 64) >> 8;
    UART2->DLF.DLF = div64 % 64;
    UART2->LCR.LCR_W = 3;
    UART2->FCR_IID.FCR = 7;         /* FIFO enable and reset */
    UART2->FCR_IID.FCR = (1u << 0) | (1u << 6);     /* FIFO on, RX trigger 1/4 */
    while (UART2->LSR.LSR_DWORD & LSR_DR) {
        (void)UART2->DATA_DLL.DATA;
    }
    ring_head = ring_tail = 0;
    UART2->IER_DLH.IER.ERBFI = 1;
    NVIC_ClearPendingIRQ(UART2_IRQn);
    NVIC_SetPriority(UART2_IRQn, 0);
    NVIC_EnableIRQ(UART2_IRQn);
}

bool uart2_read(uint8_t *byte)
{
    uint32_t tail = ring_tail;
    if (tail == ring_head) {
        return false;
    }
    *byte = ring[tail];
    ring_tail = (tail + 1) & (RING_SIZE - 1);
    return true;
}

void uart2_write(const void *data, size_t len)
{
    const uint8_t *p = data;
    uart2_tx_bytes += len;
    while (len--) {
        while (__UART_IS_TxFIFO_FULL(UART2)) {
        }
        __UART_WRITE_FIFO(UART2, *p++);
    }
}
