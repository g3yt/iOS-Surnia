/*
 * surniamon link map: a static iOS executable, packed into a Mach-O by
 * tools/mkmacho.py. Page 0x4000 holds the Mach-O header and load commands
 * (__TEXT's file offset 0), code and read-only data start at 0x5000, data and
 * bss on the next page boundary. __PAGEZERO covers 0-0x4000.
 */
OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_start)

SECTIONS
{
    . = 0x5000;
    .text : {
        KEEP(*(.text.start))
        *(.text .text.*)
    }
    .rodata : ALIGN(4) { *(.rodata .rodata.*) }
    . = ALIGN(0x1000);
    .data : { *(.data .data.*) }
    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    /DISCARD/ : {
        *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.note*)
    }
}
