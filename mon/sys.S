/*
 * surniamon entry point and iOS 6 system call gates (ARM, user mode).
 *
 * Darwin ARM system calls, as 10B329's libsystem_kernel stubs make them: the
 * number in ip (r12), arguments in r0-r6 (a 64-bit argument takes two
 * registers, low word first, with no alignment gap: proc_info's is r3:r4),
 * `svc #0x80`, carry set on failure with the errno in r0, otherwise results
 * in r0 (and r1).
 */
    .syntax unified
    .arm
    .section .text.start, "ax"
    .global _start
_start:
    /* Static Mach-O, no dyld: the kernel's stack holds argc, argv, envp. */
    bic   sp, sp, #7
    bl    mon_main
    mov   ip, #1                 @ exit(status)
    svc   #0x80
1:  b     1b

    .text
/* long sys7(long num, long a0, long a1, long a2, long a3, long a4, long a5, long a6):
 * the result in r0, or -errno. */
    .global sys7
sys7:
    push  {r4-r6, lr}
    mov   ip, r0
    mov   r0, r1
    mov   r1, r2
    mov   r2, r3
    ldr   r3, [sp, #16]
    ldr   r4, [sp, #20]
    ldr   r5, [sp, #24]
    ldr   r6, [sp, #28]
    svc   #0x80
    rsbcs r0, r0, #0
    pop   {r4-r6, pc}

/* int sys_gettimeofday(uint32_t out[2]): seconds and microseconds come back
 * in r0 and r1 (libsystem_kernel's stub stores them the same way). The
 * kernel fills them in only when tp (r0) is not NULL (run 52 passed NULL and
 * read 0 every time), so out goes in r0 although the kernel does not write it. */
    .global sys_gettimeofday
sys_gettimeofday:
    push  {r4, lr}
    mov   r4, r0
    mov   r1, #0
    mov   ip, #116
    svc   #0x80
    bcs   2f
    stm   r4, {r0, r1}
    mov   r0, #0
    pop   {r4, pc}
2:  rsb   r0, r0, #0
    pop   {r4, pc}
