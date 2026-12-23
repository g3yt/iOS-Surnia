/*
 * The vendor GPU driver's own commands, for comparison with Mesa's: this program
 * exports ioctl and mmap, which the loader gives to libgsl too. Submit number cap_now
 * from when that is set writes its command buffers and every buffer the driver has mapped
 * (4 MB at most each) to CAP_FILE: "BUF\0" gpuaddr size data..., "IB1\0" gpuaddr dwords.
 */
#include <stdarg.h>
#define CAP_FILE "/data/local/tmp/cap.bin"
int open(const char *, int, ...);
long write(int, const void *, unsigned long);
int close(int);
int *__errno(void);
long cap_sys(long a, long b, long c, long d, long e, long f, long nr);
__asm__(".text\n.arm\n.global cap_sys\n.type cap_sys,%function\ncap_sys:\n push {r4,r5,r7,lr}\n ldr r4,[sp,#16]\n"
        " ldr r5,[sp,#20]\n ldr r7,[sp,#24]\n svc 0\n pop {r4,r5,r7,pc}\n");
static struct { uint32_t id, gpu, size; void *cpu; } cap_b[1024];
static int cap_n, cap_now, cap_fd = -1, cap_submits;
static void cap_dump(uint32_t list, uint32_t n)
{
    int f = open(CAP_FILE, 01 | 0100 | 01000, 0644);
    for (int i = 0; i < cap_n; i++) {
        if (!cap_b[i].gpu || !cap_b[i].size || cap_b[i].size > 4u << 20)
            continue;
        if (!cap_b[i].cpu) {
            long p = cap_sys(0, cap_b[i].size, 1, 1, cap_fd, cap_b[i].id, 192);
            if ((unsigned long)p > 0xfffff000ul)
                continue;
            cap_b[i].cpu = (void *)p;
        }
        uint32_t h[3] = { 0x00465542u, cap_b[i].gpu, cap_b[i].size };
        write(f, h, 12);
        long w = write(f, cap_b[i].cpu, cap_b[i].size);
        printf("cap: buffer %08x + %x: %ld\n", cap_b[i].gpu, cap_b[i].size, w);
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t *d = (const uint32_t *)list + 4 * i;
        uint32_t h[3] = { 0x00314249u, d[0], d[2] };
        write(f, h, 12);
        printf("cap: ib %08x, %u dwords\n", d[0], d[2]);
    }
    close(f);
}
/* Registers the driver's commands set to be given another value (REG=VALUE arguments):
 * what one setting is worth, measured with everything else the vendor's. */
static struct { uint32_t reg, val, hits; } cap_poke[8];
static int cap_npoke, cap_poke_on = 1;
static void cap_poke_ib(uint32_t gpu, uint32_t n)
{
    uint32_t *w = 0;
    for (int i = 0; i < cap_n; i++)
        if (cap_b[i].cpu && gpu >= cap_b[i].gpu && gpu + 4 * n <= cap_b[i].gpu + cap_b[i].size)
            w = (uint32_t *)((char *)cap_b[i].cpu + (gpu - cap_b[i].gpu));
    for (uint32_t i = 0; w && i < n;) {
        uint32_t h = w[i++], c = (h >> 16 & 0x3fffu) + 1u;
        if (h >> 30 == 2u || !h)
            continue;
        if (h >> 30 == 1u)
            return;
        for (uint32_t k = 0; !(h >> 30) && k < c && i + k < n; k++)
            for (int p = 0; p < cap_npoke; p++)
                if ((h & 0x7fffu) + k == cap_poke[p].reg) {
                    w[i + k] = cap_poke[p].val;
                    cap_poke[p].hits++;
                }
        i += c;
    }
}
static uint32_t cap_hex(const char **s)
{
    uint32_t v = 0;
    for (; **s && **s != '='; ++*s)
        v = v << 4 | (uint32_t)(**s <= '9' ? **s - '0' : (**s | 32) - 'a' + 10);
    if (**s == '=')
        ++*s;
    return v;
}
__attribute__((visibility("default"), used)) int ioctl(int fd, int req, ...)
{
    va_list ap;
    va_start(ap, req);
    uint32_t *a = va_arg(ap, uint32_t *);
    va_end(ap);
    uint32_t r = (uint32_t)req & 0xffffu;
    if (cap_npoke && cap_poke_on && (r == 0x0910u || r == 0x093du)) {
        const uint32_t *l = (const uint32_t *)(r == 0x0910u ? a[1] : a[2]);
        for (uint32_t i = 0, n = r == 0x0910u ? a[2] : a[3]; i < n; i++)
            cap_poke_ib(l[4 * i], l[4 * i + 2]);
    }
    if (r == 0x0910u || r == 0x093du) {
        cap_submits++;
        if (cap_now && !--cap_now) {
            if (r == 0x0910u)
                cap_dump(a[1], a[2]);
            else
                cap_dump(a[2], a[3]);
        }
    }
    long rc = cap_sys(fd, req, (long)a, 0, 0, 0, 54);
    if (rc < 0) {
        *__errno() = (int)-rc;
        return -1;
    }
    if (cap_n < 1024 && (r == 0x0934u || r == 0x092fu)) {
        cap_fd = fd;
        cap_b[cap_n].id = r == 0x0934u ? a[0] : a[0] >> 12;
        cap_b[cap_n].gpu = r == 0x0934u ? a[4] : a[0];
        cap_b[cap_n].size = r == 0x0934u ? a[2] : a[1];
        cap_b[cap_n++].cpu = 0;
    }
    if (r == 0x0935u)
        for (int i = 0; i < cap_n; i++)
            if (cap_b[i].id == a[0])
                cap_b[i].gpu = cap_b[i].id = 0;
    return (int)rc;
}
static void *cap_mmap(void *at, unsigned long len, int prot, int flags, int fd, uint32_t page)
{
    long p = cap_sys((long)at, (long)len, prot, flags, fd, (long)page, 192);
    if ((unsigned long)p > 0xfffff000ul) {
        *__errno() = (int)-p;
        return (void *)-1;
    }
    if (fd >= 0 && fd == cap_fd)
        for (int i = 0; i < cap_n; i++)
            if (cap_b[i].id == page) {
                cap_b[i].cpu = (void *)p;
                if (!cap_b[i].gpu)              /* the address space is shared: the CPU's is the GPU's */
                    cap_b[i].gpu = (uint32_t)p;
            }
    return (void *)p;
}
__attribute__((visibility("default"), used)) void *mmap(void *at, unsigned long len, int prot, int flags, int fd, long off)
{
    return cap_mmap(at, len, prot, flags, fd, (uint32_t)off >> 12);
}
__attribute__((visibility("default"), used)) void *mmap64(void *at, unsigned long len, int prot, int flags, int fd, long long off)
{
    return cap_mmap(at, len, prot, flags, fd, (uint32_t)(off >> 12));
}
