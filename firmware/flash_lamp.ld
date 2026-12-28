/* Slot A application, entered by the factory second-stage loader.
 * Hot paths and flash programming routines run from program RAM. The
 * remaining code and constants execute in place from flash.
 */
MEMORY
{
  FLASH (rx) : ORIGIN = 0x08006000, LENGTH = 0xCF000
  PRAM (rwx) : ORIGIN = 0x1FFE0000, LENGTH = 128K
  SRAM (rwx) : ORIGIN = 0x20000000, LENGTH = 512K
}

ENTRY(Reset_Handler)
_Stack_Size = 32K;
_Min_Heap_Size = 96K;

SECTIONS
{
    .isr_vector :
    {
        . = ALIGN(512);
        KEEP(*(.isr_vector))
        . = ALIGN(8);
    } >FLASH

    .boot :
    {
        *startup_ram.o(.text.Reset_Handler)
        . = ALIGN(8);
    } >FLASH

    .ram_code :
    {
        . = ALIGN(8);
        _sram_code = .;
        *(ram_code_front .ram_code_front.*)
        *(.ram_code.* ram_code*)
        /* The SDK flash functions call some unannotated helpers while
         * the XIP cache is disabled and the flash chip is busy. */
        *driver_flash.o(.text .text.* .rodata .rodata*)
        *driver_qspi.o(.text .text.* .rodata .rodata*)
        *led.o(.text .text.*)
        *uart2.o(.text .text.*)
        *lamp.o(.text .text.*)
        *lua_lvm.o(.text .text.*)
        *lua_ldo.o(.text .text.*)
        *lua_ltable.o(.text .text.*)
        *lua_lgc.o(.text .text.*)
        *lua_lstring.o(.text .text.*)
        *lua_lapi.o(.text .text.*)
        *lua_ltm.o(.text .text.*)
        *lua_lmem.o(.text .text.*)
        . = ALIGN(8);
        _eram_code = .;
    } >PRAM AT>FLASH
    _siram_code = LOADADDR(.ram_code);

    .text :
    {
        *(.text .text.*)
        *(.rodata .rodata*)
        *(.glue_7) *(.glue_7t) *(.eh_frame)
        KEEP(*(.init)) KEEP(*(.fini))
        . = ALIGN(8);
    } >FLASH

    .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) } >FLASH
    .ARM.exidx :
    {
        __exidx_start = .;
        *(.ARM.exidx*)
        __exidx_end = .;
    } >FLASH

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
    } >FLASH

    .data :
    {
        . = ALIGN(8);
        _sdata = .;
        *(share_mem)
        *(.data .data*)
        . = ALIGN(8);
        _edata = .;
    } >SRAM AT>FLASH
    _sidata = LOADADDR(.data);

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
        _stack_limit = .;
        . = . + _Stack_Size;
        _estack = .;
    } >SRAM

    ASSERT(_heap_end - _heap_start >= _Min_Heap_Size, "not enough SRAM for the Lua heap")
}
