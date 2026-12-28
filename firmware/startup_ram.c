/*
 * Startup for debugger-loaded RAM images and the lamp's bootable slot image.
 *
 * The debugger writes every section at its final address. In the slot build,
 * initialized data and RAM code are copied from flash. This startup
 * deliberately skips the SDK's main_entry_point():
 *
 *  - flash_preinit() writes the flash's non-volatile protection bits, and
 *    spins forever if it doesn't recognise the flash ID.
 *  - trim_cp_config() adjusts some PMU regulator settings relative to their
 *    current value. Those PMU registers may survive a debugger reset, so
 *    applying it on every load could walk the voltages away.
 *
 * Neither startup path writes flash. See docs/ram-loading.md.
 */

#include "fr30xx.h"

extern uint32_t _sbss, _ebss, _estack;
extern int main(void);
extern void SystemInit(void);

void Reset_Handler(void);
void Default_Handler(void);

/* Last exception taken by Default_Handler, for inspection over SWD. */
volatile uint32_t fault_ipsr;

#define WEAK_DEFAULT __attribute__((weak, alias("Default_Handler")))
void NMI_Handler(void) WEAK_DEFAULT;
void HardFault_Handler(void) WEAK_DEFAULT;
void MemManage_Handler(void) WEAK_DEFAULT;
void BusFault_Handler(void) WEAK_DEFAULT;
void UsageFault_Handler(void) WEAK_DEFAULT;
void SecureFault_Handler(void) WEAK_DEFAULT;
void SVC_Handler(void) WEAK_DEFAULT;
void DebugMon_Handler(void) WEAK_DEFAULT;
void PendSV_Handler(void) WEAK_DEFAULT;
void SysTick_Handler(void) WEAK_DEFAULT;
void uart0_irq(void) WEAK_DEFAULT;
void uart2_irq(void) WEAK_DEFAULT;
void uart3_irq(void) WEAK_DEFAULT;

/* 16 system exceptions + 83 device interrupts (TIMER5_IRQn = 82). */
#define VECTOR_COUNT (16 + 83)

__attribute__((section(".isr_vector"), used))
void (*const ram_vectors[VECTOR_COUNT])(void) = {
    [0] = (void (*)(void))&_estack,
    [1] = Reset_Handler,
    [2] = NMI_Handler,
    [3] = HardFault_Handler,
    [4] = MemManage_Handler,
    [5] = BusFault_Handler,
    [6] = UsageFault_Handler,
    [7] = SecureFault_Handler,
    [11] = SVC_Handler,
    [12] = DebugMon_Handler,
    [14] = PendSV_Handler,
    [15] = SysTick_Handler,
    [16 ... 16 + UART0_IRQn - 1] = Default_Handler,
    [16 + UART0_IRQn] = uart0_irq,
    [16 + UART0_IRQn + 1 ... 16 + UART2_IRQn - 1] = Default_Handler,
    [16 + UART2_IRQn] = uart2_irq,
    [16 + UART3_IRQn] = uart3_irq,
    [16 + UART3_IRQn + 1 ... VECTOR_COUNT - 1] = Default_Handler,
};

void Default_Handler(void)
{
    fault_ipsr = __get_IPSR();
    for (;;) {
    }
}

void Reset_Handler(void)
{
    __disable_irq();

    /* The debugger also sets VTOR, but don't depend on it. */
    SCB->VTOR = (uint32_t)ram_vectors;

    /* Undo anything the boot ROM may have left enabled or pending. */
    SysTick->CTRL = 0;
    for (unsigned i = 0; i < sizeof(NVIC->ICER) / sizeof(NVIC->ICER[0]); i++) {
        NVIC->ICER[i] = 0xFFFFFFFF;
        NVIC->ICPR[i] = 0xFFFFFFFF;
    }

#ifdef LAMP_SLOT_BOOT
    /* The factory loader jumps directly into the slot's vector table. */
    extern uint32_t _siram_code, _sram_code, _eram_code;
    extern uint32_t _sidata, _sdata, _edata;
    const uint32_t *src = &_siram_code;
    for (uint32_t *p = &_sram_code; p < &_eram_code; p++) {
        *p = *src++;
    }
    src = &_sidata;
    for (uint32_t *p = &_sdata; p < &_edata; p++) {
        *p = *src++;
    }
#endif
    for (uint32_t *p = &_sbss; p < &_ebss; p++) {
        *p = 0;
    }

    /* FPU access, SoC fast clock and MISC block clock, as in the SDK. */
    SystemInit();
#ifdef LAMP_SLOT_BOOT
    /* The PMU watchdog can survive a core reset from the factory app. */
    iwdt_Disable();
#endif
    __DSB();
    __ISB();
    __enable_irq();

    main();
    for (;;) {
    }
}
