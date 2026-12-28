.syntax unified
.thumb
@ lvlfix (Thumb, 0x80083c00): thread_invoke (0x80024930) panics when the thread that
@ blocks has a lock counted ("preemption_level 1", thread +0x4d4, 2026-12-27; docs/PANIC-LEVEL.md).
@ Its "blx get_preemption_level" for the panic text (0x80024950, reached only when the
@ counter is not 0; interrupts off) branches here instead: note it in LVL, put
@ the counter back to 0 and let the thread block. From the 65th time on the panic comes
@ as before: that is no rare slip then. If a lock really was held, the next one to
@ want it panics with "lock timeout", which names the lock.
.equ LVL, 0x802d1e00                @ count, level, thread, its continuation (kext/msmio/lvl.c)
.equ GET_LEVEL, 0x800817a0          @ ARM
lvlfix:
    movw  r3, #:lower16:LVL
    movt  r3, #:upper16:LVL
    ldr   r2, [r3]
    cmp   r2, #64
    bhs   1f
    mrc   p15, 0, r0, c13, c0, 4    @ current thread
    ldr   r1, [r0, #0x4d4]
    str   r1, [r3, #4]
    str   r0, [r3, #8]
    ldr   r1, [r0, #0x44]
    str   r1, [r3, #12]
    movs  r1, #0
    str   r1, [r0, #0x4d4]
    adds  r2, #1
    dmb
    str   r2, [r3]
    ldr   pc, =0x8002497f           @ as with a counter of 0
1:  ldr   r3, =GET_LEVEL
    blx   r3
    ldr   pc, =0x80024955           @ the panic
