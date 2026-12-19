/*
 * surnia shim entry (ARMv7-A / AArch32, ARM state).
 *
 * LK starts us like a 32-bit Linux zImage: r0 = 0, r1 = machine type,
 * r2 = physical address of the device tree, SVC mode, MMU and D-cache
 * off. Nothing here relies on that beyond r2: HYP mode, a live MMU/cache
 * and a load address other than the link address are all handled.
 */
    .syntax unified
    .arch armv7-a
    .arch_extension virt
    .arch_extension sec
    .arm

#include "smp.h"

#define MODE_FIQ 0x11
#define MODE_IRQ 0x12
#define MODE_SVC 0x13
#define MODE_ABT 0x17
#define MODE_HYP 0x1a
#define MODE_UND 0x1b

    .section .text.head, "ax"
    .global _start
_start:
    .rept 8
    mov r0, r0                  @ zImage-style NOP sled, 0x00-0x1c
    .endr
    b   reset                   @ 0x20
    .word 0x016f2818            @ 0x24 zImage magic
    .word 0                     @ 0x28 zImage start (relative)
    .word __image_size          @ 0x2c zImage end (relative): LK looks for an appended DTB here
    .word 0x04030201            @ 0x30 little-endian marker
    .ascii "SRNSHIM1"           @ 0x34 tools/surnia_bootimg.py checks this (and 0x38 is not "ARMd")

    /* Written before relocation via a PC-relative address; relocation copies it along. */
    .balign 4
    .global boot_entry
boot_entry:
    .word 0, 0, 0               @ r0, r1, r2 from LK
    .word 0                     @ CPSR at entry
    .word 0                     @ SCTLR at entry
    .word 0                     @ address we were loaded at

reset:
    adr r12, boot_entry
    str r0, [r12, #0]
    str r1, [r12, #4]
    str r2, [r12, #8]
    mrs r3, cpsr
    str r3, [r12, #12]
    mrc p15, 0, r3, c1, c0, 0
    str r3, [r12, #16]
    adr r3, _start
    str r3, [r12, #20]

    /* Leave HYP if a bootloader left us there; everything below assumes PL1. */
    mrs r3, cpsr
    and r3, r3, #0x1f
    cmp r3, #MODE_HYP
    bne 1f
    mrs r3, cpsr
    bic r3, r3, #0x1f
    orr r3, r3, #MODE_SVC
    orr r3, r3, #0x1c0                  @ A, I, F masked
    msr spsr_hyp, r3
    adr r3, 1f
    msr elr_hyp, r3
    eret
1:
    cpsid aif

    /* If the MMU or D-cache is on, write the cache back and turn both off. */
    mrc p15, 0, r0, c1, c0, 0
    tst r0, #((1 << 0) | (1 << 2))
    beq 2f
    bl  dcache_clean_inv_all
    mrc p15, 0, r0, c1, c0, 0
    bic r0, r0, #(1 << 0)               @ M
    bic r0, r0, #(1 << 2)               @ C
    mcr p15, 0, r0, c1, c0, 0
    isb
    mov r0, #0
    mcr p15, 0, r0, c8, c7, 0           @ TLBIALL
    dsb
    isb
2:
    /* Move to the link address if LK put us somewhere else. */
    adr r0, _start
    ldr r1, =_start
    cmp r0, r1
    beq relocated
    ldr r2, =__image_end
    sub r2, r2, r1                      @ bytes to copy, a multiple of 16
    cmp r1, r0
    bhi 4f
3:  ldr r3, [r0], #4                    @ destination below source: copy forwards
    str r3, [r1], #4
    subs r2, r2, #4
    bne 3b
    b   5f
4:  add r0, r0, r2                      @ destination above source: copy backwards
    add r1, r1, r2
6:  ldr r3, [r0, #-4]!
    str r3, [r1, #-4]!
    subs r2, r2, #4
    bne 6b
5:  dsb
    mov r0, #0
    mcr p15, 0, r0, c7, c5, 0           @ ICIALLU
    mcr p15, 0, r0, c7, c5, 6           @ BPIALL
    dsb
    isb
    ldr pc, =relocated

relocated:
    /* SCTLR: MMU/D-cache/alignment checks off, VBAR vectors, ARM-state
     * little-endian exceptions, CP15 barriers allowed (deprecated on
     * ARMv8 AArch32 but still used by older ARMv7 code), I-cache on. */
    mov r0, #0
    mcr p15, 0, r0, c7, c5, 0           @ ICIALLU before enabling the I-cache
    dsb
    isb
    mrc p15, 0, r0, c1, c0, 0
    bic r0, r0, #(1 << 0)               @ M
    bic r0, r0, #(1 << 1)               @ A
    bic r0, r0, #(1 << 2)               @ C
    bic r0, r0, #(1 << 13)              @ V
    bic r0, r0, #(1 << 25)              @ EE
    bic r0, r0, #(1 << 30)              @ TE
    orr r0, r0, #(1 << 5)               @ CP15BEN
    orr r0, r0, #(1 << 12)              @ I
    mcr p15, 0, r0, c1, c0, 0
    isb

    ldr r0, =vectors
    mcr p15, 0, r0, c12, c0, 0          @ VBAR
    isb

    cps #MODE_UND
    ldr sp, =__stack_und_top
    cps #MODE_ABT
    ldr sp, =__stack_abt_top
    cps #MODE_IRQ
    ldr sp, =__stack_irq_top
    cps #MODE_FIQ
    ldr sp, =__stack_fiq_top
    cps #MODE_SVC
    ldr sp, =__stack_svc_top

    ldr r0, =__bss_start
    ldr r1, =__bss_end
    mov r2, #0
7:  cmp r0, r1
    strlo r2, [r0], #4
    blo 7b

    ldr r0, =boot_entry
    bl  shim_main
8:  wfi
    b   8b
    .ltorg

/*
 * Clean and invalidate all data/unified caches to the point of coherency
 * by set/way (ARMv7 ARM B2.2.7). No stack; clobbers r0-r11 except r12.
 */
    .text
    .global dcache_clean_inv_all
dcache_clean_inv_all:
    dmb
    mrc p15, 1, r0, c0, c0, 1           @ CLIDR
    ands r3, r0, #0x07000000            @ LoC
    mov r3, r3, lsr #23                 @ LoC * 2
    beq 50f
    mov r10, #0                         @ level * 2
10: add r2, r10, r10, lsr #1            @ level * 3
    mov r1, r0, lsr r2
    and r1, r1, #7                      @ cache type at this level
    cmp r1, #2
    blt 40f                             @ no data cache here
    mcr p15, 2, r10, c0, c0, 0          @ CSSELR
    isb
    mrc p15, 1, r1, c0, c0, 0           @ CCSIDR
    and r2, r1, #7
    add r2, r2, #4                      @ log2(line bytes)
    ldr r4, =0x3ff
    ands r4, r4, r1, lsr #3             @ max way number
    clz r5, r4                          @ way field position
    ldr r7, =0x7fff
    ands r7, r7, r1, lsr #13            @ max set number
20: mov r9, r7                          @ set counter
30: orr r11, r10, r4, lsl r5            @ level | way
    orr r11, r11, r9, lsl r2            @ | set
    mcr p15, 0, r11, c7, c14, 2         @ DCCISW
    subs r9, r9, #1
    bge 30b
    subs r4, r4, #1
    bge 20b
40: add r10, r10, #2
    cmp r3, r10
    bgt 10b
50: mov r10, #0
    mcr p15, 2, r10, c0, c0, 0          @ CSSELR back to level 1
    dsb
    isb
    bx  lr
    .ltorg

/*
 * mmu_on(l1): identity map from a short-descriptor L1 table (mmu.h), D-cache
 * on. The D-cache was off, so nothing is dirty: the clean/invalidate only
 * drops lines LK may have left. Table walks are non-cacheable (TTBR0 IRGN/RGN
 * 0): the table was written with the cache off.
 */
    .global mmu_on
mmu_on:
    push {r4-r11, lr}
    mov r12, r0
    bl  dcache_clean_inv_all
    mov r0, #0
    mcr p15, 0, r0, c8, c7, 0           @ TLBIALL
    mcr p15, 0, r0, c2, c0, 2           @ TTBCR = 0: TTBR0 only
    mcr p15, 0, r12, c2, c0, 0          @ TTBR0
    mvn r0, #0
    mcr p15, 0, r0, c3, c0, 0           @ DACR: all domains manager
    dsb
    isb
    mrc p15, 0, r0, c1, c0, 0
    bic r0, r0, #(1 << 1)               @ A: no alignment checks
    bic r0, r0, #(3 << 28)              @ TRE, AFE off: TEX/C/B as written
    orr r0, r0, #((1 << 0) | (1 << 2))  @ M, C
    mcr p15, 0, r0, c1, c0, 0
    isb
    pop {r4-r11, pc}

/*
 * mmu_off: write everything cached back to DRAM, then M and C off. The
 * registers pushed with the cache on are cleaned by the first pass, so the
 * pop (uncached) reads them back from DRAM.
 */
    .global mmu_off
mmu_off:
    push {r4-r11, lr}
    bl  dcache_clean_inv_all
    mrc p15, 0, r0, c1, c0, 0
    bic r0, r0, #((1 << 0) | (1 << 2))
    mcr p15, 0, r0, c1, c0, 0
    isb
    bl  dcache_clean_inv_all
    mov r0, #0
    mcr p15, 0, r0, c8, c7, 0           @ TLBIALL
    mcr p15, 0, r0, c7, c5, 0           @ ICIALLU
    mcr p15, 0, r0, c7, c5, 6           @ BPIALL
    dsb
    isb
    pop {r4-r11, pc}

/*
 * xnu_jump(entry_phys, boot_args_phys, step): hand the CPU to the iOS kernel.
 * Its _start wants SVC, MMU and caches off, r0 = boot_args (physical),
 * r1 = 0 for a cold boot. The shim never enabled the D-cache, but LK's
 * lines are cleaned out anyway before the kernel turns caching on.
 */
    .global xnu_jump
xnu_jump:
    cpsid aif
    push {r0, r1, r2, r3}
    bl  dcache_clean_inv_all
    pop {r4, r5, r6, r7}
    mov r0, #6                          @ XSTEP_CACHES -> *step (uncached store)
    str r0, [r6]
    dsb
    mov r0, r5
    mov r1, #0
    mcr p15, 0, r1, c7, c5, 0           @ ICIALLU
    mcr p15, 0, r1, c7, c5, 6           @ BPIALL
    mcr p15, 0, r1, c8, c7, 0           @ TLBIALL
    dsb
    isb
    bx  r4

/*
 * Exception vectors. Every exception is unexpected in this stage (IRQs
 * stay masked), so each one is reported on screen and in the persistent
 * log by fault_entry(), which then keeps the reboot keys working.
 * Frame on the exception stack: spsr, sp_svc, lr_svc, r0-r12, pc.
 */
.macro EXC kind, adj, mode
    sub lr, lr, #\adj
    stmfd sp!, {r0-r12, lr}
    mrs r0, spsr
    cps #MODE_SVC
    mov r1, sp
    mov r2, lr
    cps #\mode
    stmfd sp!, {r0, r1, r2}
    mov r0, #\kind
    mov r1, sp
    bl  fault_entry
99: wfi
    b   99b
.endm

    .balign 32
vectors:
    b   exc_reset
    b   exc_undef
    b   exc_svc
    b   exc_pabt
    b   exc_dabt
    b   exc_hyp
    b   exc_irq
    b   exc_fiq

exc_reset:  EXC 0, 0, MODE_SVC
exc_undef:  EXC 1, 4, MODE_UND
exc_svc:    EXC 2, 4, MODE_SVC
exc_pabt:   EXC 3, 4, MODE_ABT
exc_dabt:   EXC 4, 8, MODE_ABT
exc_hyp:    EXC 5, 0, MODE_SVC
exc_irq:    EXC 6, 4, MODE_IRQ
exc_fiq:    EXC 7, 4, MODE_FIQ

/*
 * uint32_t smc_call4(r0, r1, r2, r3): a secure monitor call (SCM), r0 back.
 * The secure world may change any general register; keep ours.
 */
    .text
    .balign 4
    .global smc_call4
smc_call4:
    push {r4-r11, lr}
    dsb sy
    smc #0
    pop {r4-r11, pc}

/*
 * uint32_t smc_call7(r0, r1, r2, r3, a4, a5, a6, uint32_t *a6_out): an
 * SMCCC call with six arguments in r0-r5 and r6 (Qualcomm's session id for
 * resuming an interrupted call). r6 back goes to *a6_out unless NULL.
 */
    .balign 4
    .global smc_call7
smc_call7:
    push {r4-r11, lr}                   @ 36 bytes: stack arguments from sp+36
    ldr r4, [sp, #36]
    ldr r5, [sp, #40]
    ldr r6, [sp, #44]
    dsb sy
    smc #0
    ldr r7, [sp, #48]
    cmp r7, #0
    strne r6, [r7]
    pop {r4-r11, pc}

/*
 * The secondary-CPU pen (shim/include/smp.h), copied to SMP_PEN_PHYS and
 * run there by cores 1-3 straight from TZ: MMU and caches off, ARM state.
 * Position-independent; its mailbox is SMP_MBOX_OFF past its start.
 */
    .balign 32
    .global smp_pen
smp_pen:
    cpsid aif
    mrc p15, 0, r4, c0, c0, 5           @ MPIDR
    and r5, r4, #3                      @ core number in the cluster (Aff0)
    adr r6, smp_pen
    add r6, r6, #SMP_MBOX_OFF
    add r7, r6, r5, lsl #2              @ this core's slot in each array
    str r4, [r7, #SMP_MB_MPIDR]
    mrc p15, 0, r8, c1, c0, 0
    str r8, [r7, #SMP_MB_SCTLR]
    mrs r8, cpsr
    str r8, [r7, #SMP_MB_CPSR]
    movw r8, #(SMP_ALIVE & 0xffff)
    movt r8, #(SMP_ALIVE >> 16)
    orr r8, r8, r5
    dsb sy
    str r8, [r7, #SMP_MB_ALIVE]
    dsb sy
    sev
1:  wfe
    ldr r8, [r7, #SMP_MB_RELEASE]
    cmp r8, #0
    beq 1b
    ldr r9, [r7, #SMP_MB_ALIVE]
    orr r9, r9, #SMP_LEFT               @ "left the pen", for the kext's log
    str r9, [r7, #SMP_MB_ALIVE]
    dsb sy
    isb
    mov r0, r5
    bx r8
    .global smp_pen_end
smp_pen_end:
