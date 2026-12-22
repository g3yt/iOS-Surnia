/*
 * Cache and GPU stress (`make GSTRESS=<seconds> [DEAD=<seconds>]`, #included
 * at the end of gpu.c; boot it with msmsd=0 so no storage is touched). The
 * freeze of 2026-12-22 (run fp16): core 0 stopped for good just after a timer
 * interrupt had landed in ring_kick's flush_dcache. Here four threads dirty
 * and flush memory all the time, large and small ranges, with GPU submits that
 * make the CP read a lot, so nearly every tick on both cores lands in a flush.
 *
 * What it found: 17 ring dwords a submit, so submit 3854 ends the ring at
 * exactly 0 and ring_kick flushed 0 bytes, which Apple's routine takes as 4 GB.
 * Every 8192 submits come by there once.
 *
 * Way out: when a core is gone for 20 s the other resets the phone (watch.c).
 * The PMIC's watchdog is armed and petted as well, but it did NOT reset the
 * phone in the first run; why is unknown. DEAD: stop petting it
 * after that long, to try it (the reset at the end still comes otherwise).
 */
#include "gpusvc.h"
int cpu_number(void);
int ml_set_interrupts_enabled(int on);
int spmi_write(uint8_t sid, uint16_t addr, uint8_t val);        /* kext/msmfb */

#define GS_FROM_MS 90000u       /* iOS starts core 1 at about 84 s */
#define GS_THREADS 4
#define GS_BIG     (512u << 10)
#define GS_IB      (128u << 10)
static struct {
    volatile uint32_t loops[GS_THREADS], cpu[2], submits, timeouts, bad;
} gs;

/* The timer runs from power on, time spent in fastboot included (2026-12-22:
 * the test was over before it began). The times here are those of a boot
 * straight from a restart, where the driver starts at about 40 s. */
#define GS_DRIVER_MS 40000u
static uint32_t gs_skew;

static uint32_t gs_ms(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns / 1000000u) - gs_skew;
}

static void gs_wd(int on)
{
    spmi_write(0, 0x857, 0);                    /* off while it is set up */
    IODelay(500);
    if (!on)
        return;
    spmi_write(0, 0x854, 40);                   /* S1, seconds */
    spmi_write(0, 0x855, 1);                    /* S2 */
    spmi_write(0, 0x856, 1);                    /* warm reset: RAM is kept */
    spmi_write(0, 0x857, 0x80);
    spmi_write(0, 0x858, 1);                    /* pet */
}

static void gs_thread(void *arg, int wr)
{
    (void)wr;
    uint32_t me = (uint32_t)(uintptr_t)arg, x = me * 7919u + 1u;
    struct gbo *big = gpu_bo_new(GS_BIG, 0), *ib = gpu_bo_new(GS_IB, 0);
    if (!big || !ib) {
        gpu_ramlog("GSTRESS: no memory\n");
        return;
    }
    uint32_t *w = (uint32_t *)big->va, *c = (uint32_t *)ib->va;
    for (uint32_t i = 0; i < GS_IB / 4u; i++)
        c[i] = 0x80000000u;                     /* PKT2: nothing, but the CP reads it */
    while (gs_ms() < GS_FROM_MS)
        IOSleep(100);
    for (;;) {
        x = x * 1103515245u + 12345u;
        /* a large flush, as gpu_submit_locked's */
        for (uint32_t i = 0; i < GS_BIG / 4u; i += 8)
            w[i] = x ^ i;
        flush_dcache((uint32_t)(uintptr_t)w, GS_BIG, 0);
        /* small ones, as ring_kick's */
        for (uint32_t k = 0; k < 400; k++) {
            uint32_t at = (x >> 3) + k * 1031u, len = 8u + (k & 63u);
            at %= GS_BIG / 4u - 128u;
            for (uint32_t i = 0; i < len; i++)
                w[at + i] = x + i;
            flush_dcache((uint32_t)(uintptr_t)&w[at], len * 4u, 0);
            __asm__ volatile("dsb sy" ::: "memory");
            if (w[at] != x)
                __sync_fetch_and_add(&gs.bad, 1);
        }
        uint32_t off = 0, bytes = GS_IB;
        struct gbo *bos[2] = { ib, big };
        gpu_lock();
        uint32_t seq = gpu_submit_locked(&ib, &off, &bytes, 1, bos, 2);
        gpu_unlock();
        if (seq)
            __sync_fetch_and_add(&gs.submits, 1);
        if ((gs.loops[me] & 3u) == me && gpu_wait(seq, gpu_now_ns() + 1000000000ull) != kIOReturnSuccess)
            __sync_fetch_and_add(&gs.timeouts, 1);
        gs.loops[me]++;
        gs.cpu[cpu_number() & 1]++;
    }
}

/* The pool's memory over the whole test: every word of nearly all of it holds
 * its own value, looked at again at the end (does anything else write there?). */
#define GS_FILL 32u
static struct gbo *gs_fill[GS_FILL];

static void gs_pool(int check)
{
    char b[120];
    uint32_t bad = 0, mb = 0, first = 0;
    for (uint32_t i = 0; i < GS_FILL; i++) {
        if (!check && i < GS_FILL)
            gs_fill[i] = gpu_bo_new(7u << 20, 0);
        struct gbo *f = gs_fill[i];
        if (!f)
            break;
        uint32_t *w = (uint32_t *)f->va, n = f->size / 4u;
        flush_dcache((uint32_t)(uintptr_t)w, f->size, 0);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t v = (f->phys + k * 4u) ^ 0x5a5a5a5au;
            if (!check)
                w[k] = v;
            else if (w[k] != v && !bad++)
                first = f->phys + k * 4u;
        }
        if (!check)
            flush_dcache((uint32_t)(uintptr_t)w, f->size, 0);
        mb += f->size >> 20;
    }
    snprintf(b, sizeof b, "GSTRESS pool %s: %u MB from %08x, %u words bad (first %08x)\n", check ? "checked" : "filled",
             mb, gs_fill[0] ? gs_fill[0]->phys : 0, bad, first);
    gpu_ramlog(b);
}

static void gs_minder(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    char b[200];
    while (gs_ms() < GS_FROM_MS - 5000u)
        IOSleep(200);
    volatile uint32_t *imem = (volatile uint32_t *)ml_io_map(0x08600000u, 0x1000);
    volatile uint32_t *hold = (volatile uint32_t *)ml_io_map(0x004ab000u, 0x1000);
    imem[0x65c / 4] = 0x77665500u;              /* LK: fastboot, whatever resets us */
    __asm__ volatile("dsb sy" ::: "memory");
    gs_deadline = gs_skew + GS_FROM_MS + GSTRESS * 1000u + 30000u;    /* watch.c's clock has no skew */
    gs_hold = hold;
    gs_wd(1);
    gpu_ramlog("GSTRESS: PMIC watchdog armed\n");
    gs_pool(0);
    for (uint32_t t = 0;; t++) {
#ifdef GSTRESS_DEAD     /* to try the watchdog: no more pets, but the reset below still comes */
        if (gs_ms() < GS_FROM_MS + GSTRESS_DEAD * 1000u)
#endif
        spmi_write(0, 0x858, 1);
        uint32_t now = gs_ms(), end = now > GS_FROM_MS + GSTRESS * 1000u;
        if (t % 10u == 0 || end) {
            snprintf(b, sizeof b, "GSTRESS %s %u ms: loops %u %u %u %u, on cores %u/%u, submits %u, timeouts %u, bad %u\n",
                     end ? "end: time is up" : "at", now, gs.loops[0], gs.loops[1], gs.loops[2], gs.loops[3],
                     gs.cpu[0], gs.cpu[1], gs.submits, gs.timeouts, gs.bad);
            gpu_ramlog(b);
        }
        if (end) {
            gs_pool(1);
            gs_wd(0);
            hold[0] = 0;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        IOSleep(1000);
    }
}

static void gs_start(void)
{
    uint32_t t0 = gs_ms();
    gs_skew = t0 > GS_DRIVER_MS ? t0 - GS_DRIVER_MS : 0;
    for (uint32_t i = 0; i <= GS_THREADS; i++) {
        void *th = 0;
        kernel_thread_start(i < GS_THREADS ? gs_thread : gs_minder, (void *)(uintptr_t)i, &th);
    }
}
