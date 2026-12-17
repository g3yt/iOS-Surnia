.syntax unified
.arm
@ identlate (ARM, 0x80083800, MMU off): _start writes the identity section of
@ its own code into L1 before the linear window, so with physBase inside
@ [virtBase, virtBase + memSize) the window entry overwrote it and the fetch
@ after "MMU on" went to the wrong page. The original store (0x80086238) is now
@ a nop; this writes the same entry (pc section | 0x1140e, r4 = L1) after every
@ other table store, then does the instruction it replaced (0x8008632c).
.equ ATTR_LO, 0x140e
.equ ATTR_HI, 0x0001
.equ BACK, 0x80086330
identlate:
    lsr   r7, pc, #20
    add   r5, r4, r7, lsl #2
    lsl   r7, r7, #20
    movw  fp, #ATTR_LO
    movt  fp, #ATTR_HI
    orr   fp, r7, fp
    str   fp, [r5]
    mov   fp, #0
    b     BACK

@ idfix (ARM, 0x80083828, MMU on, kernel VAs): _start "returns" here instead
@ of arm_init (literal 0x802d04bc), r0 = virtual boot_args. If the identity
@ section S is inside the window, put back its linear entry
@ ((S << 20) - virtBase + physBase | 0x1140e); arm_vm_init only clears the
@ identity range outside the window. Record at 0x802d1e60: +0 'IDFX',
@ +4 S, +8 entry written (0 = S outside the window), +0xc entry found.
.equ IDCODE, 0x80086228
.equ REC, 0x802d1e60
.equ ARM_INIT, 0x802b7768
idfix:
    push  {r4, r5, r6}
    ldr   r1, [r0, #4]
    ldr   r2, [r0, #8]
    ldr   r3, [r0, #12]
    ldr   r4, [r0, #16]
    sub   r4, r4, r2
    add   r4, r4, r1
    movw  ip, #:lower16:IDCODE
    movt  ip, #:upper16:IDCODE
    sub   ip, ip, r1
    add   ip, ip, r2
    lsr   ip, ip, #20
    add   r4, r4, ip, lsl #2
    ldr   r6, [r4]
    add   r3, r3, r1
    mov   r5, #0
    cmp   ip, r1, lsr #20
    blo   1f
    cmp   ip, r3, lsr #20
    bhs   1f
    lsl   r5, ip, #20
    sub   r5, r5, r1
    add   r5, r5, r2
    orr   r5, r5, #0x1400
    orr   r5, r5, #0x10000
    orr   r5, r5, #0xe
    str   r5, [r4]
    dsb
    mcr   p15, 0, r4, c7, c10, 1
    dsb
    mov   r3, #0
    mcr   p15, 0, r3, c8, c7, 0
    mcr   p15, 0, r3, c7, c5, 6
    dsb
    isb
1:  movw  r4, #:lower16:REC
    movt  r4, #:upper16:REC
    movw  r3, #0x5846
    movt  r3, #0x4944
    str   r3, [r4]
    str   ip, [r4, #4]
    str   r5, [r4, #8]
    str   r6, [r4, #0xc]
    dsb
    mcr   p15, 0, r4, c7, c10, 1
    dsb
    pop   {r4, r5, r6}
    b     ARM_INIT
