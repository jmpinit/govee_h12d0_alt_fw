/*
 * RAM layout for APP=lamp, loaded over SWD (docs/lamp-firmware.md).
 *
 * The target has 128 KiB of program RAM at 0x1FFE0000 and 512 KiB of SRAM
 * at 0x20000000. Code runs several times
 * faster from program RAM (on the code bus) than from SRAM, so program RAM
 * gets the vector table, the main loop's code and the Lua interpreter's hot
 * paths. The rest of Lua, Monocypher, boot-time and rarely used code,
 * read-only data, data and bss go in SRAM; the heap (only Lua allocates)
 * takes whatever SRAM is left below the stack.
 *
 * The heap is smaller than two Lua states at their cap. That's safe: Lua
 * reports running out of heap like hitting its cap. It only means a program
 * that uses most of its allowance can make checking a new upload fail.
 * The flash build runs its code from XIP and has far more heap.
 */

MEMORY
{
  PRAM (rwx) : ORIGIN = 0x1FFE0000, LENGTH = 128K
  SRAM (rwx) : ORIGIN = 0x20000000, LENGTH = 512K
}

ENTRY(Reset_Handler)

_Stack_Size = 0x8000;
_Min_Heap_Size = 96K;

SECTIONS
{
    .isr_vector :
    {
        . = ALIGN(512);
        KEEP(*(.isr_vector))
        . = ALIGN(8);
    } >PRAM

    .text :
    {
        /* The Lua interpreter's hot paths. */
        *lua_lvm.o(.text .text.*)
        *lua_ldo.o(.text .text.*)
        *lua_ltable.o(.text .text.*)
        *lua_lgc.o(.text .text.*)
        *lua_lstring.o(.text .text.*)
        *lua_lapi.o(.text .text.*)
        *lua_ltm.o(.text .text.*)
        *lua_lmem.o(.text .text.*)
        /* Everything else except the rest of Lua, crypto and code that runs rarely. */
        *(EXCLUDE_FILE(*lua_*.o *mono_*.o *core_lamp_core.o *core_session.o *core_store.o *core_config.o *SWD.o *system_fr30xx.o *driver_pmu.o *driver_efuse.o *trim_fr30xx.o *driver_flash.o *driver_qspi.o) .text EXCLUDE_FILE(*lua_*.o *mono_*.o *core_lamp_core.o *core_session.o *core_store.o *core_config.o *SWD.o *system_fr30xx.o *driver_pmu.o *driver_efuse.o *trim_fr30xx.o *driver_flash.o *driver_qspi.o) .text.*)
        *(ram_code_front .ram_code_front.*)
        *(.ram_code.* ram_code*)
        *(.glue_7) *(.glue_7t) *(.eh_frame)
        KEEP(*(.init)) KEEP(*(.fini))
        . = ALIGN(8);
    } >PRAM

    .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) } >PRAM
    .ARM.exidx :
    {
        __exidx_start = .;
        *(.ARM.exidx*)
        __exidx_end = .;
    } >PRAM

    .init_array :
    {
        . = ALIGN(4);
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array*))
        PROVIDE_HIDDEN(__preinit_array_end = .);
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array*))
        PROVIDE_HIDDEN(__init_array_end = .);
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT(.fini_array.*)))
        KEEP(*(.fini_array*))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } >PRAM

    .text_sram :
    {
        . = ALIGN(8);
        *lua_*.o(.text .text.*)
        *mono_*.o(.text .text.*)
        *(.text .text.*)            /* the rarely run code excluded from PRAM */
        *(.rodata .rodata*)
        . = ALIGN(8);
    } >SRAM

    .data :
    {
        . = ALIGN(8);
        *(share_mem)
        *(.data .data*)
        . = ALIGN(8);
    } >SRAM

    .bss (NOLOAD) :
    {
        . = ALIGN(8);
        _sbss = .;
        __bss_start__ = _sbss;
        *(.bss .bss* COMMON)
        . = ALIGN(8);
        _ebss = .;
        __bss_end__ = _ebss;
    } >SRAM

    .heap (NOLOAD) :
    {
        . = ALIGN(8);
        PROVIDE(_heap_start = .);
        . = ORIGIN(SRAM) + LENGTH(SRAM) - _Stack_Size;
        PROVIDE(_heap_end = .);
    } >SRAM

    .stack (NOLOAD) :
    {
        . = ALIGN(8);
        _stack_limit = .;           /* MSPLIM */
        . = . + _Stack_Size;
        _estack = .;
    } >SRAM

    ASSERT(_heap_end - _heap_start >= _Min_Heap_Size, "not enough SRAM left for the Lua heap")
}
