@ The kernel's free pages, with a hole in them (Thumb).
@
@ iOS needs one unbroken piece of RAM. The largest above 0x80000000 + its size was
@ 0xaf100000-0xbfe00000, 270 MB, half of what this kernel's iPhone 4S has. The
@ only thing between that and 0xa0000000 is 0xaeff1000-0xaf080000: tzlog,
@ wdog_cpuctx and memreserve (ramoops, our own log). Here the two functions that
@ hand out free pages one after the other at start (pmap_next_page 0x80077e08 and
@ its twin 0x80077e40, the same code) step over it, so those pages never belong to
@ anybody. vm_page_startup counts 143 pages too many and stops when they run out.
@ The shim (xnu_plan_hole) gives iOS the big window only when it finds this hook, and
@ never writes to the hole itself.
@
@ r0 = where the page number goes; returns 1, or 0 when there are none left.
@ Assembled by tools/hookasm.py patches/hooks/holeskip.s 0x80083b00.
    .syntax unified
    .arch armv7-a
    .thumb
    .text
.equ AVAIL_START, 0x80328ed8
.equ AVAIL_END,   0x80328e90
.equ HOLE,        0xaeff1000
.equ HOLE_END,    0xaf080000
    .global _start
    .thumb_func
_start:
    .global next_page
    .thumb_func
next_page:
    movw    r2, #:lower16:AVAIL_START
    movt    r2, #:upper16:AVAIL_START
    ldr     r3, [r2]
    movw    r1, #:lower16:HOLE
    movt    r1, #:upper16:HOLE
    subs    r1, r3, r1
    cmp     r1, #(HOLE_END - HOLE)
    bhs     1f
    movs    r3, #0
    movt    r3, #:upper16:HOLE_END
1:  movw    r1, #:lower16:AVAIL_END
    movt    r1, #:upper16:AVAIL_END
    ldr     r1, [r1]
    cmp     r3, r1
    bhs     2f
    lsrs    r1, r3, #12
    str     r1, [r0]
    add     r3, r3, #4096
    str     r3, [r2]
    movs    r0, #1
    bx      lr
2:  movs    r0, #0
    bx      lr
    .balign 4, 0
