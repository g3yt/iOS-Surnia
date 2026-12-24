@ Sandboxed programs may read what is under /Library/ (Thumb).
@
@ Substrate, which came with Cydia's update on 2026-12-23, has dyld load
@ /Library/Frameworks/CydiaSubstrate.framework/... into every program. The sandbox kext
@ refuses that file to Safari, Mail and some services, and dyld then ends them
@ ("deny file-read-data ... SubstrateBootstrap.dylib", signal 5). Jailbreaks change the
@ same function, and allow far more: here only the three read operations, and only on
@ files whose real path begins with /Library/, which holds nothing personal (that is
@ all in /private/var). Writing and everything else is decided as before.
@
@ evaluate(result *r0, profile r1, operation r2, args *r3) at 0x80b23450: result =
@ { errno, flags }; args + 0x14 = the vnode, if any. sb_read replaces its first two
@ instructions (push {r4-r7, lr}; add r7, sp, #12), done here. An early return leaves
@ nothing to free: the evaluator caches things in args only later.
@ Assembled by tools/hookasm.py patches/hooks/sbread.s 0x80083b40.
    .syntax unified
    .arch armv7-a
    .thumb
    .text
.equ BACK, 0x80b23454
.equ LEN, 0x100
    .global _start
    .thumb_func
_start:
    .global sb_read
    .thumb_func
sb_read:
    push    {r4, r5, r6, r7, lr}
    add     r7, sp, #12
    sub     r4, r2, #13                 @ file-read-data, -metadata, -xattr: 13, 14, 15
    cmp     r4, #2
    bhi     1f
    ldr     r6, [r3, #0x14]
    cbz     r6, 1f
    push    {r0, r1, r2, r3}
    sub     sp, #LEN + 8
    mov     r5, #LEN
    str     r5, [sp, #LEN]
    mov     r0, r6
    mov     r1, sp
    add     r2, sp, #LEN
    ldr     r5, vn_getpath
    blx     r5
    cbnz    r0, 2f                      @ no path, or a longer one: decided as before
    ldr     r4, [sp]
    ldr     r5, lib1
    cmp     r4, r5
    ittt    eq
    ldreq   r4, [sp, #4]
    ldreq   r5, lib2
    cmpeq   r4, r5
    itt     eq
    ldrbeq  r4, [sp, #8]
    cmpeq   r4, #'/'
    bne     2f
    add     sp, #LEN + 8
    pop     {r0, r1, r2, r3}
    movs    r1, #0
    str     r1, [r0]
    str     r1, [r0, #4]
    pop     {r4, r5, r6, r7, pc}
2:  add     sp, #LEN + 8
    pop     {r0, r1, r2, r3}
1:  b.w     BACK
    .balign 4, 0
vn_getpath: .word 0x800aad35
lib1:   .ascii "/Lib"
lib2:   .ascii "rary"
