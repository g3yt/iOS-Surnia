/*
 * surnia shim link map. SHIM_BASE is the boot image's kernel_addr
 * (stock surnia: base 0x80000000 + kernel offset 0x8000); the Makefile
 * passes it with --defsym and tools/surnia_bootimg.py writes the same
 * value into the boot image header.
 */
OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_start)

SECTIONS
{
    . = SHIM_BASE;
    __image_start = .;

    .text : {
        KEEP(*(.text.head))
        *(.text .text.*)
    }
    .rodata : ALIGN(4) { *(.rodata .rodata.*) }
    .data : ALIGN(4) { *(.data .data.*) }

    . = ALIGN(16);
    __image_end = .;
    __image_size = __image_end - __image_start;

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __stack_und_bottom = .;
        . += 0x1000;
        __stack_und_top = .;
        . += 0x2000;
        __stack_abt_top = .;
        . += 0x1000;
        __stack_irq_top = .;
        . += 0x1000;
        __stack_fiq_top = .;
        . += 0x10000;
        __stack_svc_top = .;
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.note*)
    }
}

ASSERT(__bss_end - __image_start < 0x00F00000, "shim + bss would reach the ramdisk at base + 0x01000000")
