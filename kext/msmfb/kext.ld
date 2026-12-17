/*
 * Link layout of the msmfb kext, at a fixed address in the kernelcache's
 * __PRELINK_TEXT (KEXT_BASE, from tools/kextinject.py --base).
 *
 * The first page holds the Mach-O header and load commands
 * (tools/mkkext.py writes them); __TEXT follows on the same segment,
 * __DATA starts on the next page boundary. Nothing is relocated at load
 * time: a prelinked kext is already linked where it runs.
 */
ENTRY(kmod_info)

SECTIONS
{
    . = KEXT_BASE;
    __kext_start = .;
    .machheader (NOLOAD) : { . += 0x1000; }

    .text : {
        *(.text .text.*)
        *(.glue_7 .glue_7t .vfp11_veneer .v4_bx)
    }
    .rodata : { *(.rodata .rodata.*) }
    __text_end = .;

    . = ALIGN(0x1000);
    __data_start = .;
    .data : { *(.data .data.*) }
    .mod_init_func : { KEEP(*(.mod_init_func)) }
    .mod_term_func : { KEEP(*(.mod_term_func)) }
    .bss : { *(.bss .bss.* COMMON) }
    . = ALIGN(0x1000);
    __kext_end = .;

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.note*) }
}
