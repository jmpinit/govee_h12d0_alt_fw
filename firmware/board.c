#include "board.h"

#include "fr30xx.h"

#ifndef CHIP_SEL_FR3091EC
#error "The H12D0 firmware must be built for FR3091E-C"
#endif

static bool uart_ready;

/* The SDK startup calls newlib's __libc_init_array(). */
void _init(void) {}

volatile uint32_t board_core_hz_measured;

/*
 * Reproduce the factory clock tree (docs/factory-register-snapshot.md):
 * CORE_HSCLK from the 24 MHz crystal, SPLL N = 8, M = 0 (192 MHz), MCU clock
 * from the SPLL with no further division.
 *
 * The SDK's System_SPLL_config() picks between two register sequences using
 * trim_cp_get_version(), which reads CP_VERSION_B (0) unless trim_cp_config()
 * has run. This chip takes the other ("new analog") path in the factory
 * firmware, and the CP_VERSION_B sequence produced a wrong clock here, so the
 * factory's register writes are reproduced directly.
 */
static void spll_init(void)
{
    __SYSTEM_MCU_CLK_SELECT_COREH();           /* don't run from the PLL while changing it */

    SYSTEM->SPLLConfig1 = 0x775F5800;          /* reads back 0x775F5880 once running */
    SYSTEM->SPLLConfig2 = 0x07563425;
    SYSTEM->SPLLConfig3.PLL_N = BOARD_SPLL_HZ / HSE_VALUE;
    SYSTEM->SPLLConfig3.PLL_M = 0;
    SYSTEM->SPLLConfig0 = 0x44F01CA4;          /* power up, no fractional M */
    system_delay_us(50);
    __SYSTEM_SPLL_CLK_DIV2_ENABLE();
}

static void clock_init(void)
{
    System_CORE_HSCLKConfig_t core_hsclk = {
        .CORE_HSCLK_Source = CORE_HSCLK_SEL_HES,
    };

    System_CORE_HSCLK_config(&core_hsclk);
    spll_init();
    __SYSTEM_SOC_CLK_DIV(1);
    __SYSTEM_MCU_CLK_DIV(1);
    __SYSTEM_APB0_CLK_RATIO(1);
    __SYSTEM_APB1_CLK_RATIO(1);
    __SYSTEM_APB2_CLK_RATIO(1);
    __SYSTEM_MCU_CLK_SELECT_SPLL();
}

/* Count core cycles against the 1 MHz free-running counter. */
static uint32_t measure_core_hz(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    uint32_t t0 = board_micros();
    uint32_t c0 = DWT->CYCCNT;
    while (board_micros() - t0 < 10000) {
    }
    return (DWT->CYCCNT - c0) * 100;
}

static bool debug_uart_init(void)
{
    GPIO_InitTypeDef pins = {
        .Pin = GPIO_PIN_4 | GPIO_PIN_5,
        .Mode = GPIO_MODE_AF_PP,
        .Pull = GPIO_PULLUP,
        .Alternate = GPIO_FUNCTION_1,
    };
    UART_HandleTypeDef uart = {
        .UARTx = UART3,
        .Init = {
            .BaudRate = BOARD_UART_BAUD,
            .DataLength = UART_DATA_LENGTH_8BIT,
            .StopBits = UART_STOPBITS_1,
            .Parity = UART_PARITY_NONE,
            .FIFO_Mode = UART_FIFO_ENABLE,
        },
    };

    __SYSTEM_GPIOB_CLK_ENABLE();
    __SYSTEM_GPIO_CLK_SELECT_COREH();
    gpio_init(GPIOB, &pins);
    /*
     * The factory firmware clocks the UARTs from SPLL / 2. The SDK's baud
     * calculation reads the SPLL frequency from a variable that only
     * System_SPLL_config() sets, so use the 24 MHz CORE_HSCLK instead.
     */
    __SYSTEM_UART_CLK_SELECT_COREH();
    __SYSTEM_UART3_CLK_ENABLE();
    return uart_init(&uart);
}

int __io_putchar(int ch)
{
    if (uart_ready) {
        while (__UART_IS_TxFIFO_FULL(UART3)) {
        }
        __UART_WRITE_FIFO(UART3, ch);
    }
    return ch;
}

bool board_init(void)
{
    pmu_init();
    clock_init();
    board_core_hz_measured = measure_core_hz();
    uart_ready = debug_uart_init();
    return uart_ready;
}

uint32_t board_micros(void)
{
    /* FREE_COUNTER_VALUE counts down; system_delay_us() relies on that. */
    return ~FREE_COUNTER_VALUE;
}
