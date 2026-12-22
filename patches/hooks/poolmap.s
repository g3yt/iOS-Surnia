@ The GPU's memory pool, mapped as RAM (Thumb).
@
@ kext/msmaudio/gpusvc.c keeps the pool in RAM iOS was not given, 0x90000000 up.
@ IOKit maps a physical range with pmap_enter's cache mode 0, "as the page's own
@ attribute says", and the attribute table covers only the kernel's own RAM:
@ everything else becomes device memory, whatever cache mode was asked for (2026-12-22:
@ the CPU wrote the pool at 156 MB/s and read it at 39, against 2100 and 1600).
@ Here such a page in 0x90000000-0x9fffffff is made write-combined, exactly
@ as the branch next to it (0x8007968a) does; all others stay device memory.
@
@ pm_dev replaces "orr.w fp, r0, #1" at 0x80079684: sl = physical address, r0 = the
@ entry so far, r1 free (reloaded at 0x800796b0). Back to 0x800796a8.
@ Assembled by tools/hookasm.py patches/hooks/poolmap.s 0x80083aa0.
    .syntax unified
    .arch armv7-a
    .thumb
    .text
.equ BACK, 0x800796a8
    .global _start
    .thumb_func
_start:
    .global pm_dev
    .thumb_func
pm_dev:
    lsr.w   r1, sl, #28
    cmp     r1, #9
    ite     eq
    orreq.w fp, r0, #0x41
    orrne.w fp, r0, #1
    b.w     BACK
    .balign 4, 0
