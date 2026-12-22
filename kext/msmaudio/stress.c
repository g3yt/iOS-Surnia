/*
 * Two-core stress (`make STRESS=<seconds>`, #included at the end of gpu.c;
 * boot it with msmsd=0 so no storage is touched): does a core stop, as in the
 * freeze of 2026-12-22, and what does an idle/wake round cost? Threads sleep,
 * pass a mutex around, and write shared memory, so both cores go idle and
 * wake all the time. Results go to ramoops (gpu_ramlog). Any thread that
 * still runs reports a silent core and resets the phone to fastboot.
 */
int cpu_number(void);
int ml_set_interrupts_enabled(int on);

#define ST_THREADS 8
#define ST_FROM_MS 90000u       /* iOS starts core 1 at about 84 s */
#define ST_WORDS   (64u * 1024u)            /* 256 KB: half the L2 */
static struct {
    volatile uint32_t loops[ST_THREADS], late_us[ST_THREADS], worst_us[ST_THREADS];
    volatile uint32_t seen_ms[2], wakes[2];
    volatile uint32_t lsleeps, llate_us, lates, shared, bad, reported, ended;
    uint32_t from_ms;
    void *lock;
    uint32_t *mem;
} st;

static uint64_t st_ns(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static void st_end(const char *why)
{
    if (!__sync_bool_compare_and_swap(&st.ended, 0, 1))
        return;
    char b[260];
    uint32_t n = 0, late = 0, worst = 0;
    for (int i = 0; i < ST_THREADS; i++) {
        n += st.loops[i];
        late += st.late_us[i] / 1000u;
        if (st.worst_us[i] > worst)
            worst = st.worst_us[i];
    }
    snprintf(b, sizeof b, "STRESS end: %s; %u ms, %u sleeps, %u ms late in all, worst %u us, cores woke %u/%u, light: %u sleeps, %u us late each; >30 ms late %u, bad %u\n",
             why, (uint32_t)(st_ns() / 1000000u) - st.from_ms, n, late, worst, st.wakes[0], st.wakes[1], st.lsleeps, st.lsleeps ? st.llate_us / st.lsleeps : 0, st.lates, st.bad);
    gpu_ramlog(b);
    volatile uint32_t *imem = (volatile uint32_t *)ml_io_map(0x08600000u, 0x1000);
    volatile uint32_t *hold = (volatile uint32_t *)ml_io_map(0x004ab000u, 0x1000);
    imem[0x65c / 4] = 0x77665500u;          /* LK: fastboot */
    __asm__ volatile("dsb sy" ::: "memory");
    hold[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void st_thread(void *arg, int wr)
{
    (void)wr;
    uint32_t me = (uint32_t)(uintptr_t)arg, part = ST_WORDS / ST_THREADS, x = me * 7919u + 1u;
    uint32_t *mine = st.mem + me * part;
    while (st_ns() < ST_FROM_MS * 1000000ull)
        IOSleep(100);
    for (;;) {
        uint32_t want = 1u + (x >> 16) % 3u;
        /* 0-1.5 ms of work: together more than one core's worth, so both are used */
        uint64_t until = st_ns() + (uint64_t)((x >> 8) % 1500u) * 1000u;
        /* every other 5 s: light, so the cores go idle all the time */
        int light = (uint32_t)(st_ns() / 5000000000ull) & 1u;
        while (!light && st_ns() < until)
            ;
        int c0 = cpu_number() & 1;
        uint64_t t0 = st_ns();
        IOSleep(want);
        uint64_t t1 = st_ns();
        uint32_t late = (uint32_t)((t1 - t0) / 1000u) - want * 1000u, ms = (uint32_t)(t1 / 1000000u);
        if ((int32_t)late > 30000 && ms - st.from_ms > 3000u && __sync_fetch_and_add(&st.lates, 1) < 40) {
            char b[120];
            snprintf(b, sizeof b, "STRESS: thread %u slept %u us too long at %u ms, core %d -> %d\n", me, late, ms, c0,
                     cpu_number() & 1);
            gpu_ramlog(b);
        }
        if (light && (int32_t)late > 0) {
            __sync_fetch_and_add(&st.lsleeps, 1);
            __sync_fetch_and_add(&st.llate_us, late);
        }
        if ((int32_t)late > 0) {
            st.late_us[me] += late;
            if (late > st.worst_us[me])
                st.worst_us[me] = late;
        }
        int c = cpu_number() & 1;
        st.seen_ms[c] = ms;
        __sync_fetch_and_add(&st.wakes[c], 1);
        /* dirty lines for the idle path to deal with, then read back */
        x = x * 1103515245u + 12345u;
        for (uint32_t i = 0; i < part; i += 16)
            mine[i] = x ^ i;
        lck_mtx_lock(st.lock);
        uint32_t was = st.shared;
        st.shared = was + 1u;
        for (volatile int k = 0; k < 200; k++)
            ;
        if (st.shared != was + 1u)
            __sync_fetch_and_add(&st.bad, 1);
        lck_mtx_unlock(st.lock);
        for (uint32_t i = 0; i < part; i += 16)
            if (mine[i] != (x ^ i))
                __sync_fetch_and_add(&st.bad, 1);
        st.loops[me]++;
#ifdef STRESS_WEDGE     /* to try the core watch (watch.c): core 1 stops for good */
        if (me == 0 && c == 1 && ms - st.from_ms > STRESS_WEDGE * 1000u) {
            ml_set_interrupts_enabled(0);
            if (cpu_number() == 1)
                for (;;)
                    ;
            ml_set_interrupts_enabled(1);
        }
#endif
        uint32_t other = st.seen_ms[!c];
        if (st.wakes[!c] && ms > other + 3000u && !__sync_lock_test_and_set(&st.reported, 1)) {
            char b[120];
            snprintf(b, sizeof b, "STRESS: core %d SILENT: last seen %u ms, now %u ms\n", !c, other, ms);
            gpu_ramlog(b);
        }
        if (st.reported && ms > other + 9000u)
            st_end("a core stopped");
        if (ms - st.from_ms > STRESS * 1000u)
            st_end("time is up");
    }
}

static void st_start(void)
{
    st.lock = IOLockAlloc();
    st.mem = IOMalloc(ST_WORDS * 4u);
    if (!st.lock || !st.mem)
        return;
    st.from_ms = ST_FROM_MS;
    gpu_ramlog("STRESS threads made\n");
    for (uint32_t i = 0; i < ST_THREADS; i++) {
        void *th = 0;
        kernel_thread_start(st_thread, (void *)(uintptr_t)i, &th);
    }
}
