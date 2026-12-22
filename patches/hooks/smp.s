.syntax unified
.arm
@ Core 1 for iOS (shim/include/smp.h, "Handing core 1 to iOS"). Placed at
@ 0x800839a0 in the exception-vector page's zero padding; kpatch lines from
@ tools/hookasm.py patches/hooks/smp.s 0x800839a0.

.equ MB_TTB, 0xBFFFFF84             @ SMP_MBOX_PHYS + SMP_MB_TTB
.equ COMMON_MMU_ON, 0x8008636c      @ _start's shared MMU-on code
.equ GIC_VA, 0x8033d950             @ gic_init's ml_io_map(0x0b000000, 0x3000)
.equ PE_CPU_MACHINE_INIT, 0x8026488d @ Thumb
.equ CPU_SIGNAL_HANDLER, 0x8007c7e8 @ ARM; ml_processor_register's IPI handler
.equ ICENABLER_BACK, 0x8008324c     @ gic_irq, after "lsr r5, r3, #5"
.equ SEEN, 0x802d1e70               @ SMP_SEEN_VA: one word per core
.equ IPI_SGI, 1                     @ SMP_IPI_SGI

@ smp_ttb1 (ARM, MMU off, physical addresses): the secondary entry
@ (0x80086010, cpu_data+0xb0 via the reset stub) branches here at 0x800860c4
@ instead of to the shared MMU-on code. The kernel's TTBR1 is replaced by the
@ shim's bring-up table, which maps the physical section of the MMU-on code
@ onto itself and VA 0x800xxxxx onto the kernel. TTBR0 keeps the kernel's
@ table: the code at 0x80086418, reached through the literal at 0x80086414,
@ loads both TTBRs from TTBR0 + 0x4000 and flushes the TLB. Without a table
@ in the mailbox (0) the kernel's own stays, as before.
smp_ttb1:
    movw  ip, #:lower16:MB_TTB
    movt  ip, #:upper16:MB_TTB
    ldr   ip, [ip]
    cmp   ip, #0
    mcrne p15, 0, ip, c2, c0, 1     @ TTBR1, walks non-cacheable
    isb
    b     COMMON_MMU_ON

@ sgi_chk (ARM): gic_irq branches here at 0x80083248, where an ID below 1020
@ that is not the timer used to be disabled. r0 = IAR, r1 = GICD, r2 = GICC,
@ r3 = ID. An SGI is an IPI (SMP_IPI_SGI, from the kext's 'IPID'): EOI it
@ (the whole IAR, with the source CPU), then run the kernel's IPI handler,
@ which reads the pending signals from this CPU's cpu_data; it returns to
@ fleh_irq. Other IDs go on to the ICENABLER path as before.
sgi_chk:
    cmp   r3, #16
    lsrhs r5, r3, #5
    bhs   ICENABLER_BACK
    str   r0, [r2, #0x10]           @ GICC_EOIR
    movw  ip, #:lower16:CPU_SIGNAL_HANDLER
    movt  ip, #:upper16:CPU_SIGNAL_HANDLER
    b     wd_call

@ smp_cpuinit (ARM, MMU on): cpu_machine_init (0x8007d4d0, every CPU, before
@ it enables interrupts) calls here at 0x8007d524 instead of
@ PE_cpu_machine_init; r0, r1 are its arguments. Once gic_init has run (its
@ VA is set), the banked per-CPU state that gic_init set up on cpu0 is set on
@ this core: PPI 20 priority 0xa0 and enable, the IPI SGI enable, GICC PMR
@ 0xf0 and enable. The virtual timer is armed (TVAL far out, CTL = enabled,
@ unmasked) only if it is not already running unmasked, so cpu0's pending
@ deadline is kept. The core's MPIDR goes to SEEN[core] (cleaned to DRAM:
@ the post-mortem can peek it). Then PE_cpu_machine_init as before.
smp_cpuinit:
    push  {r0, r1, r2, r3}
    movw  ip, #:lower16:GIC_VA
    movt  ip, #:upper16:GIC_VA
    ldr   ip, [ip]
    cmp   ip, #0
    beq   2f
    mov   r2, #0xa0
    strb  r2, [ip, #0x414]          @ GICD_IPRIORITYR, ID 20 (banked)
    mov   r2, #(1 << IPI_SGI)
    orr   r2, r2, #(1 << 20)
    str   r2, [ip, #0x100]          @ GICD_ISENABLER0 (banked)
    add   r3, ip, #0x2000
    mov   r2, #0xf0
    str   r2, [r3, #4]              @ GICC_PMR
    mov   r2, #1
    str   r2, [r3]                  @ GICC_CTLR
    mrc   p15, 0, r2, c14, c3, 1    @ CNTV_CTL
    and   r2, r2, #3
    cmp   r2, #1
    beq   1f
    mvn   r2, #0x80000000
    mcr   p15, 0, r2, c14, c3, 0    @ CNTV_TVAL
    mov   r2, #1
    mcr   p15, 0, r2, c14, c3, 1
    isb
1:  mrc   p15, 0, r2, c0, c0, 5     @ MPIDR
    and   r3, r2, #3
    movw  ip, #:lower16:SEEN
    movt  ip, #:upper16:SEEN
    str   r2, [ip, r3, lsl #2]
    dsb
    mcr   p15, 0, ip, c7, c10, 1    @ DCCMVAC
    dsb
2:  pop   {r0, r1, r2, r3}
    movw  ip, #:lower16:PE_CPU_MACHINE_INIT
    movt  ip, #:upper16:PE_CPU_MACHINE_INIT
    bx    ip

@ wd_call (ARM, in the IRQ, interrupts off): every timer tick (msgflush's last
@ branch, 0x80083518) and every IPI (sgi_chk) pass here on their way to the
@ kernel's handler in ip. r4 = this CPU's cpu_data, +0xbc: the interrupted state (pc +0x3c,
@ lr +0x38); r5 is gone by then (gic_irq's backtrace).
@ Calls the msmaudio kext's watch function, once it has put it in WD_FN
@ (kext/msmaudio/watch.c), then goes on.
.equ WD_FN, 0x802d1e40
wd_call:
    push  {r0, r1, r2, r3, r4, ip, lr}
    movw  r3, #:lower16:WD_FN
    movt  r3, #:upper16:WD_FN
    ldr   r3, [r3]
    cmp   r3, #0
    beq   3f
    ldr   r0, [r4, #0xbc]
    mov   r4, sp
    bic   sp, sp, #7
    blx   r3
    mov   sp, r4
3:  pop   {r0, r1, r2, r3, r4, ip, lr}
    bx    ip
