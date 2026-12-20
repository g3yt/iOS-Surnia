/* peek: read (or write) physical 32-bit registers through /dev/mem, for
 * root on the stock Android of this phone (tools/android_debug_boot.py).
 * No libc: static ARM Linux EABI, raw system calls.
 *   peek ADDR [COUNT]        prints COUNT words from ADDR (hex)
 *   peek ADDR = VALUE        writes one word, then reads it back
 * Build: make android-peek */
typedef unsigned int u32;

static long sys(long n, long a, long b, long c, long d, long e, long f)
{
    register long r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c, r3 __asm__("r3") = d,
                  r4 __asm__("r4") = e, r5 __asm__("r5") = f, r7 __asm__("r7") = n;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory");
    return r0;
}

static void out(const char *s, int n) { sys(4, 1, (long)s, n, 0, 0, 0); }

static u32 hex(const char *s)
{
    u32 v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    for (; *s; s++)
        v = v * 16 + (u32)(*s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10);
    return v;
}

static void put_hex(char *b, u32 v)
{
    for (int i = 7; i >= 0; i--, v >>= 4)
        b[i] = "0123456789abcdef"[v & 15];
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        out("usage: peek ADDR [COUNT] | peek ADDR = VALUE\n", 46);
        return 1;
    }
    u32 addr = hex(argv[1]), n = argc > 2 && argv[2][0] != '=' ? hex(argv[2]) : 1;
    int fd = (int)sys(5, (long)"/dev/mem", 2 | 0x101000 /* O_RDWR|O_SYNC */, 0, 0, 0, 0);
    if (fd < 0) {
        out("open /dev/mem failed\n", 21);
        return 1;
    }
    u32 base = addr & ~0xfffu, len = ((addr - base) + n * 4u + 0xfffu) & ~0xfffu;
    long m = sys(192, 0, len, 3 /* RW */, 1 /* SHARED */, fd, base >> 12);
    if (m < 0 && m > -4096) {
        out("mmap failed\n", 12);
        return 1;
    }
    volatile u32 *p = (volatile u32 *)(m + (addr - base));
    if (argc > 3 && argv[2][0] == '=')
        p[0] = hex(argv[3]);
    char line[20];
    for (u32 i = 0; i < n; i++) {
        put_hex(line, addr + 4u * i);
        line[8] = ':';
        line[9] = ' ';
        put_hex(line + 10, p[i]);
        line[18] = '\n';
        out(line, 19);
    }
    return 0;
}

__attribute__((naked, used)) void _start(void)
{
    __asm__ volatile("ldr r0, [sp]\n add r1, sp, #4\n bl main\n mov r7, #1\n svc 0\n");
}
