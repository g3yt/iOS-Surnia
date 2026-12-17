.syntax unified
.arm
@ idleclean (ARM, 0x80083900): machine_idle's call to the wfi helper
@ (bl 0x80087124 at 0x8007cb30, r0 = its argument) comes here first. The
@ kernel runs with write-back caches, and the only way out of a hang without a
@ UART is a warm reset, which keeps DRAM but drops the caches: run 50's
@ post-mortem read kernproc as 0 and saw the same 27922 changed __DATA words as
@ run 49 (only early writes ever reached DRAM; an idle system keeps the rest
@ cached). So every time a CPU goes idle it cleans (writes back, keeps) all
@ data cache levels up to the point of coherency by set/way: its own L1 and
@ the shared L2. Then the wfi helper runs as before, returning to machine_idle.
@ Run 51: no change in the post-mortem (kernproc still 0, same 27922 words), so
@ either this path never runs or the CPU never idles. TODO: clean from the timer
@ path too (msgflush's jump to the decrementer, 0x80083510).
.equ WFI_HELPER, 0x80087124
idleclean:
    push  {r0-r11, lr}
    dmb
    mrc   p15, 1, r0, c0, c0, 1      @ CLIDR
    ands  r3, r0, #0x07000000
    mov   r3, r3, lsr #23            @ level of coherency * 2
    beq   finished
    mov   r10, #0                    @ cache level * 2
level:
    add   r2, r10, r10, lsr #1       @ level * 3
    mov   r1, r0, lsr r2
    and   r1, r1, #7                 @ cache type at this level
    cmp   r1, #2
    blt   next                       @ no data or unified cache here
    mcr   p15, 2, r10, c0, c0, 0     @ CSSELR: this level's data cache
    isb
    mrc   p15, 1, r1, c0, c0, 0      @ CCSIDR
    and   r2, r1, #7
    add   r2, r2, #4                 @ log2(line size)
    movw  r4, #0x3ff
    ands  r4, r4, r1, lsr #3         @ highest way
    clz   r5, r4                     @ way field shift
    movw  r7, #0x7fff
    ands  r7, r7, r1, lsr #13        @ highest set
set:
    mov   r9, r4
way:
    orr   r11, r10, r9, lsl r5
    orr   r11, r11, r7, lsl r2
    mcr   p15, 0, r11, c7, c10, 2    @ DCCSW: clean by set/way
    subs  r9, r9, #1
    bge   way
    subs  r7, r7, #1
    bge   set
next:
    add   r10, r10, #2
    cmp   r3, r10
    bgt   level
finished:
    mov   r10, #0
    mcr   p15, 2, r10, c0, c0, 0     @ CSSELR back to L1 data
    dsb
    isb
    pop   {r0-r11, lr}
    b     WFI_HELPER
