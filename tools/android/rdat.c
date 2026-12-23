/* rdat DEVICE BLOCK COUNT [BLOCK COUNT ...]: 4 KB blocks to standard output. The
 * phone's own dd stops at 2 GB. Raw system calls: no C library, no large-file switches. */
static long sys(long n, long a, long b, long c, long d, long e)
{
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c,
                  r3 __asm__("r3") = d, r4 __asm__("r4") = e;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2), "r"(r3), "r"(r4) : "memory", "cc");
    return r0;
}
static unsigned long num(const char *s)
{
    unsigned long v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (unsigned long)(*s++ - '0');
    return v;
}
static char buf[1 << 16] __attribute__((aligned(4096)));
__attribute__((used)) int run(long *sp)
{
    long argc = sp[0];
    char **argv = (char **)(sp + 1);
    long fd = argc > 1 ? sys(5, (long)argv[1], 0400000, 0, 0, 0) : -1;  /* open, large files */
    if (fd < 0)
        return 1;
    for (long i = 2; i + 1 < argc; i += 2) {
        unsigned long at = num(argv[i]), n = num(argv[i + 1]);
        long long pos;
        if (sys(140, fd, (long)(at >> 20), (long)(at << 12), (long)&pos, 0))    /* _llseek */
            return 2;
        for (unsigned long left = n * 4096; left;) {
            long got = sys(3, fd, (long)buf, left < sizeof buf ? (long)left : (long)sizeof buf, 0, 0);
            if (got <= 0)
                return 3;
            for (long o = 0; o < got;) {
                long w = sys(4, 1, (long)(buf + o), got - o, 0, 0);
                if (w <= 0)
                    return 4;
                o += w;
            }
            left -= (unsigned long)got;
        }
    }
    return 0;
}
__attribute__((naked, used)) void _start(void)
{
    __asm__("mov r0, sp\n bic sp, sp, #7\n bl run\n mov r7, #1\n svc 0");
}
