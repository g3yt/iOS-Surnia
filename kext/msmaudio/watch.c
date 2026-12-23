/*
 * The core watch (freeze of 2026-12-22: the recorder and most programs stopped
 * while touch went on). patches/hooks/smp.s calls watch_tick on each timer
 * tick and IPI, in the interrupt, on either core. It notes where the core was;
 * when the other core has not been seen for 1.5 s it sends it an IPI (an idle
 * core answers at once), and when a core does not answer, or the recorder
 * thread has not run for 3 s, writes what is known to ramoops: each core's
 * last place, its timer, and the recorder thread's own words. Nothing here
 * takes a lock or sleeps. Included by gpu.c.
 */
int cpu_number(void);
#define WD_FN   (*(void *volatile *)0x802d1e40u)
#define WD_GIC  (*(volatile uint32_t *volatile *)0x8033d950u)
#define WD_SEEN ((volatile uint32_t *)0x802d1e70u)

static struct {
    struct { volatile uint32_t ms, pc, lr, cpsr, thread, n, ctl, tval, pend, act, ping_ms, pings; } c[2];
    volatile uint32_t rec_ms, reports, last_ms, busy, late;
    void *rec;
} wd;

/* Where each core was at its last 16 ticks (every 10 ms, or an IPI). Each entry is
 * written through to RAM: after a reset the shim finds the block by its first two words
 * (shim/src/xnu.c, show_ticks) and copies it into ramoops. */
struct wd_trace { uint32_t ms, pc, cpsr, thread, lr, pend, act, tval; };
static struct { uint32_t magic[2], pad[14]; struct wd_trace t[2][16]; } wd_keep
    __attribute__((aligned(64))) = { .magic = { 0x4b434954u, 0x53574f48u } };     /* "TICKHOWS" */
#define wd_tr wd_keep.t

static uint32_t wd_ms(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns / 1000000u);
}

/* The calls a silent core was in: the kernel code addresses on the kernel stack
 * of the thread it last ran (thread +0x4cc: the stack's top; 16 KB), outermost first. */
static void wd_stack(int core)
{
    uint32_t t = wd.c[core].thread, top = t > 0x80000000u && !(t & 3) ? *(uint32_t *)(uintptr_t)(t + 0x4cc) : 0;
    if (top < 0x80004000u || top > 0xfffff000u || (top & 3))
        return;
    char b[200];
    int n = 0, words = 0;
    for (uint32_t a = top - 4; a > top - 0x1800u && words < 60; a -= 4) {
        uint32_t v = *(uint32_t *)(uintptr_t)a;
        if (v - 0x80001000u >= 0x2cf000u && v - 0x80500000u >= 0x601000u)
            continue;
        if (!n)
            n = snprintf(b, sizeof b, "WATCH: core %d stack -%03x:", core, top - a);
        n += snprintf(b + n, sizeof b - (uint32_t)n, " %08x", v);
        if (++words % 12 == 0) {
            snprintf(b + n, sizeof b - (uint32_t)n, "\n");
            gpu_ramlog(b);
            n = 0;
        }
    }
    if (n) {
        snprintf(b + n, sizeof b - (uint32_t)n, "\n");
        gpu_ramlog(b);
    }
}

/* A thread that must run on time came late: what both cores did meanwhile, newest
 * first (ms ago, pc with u for a program, thread). `slept`: of `us`, how much was sleep. */
void watch_late(const char *who, uint32_t us, uint32_t slept)
{
    static uint32_t told;
    if (told >= 40u)
        return;
    told++;
    uint32_t now = wd_ms();
    char b[240];
    snprintf(b, sizeof b, "LATE: %s, %u us between rounds (%u asleep) at %u ms, now core %d\n", who, us, slept, now,
             cpu_number() & 1);
    gpu_ramlog(b);
    for (int c = 0; c < 2; c++) {
        int n = snprintf(b, sizeof b, "LATE:  core %d:", c);
        for (uint32_t k = 1; k <= 7; k++) {
            const struct wd_trace *t = &wd_tr[c][(wd.c[c].n - k) & 15u];
            if (now - t->ms > us / 1000u + 20u)
                break;
            n += snprintf(b + n, sizeof b - (uint32_t)n, " %u:%s%08x/%05x", now - t->ms,
                          (t->cpsr & 31u) == 16u ? "u" : "", t->pc, t->thread & 0xfffffu);
        }
        snprintf(b + n, sizeof b - (uint32_t)n, "\n");
        gpu_ramlog(b);
    }
}

static void wd_report(const char *why, int me, uint32_t now)
{
    char b[200];
    snprintf(b, sizeof b, "WATCH: %s; at %u ms, told by core %d; recorder last ran at %u\n", why, now, me, wd.rec_ms);
    gpu_ramlog(b);
    for (int i = 0; i < 2; i++) {
        snprintf(b, sizeof b,
                 "WATCH: core %d seen %u ms, n %u, pc %08x lr %08x cpsr %08x thread %08x; timer ctl %x tval %d; "
                 "GIC pend %08x act %08x; pinged %u at %u\n",
                 i, wd.c[i].ms, wd.c[i].n, wd.c[i].pc, wd.c[i].lr, wd.c[i].cpsr, wd.c[i].thread, wd.c[i].ctl,
                 (int)wd.c[i].tval, wd.c[i].pend, wd.c[i].act, wd.c[i].pings, wd.c[i].ping_ms);
        gpu_ramlog(b);
    }
    if (wd.reports < 3 && now > wd.c[!me].ms + 1500u)
        wd_stack(!me);
    const uint32_t *t = wd.rec;
    if (t && wd.reports < 2)
        for (int i = 0; i < 192; i += 8) {
            snprintf(b, sizeof b, "WATCH: rec thread %08x+%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                     (uint32_t)(uintptr_t)t, i * 4, t[i], t[i + 1], t[i + 2], t[i + 3], t[i + 4], t[i + 5], t[i + 6],
                     t[i + 7]);
            gpu_ramlog(b);
        }
}

#if defined(GSTRESS) || defined(LAT) || (defined(WCN) && !defined(WIFI))  /* the stress test's way out when a core is gone: the live one resets the phone */
static volatile uint32_t *gs_hold, *gs_root, gs_deadline;
static void gs_rescue(uint32_t now, uint32_t other_seen)
{
    int root = gs_root && *gs_root;
    if (!gs_hold || (!root && now < gs_deadline && now < other_seen + 20000u))
        return;
    gpu_ramlog(root ? "WATCH: the root is mounted; resetting before anything is written\n"
                    : "WATCH: rescue: a core is gone or time is long up; resetting\n");
    gs_hold[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

static void watch_tick(const uint32_t *state)
{
    int me = cpu_number() & 1, o = !me;
    uint32_t now = wd_ms(), v;
    volatile uint32_t *gic = WD_GIC;
    wd.c[me].ms = now;
    wd.c[me].pc = state ? state[0x3c / 4] : 0;
    wd.c[me].lr = state ? state[0x38 / 4] : 0;
    wd.c[me].cpsr = state ? state[0x40 / 4] : 0;
    wd.c[me].thread = (uint32_t)(uintptr_t)current_thread();
    __asm__ volatile("mrc p15, 0, %0, c14, c3, 1" : "=r"(v));
    wd.c[me].ctl = v;                       /* bit 2: the timer's time has come */
    __asm__ volatile("mrc p15, 0, %0, c14, c3, 0" : "=r"(v));
    wd.c[me].tval = v;
    if (gic) {
        wd.c[me].pend = gic[0x200 / 4];     /* this core's own bank */
        wd.c[me].act = gic[0x300 / 4];
    }
    struct wd_trace *t = &wd_tr[me][wd.c[me].n & 15u];
    t->ms = now;
    t->pc = wd.c[me].pc;
    t->cpsr = wd.c[me].cpsr;
    t->thread = wd.c[me].thread;
    t->lr = wd.c[me].lr;
    t->pend = wd.c[me].pend;
    t->act = wd.c[me].act;
    t->tval = wd.c[me].tval;
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1\n\tdsb sy" :: "r"(t) : "memory");    /* DCCMVAC */
    wd.c[me].n++;
#if defined(GSTRESS) || defined(LAT) || (defined(WCN) && !defined(WIFI))
    gs_rescue(now, wd.c[o].n ? wd.c[o].ms : now);
    static uint32_t shown;                  /* that the stack words can be read at all */
    if (shown < 2 && wd.c[o].n > 3000u * (shown + 1)) {
        shown++;
        wd_stack(o);
    }
#endif

    int silent = 0;
    if (gic && WD_SEEN[1] && wd.c[o].n && now - wd.c[o].ms > 1500u && now > wd.c[o].ms) {
        if (now - wd.c[o].ping_ms > 1500u) {
            /* pinged since it was last seen, and no answer for 1.5 s */
            silent = wd.c[o].pings && wd.c[o].ping_ms > wd.c[o].ms;
            wd.c[o].ping_ms = now;
            wd.c[o].pings++;
            __asm__ volatile("dsb sy" ::: "memory");
            gic[0xf00 / 4] = (1u << (16 + o)) | 1u;      /* GICD_SGIR: SMP_IPI_SGI */
        }
    }
    int stuck = wd.rec_ms && now > wd.rec_ms + 3000u;
    if ((silent || stuck) && now - wd.last_ms > 2000u && wd.reports < 12u && !__sync_lock_test_and_set(&wd.busy, 1)) {
        wd.last_ms = now;
        wd_report(silent ? "a core does not answer" : "the recorder thread is stuck", me, now);
        wd.reports++;
        __sync_lock_release(&wd.busy);
    }
}

/* The recorder thread, each time round. */
static void watch_alive(void)
{
    wd.rec = current_thread();
    wd.rec_ms = wd_ms();
    if (!WD_FN)
        WD_FN = (void *)watch_tick;
}
