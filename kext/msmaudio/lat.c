/*
 * How late a real-time thread wakes (`make LAT=1 REBOOT=<seconds>`, #included by
 * gpu.c; boot it with msmsd=0, so no storage is touched). The sound driver's
 * clock thread asked for 20 ms and got up to 58 in iOS (2026-12-23), and the
 * HAL's writes came late too. The same policy and IOSleep(20) here, alone and
 * beside kernel threads that spin as the SD card driver does.
 */
static volatile int lat_load, lat_mode;

__attribute__((unused)) static void lat_spin(void *arg, int wr)
{
    (void)wr;
    int me = (int)(uintptr_t)arg;
    for (;;) {
        if (lat_load <= me) {
            IOSleep(5);
            continue;
        }
        for (int i = 0; i < 500; i++)           /* about 1 ms at a time */
            IODelay(2);
        if (lat_mode)
            IOSleep(1);
    }
}

__attribute__((unused)) static void lat_thread(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    static const char *const what[] = { "alone", "1 spins", "2 spin", "3 spin", "3 spin and sleep" };
    static const uint8_t load[] = { 0, 1, 2, 3, 3 };
    uint64_t per, comp, cons;
    nanoseconds_to_absolutetime(20000000ull, &per);
    nanoseconds_to_absolutetime(2000000ull, &comp);
    nanoseconds_to_absolutetime(10000000ull, &cons);
    while (wd_ms() < 100000u || !wd.c[1].n)     /* iOS starts core 1 at about 84 s */
        IOSleep(100);
    for (int rt = 1; rt >= 0; rt--) {
        uint32_t tc[4] = { (uint32_t)per, (uint32_t)comp, (uint32_t)cons, 1 };
        int rc = rt ? thread_policy_set(current_thread(), 2, tc, 4) : thread_policy_set(current_thread(), 1, tc, 0);
        for (unsigned p = 0; p < sizeof load; p++) {
            uint32_t h[5] = { 0 }, worst = 0, shown = 0;
            lat_load = load[p];
            lat_mode = p == 4;
            for (int i = 0; i < 250; i++) {
                uint64_t t = mach_absolute_time(), ns = 0;
                IOSleep(20);
                absolutetime_to_nanoseconds(mach_absolute_time() - t, &ns);
                uint32_t us = (uint32_t)(ns / 1000u), late = us > 20000u ? us - 20000u : 0;
                h[late < 1000 ? 0 : late < 5000 ? 1 : late < 10000 ? 2 : late < 20000 ? 3 : 4]++;
                worst = late > worst ? late : worst;
                if (late >= 5000 && shown++ < 3) {
                    char b[200];
                    snprintf(b, sizeof b, "LAT:   %u us late, now %u ms on core %d; core 0 tick at %u pc %08x, core 1 at %u pc %08x\n",
                             late, wd_ms(), cpu_number(), wd.c[0].ms, wd.c[0].pc, wd.c[1].ms, wd.c[1].pc);
                    gpu_ramlog(b);
                }
            }
            char b[200];
            snprintf(b, sizeof b, "LAT: %s (%d), %s: under 1 ms %u, 5 ms %u, 10 ms %u, 20 ms %u, more %u; worst %u us\n",
                     rt ? "real time" : "normal", rc, what[p], h[0], h[1], h[2], h[3], h[4], worst);
            gpu_ramlog(b);
        }
    }
    lat_load = 0;
    gpu_ramlog("LAT: DONE\n");
    for (;;)
        IOSleep(60000);
}

#if LAT >= 2
/* `LAT=2`: big write-combined buffers, as iOS makes one for each app's screen, on
 * both cores: allocated (the kernel zeroes the pages through the cache), written,
 * the caches filled with something else, read back. A zero is a stale line written
 * over the picture. A real-time thread beside them sees what stalls the phone. */
#define BIG (640u * 1136u * 4u)
static volatile uint32_t ram_busy = LAT == 3;
static volatile uint32_t big_n[2], big_bad[2], big_lines[2], big_fail[2], big_stop;

__attribute__((unused)) static void big_thread(void *arg, int wr)
{
    (void)wr;
    int me = (int)(uintptr_t)arg;
    uint32_t *junk = IOMalloc(1u << 20);
    while (wd_ms() < 100000u || !wd.c[1].n || ram_busy)
        IOSleep(100);
    while (junk && !big_stop) {
        /* pageable, write-combined */
        void *md = IOBufferMemoryDescriptor_inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | 0x20u | 0x400u, BIG, 0);
        volatile uint32_t *p = md ? IOBufferMemoryDescriptor_getBytesNoCopy(md) : 0;
        if (!p || VCALL(md, VT_MD_PREPARE, IOReturn (*)(void *, uint32_t))(md, kIODirectionInOut)) {
            big_fail[me]++;
            if (md)
                os_release(md);
            IOSleep(50);
            continue;
        }
        uint32_t key = 0xa5000000u | (big_n[me] & 0xffffu) << 1 | 1u;
        for (uint32_t i = 0; i < BIG / 4; i++)
            p[i] = key;
        __asm__ volatile("dsb sy" ::: "memory");
        for (int k = 0; k < 2; k++)
            for (uint32_t i = 0; i < 1u << 18; i += 16)
                junk[i] += key;
        uint32_t last = ~0u;
        for (uint32_t i = 0; i < BIG / 4; i += 8)       /* both halves of each line */
            if (p[i] != key) {
                big_bad[me]++;
                if (i / 16 != last)
                    big_lines[me]++;
                last = i / 16;
            }
        VCALL(md, VT_MD_COMPLETE, IOReturn (*)(void *, uint32_t))(md, kIODirectionInOut);
        os_release(md);
        big_n[me]++;
        IOSleep(1);
    }
    IOSleep(60000);
}

__attribute__((unused)) static void big_watch(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    uint64_t per, comp, cons;
    nanoseconds_to_absolutetime(5000000ull, &per);
    nanoseconds_to_absolutetime(1000000ull, &comp);
    nanoseconds_to_absolutetime(4000000ull, &cons);
    uint32_t tc[4] = { (uint32_t)per, (uint32_t)comp, (uint32_t)cons, 1 };
    thread_policy_set(current_thread(), 2, tc, 4);
    while (wd_ms() < 100000u || !wd.c[1].n || ram_busy)
        IOSleep(100);
    for (int s = 0; s < 14; s++) {
        uint32_t worst = 0, over = 0;
        for (uint32_t t0 = wd_ms(); wd_ms() - t0 < 5000u;) {
            uint64_t t = mach_absolute_time(), ns = 0;
            IOSleep(5);
            absolutetime_to_nanoseconds(mach_absolute_time() - t, &ns);
            uint32_t us = (uint32_t)(ns / 1000u), late = us > 5000u ? us - 5000u : 0;
            worst = late > worst ? late : worst;
            over += late > 1000u;
        }
        char b[200];
        snprintf(b, sizeof b, "BIG: %u + %u buffers, stale lines %u + %u, no memory %u + %u; real-time thread late: worst %u us, over 1 ms %u times\n",
                 big_n[0], big_n[1], big_lines[0], big_lines[1], big_fail[0], big_fail[1], worst, over);
        gpu_ramlog(b);
    }
    big_stop = 1;
    gpu_ramlog("BIG: DONE\n");
    IOSleep(1000);
    gs_deadline = 1;                    /* back to fastboot */
    IOSleep(60000);
}
#endif

#if LAT == 3
/* `LAT=3`: does iOS own the RAM it was given (510 MB from 0xa0000000, less the hole
 * that patches/hooks/holeskip.s steps over)? 370 MB in use at once, each page with its
 * own mark at both ends, all read back; and where the pages are. LAT=2's test follows. */
#define RAM_BUFS 128u
static uint32_t ram_page(void *md, uint32_t o)
{
    uint32_t len = 0;
    return IOGeneralMemoryDescriptor_getPhysicalSegment(md, o * 4096u, &len, kIOMemoryMapperNone);
}

static void ram_thread(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    extern uint32_t mem_size;
    static void *md[RAM_BUFS];
    char b[200];
    while (wd_ms() < 100000u || !wd.c[1].n)
        IOSleep(100);
    uint32_t n = 0, bad = 0, hole = 0, below = 0, pages = 0, lo = ~0u, hi = 0;
    for (; n < RAM_BUFS; n++) {
        md[n] = IOBufferMemoryDescriptor_inTaskWithPhysicalMask(kernel_task, kIODirectionInOut | 0x20u, BIG, 0);
        volatile uint32_t *p = md[n] ? IOBufferMemoryDescriptor_getBytesNoCopy(md[n]) : 0;
        if (!p)
            break;
        if (VCALL(md[n], VT_MD_PREPARE, IOReturn (*)(void *, uint32_t))(md[n], kIODirectionInOut)) {
            os_release(md[n]);
            break;
        }
        for (uint32_t o = 0; o < BIG / 4096u; o++, pages++) {
            uint32_t pa = ram_page(md[n], o);
            p[o * 1024] = p[o * 1024 + 1023] = pa ^ 0x5a5a5a5au;
            lo = pa < lo ? pa : lo;
            hi = pa > hi ? pa : hi;
            hole += pa >= 0xaeff1000u && pa < 0xaf080000u;
            below += pa < 0xaeff1000u;
        }
        if (n % 32 == 31) {
            snprintf(b, sizeof b, "RAM: %u MB taken at %u ms\n", pages >> 8, wd_ms());
            gpu_ramlog(b);
        }
    }
    IOSleep(2000);
    for (uint32_t i = 0; i < n; i++) {
        volatile uint32_t *p = IOBufferMemoryDescriptor_getBytesNoCopy(md[i]);
        for (uint32_t o = 0; o < BIG / 4096u; o++) {
            uint32_t want = ram_page(md[i], o) ^ 0x5a5a5a5au;
            bad += p[o * 1024] != want || p[o * 1024 + 1023] != want;
        }
    }
    snprintf(b, sizeof b, "RAM: iOS has %u MB; %u buffers, %u pages (%u below the hole, %u in it), %08x-%08x, bad %u\n",
             mem_size >> 20, n, pages, below, hole, lo, hi, bad);
    gpu_ramlog(b);
    for (uint32_t i = 0; i < n; i++) {
        VCALL(md[i], VT_MD_COMPLETE, IOReturn (*)(void *, uint32_t))(md[i], kIODirectionInOut);
        os_release(md[i]);
    }
    gpu_ramlog("RAM: DONE\n");
    ram_busy = 0;
    IOSleep(60000);
}
#endif

__attribute__((unused)) static void lat_start(void)
{
    void *th = 0;
#if LAT >= 2
#if LAT == 3
    kernel_thread_start(ram_thread, 0, &th);
#endif
    volatile uint32_t *imem = (volatile uint32_t *)ml_io_map(0x08600000u, 0x1000);
    imem[0x65c / 4] = 0x77665500u;
    gs_deadline = 220000u;
    gs_hold = (volatile uint32_t *)ml_io_map(0x004ab000u, 0x1000);
#if LAT != 4                            /* 4: sndrec.c's tune, undisturbed */
    kernel_thread_start(big_thread, (void *)0, &th);
    kernel_thread_start(big_thread, (void *)1, &th);
    kernel_thread_start(big_watch, 0, &th);
#endif
    return;
#endif
    for (int i = 0; i < 3; i++)
        kernel_thread_start(lat_spin, (void *)(uintptr_t)i, &th);
    kernel_thread_start(lat_thread, 0, &th);
}
