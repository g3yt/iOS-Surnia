/*
 * MSMGPU: the Adreno 306 as an IOService (GPU plan step 2). Matched on
 * IOResources (tools/kextinject.py, the audio kext's personalities); its
 * user client (gpuuc.c) speaks Linux's msm DRM ABI (msmdrm.h).
 *
 * Memory: the GPU SMMU is in bypass (G0b), so the GPU sees physical
 * addresses and every buffer must be physically contiguous. At start, while
 * RAM is still unfragmented, the service takes one large contiguous pool
 * (POOL_MB_TRY, the first that succeeds) and hands out page runs from it
 * (first fit over a bitmap). New buffers are zeroed through the pool's
 * cached kernel mapping and cleaned to RAM; user space maps them
 * write-combined (msmdrm.h), so CPU and GPU agree without cache maintenance.
 *
 * Lifetimes: each buffer remembers the last submit that used it; closing a
 * busy buffer parks it on a zombie list, freed once that submit retires
 * (reaped on every allocation and submit).
 *
 * Fences are polled (no GPU interrupt yet): a short spin, then 1 ms sleeps.
 * A wait that passes 2 s logs the CP state once (gpu_hw_dump); at 6 s it resets
 * the GPU (gpu_hw_recover): the hung work is lost, everything after it runs.
 *
 * At start a self-test runs a command buffer through the real submit path:
 * two CP_MEM_WRITEs into a second buffer, then the fence.
 *
 * Security: the user client is open to every process (apps render through
 * the GL engine), and with the SMMU in bypass a command stream can make the
 * GPU write any physical address; CP_PROTECT guards only GPU registers. The
 * SMMU's own page tables would close that; not done yet.
 */
#include "kern.h"
#include "msmaudio.h"
#include "gpusvc.h"
#include "msmdrm.h"

#define LOG(fmt, ...) IOLog("msmgpu: " fmt "\n", ##__VA_ARGS__)

/* RAM taken from iOS for good: 64 MB holds a few full-screen render targets
 * (640x1136x4 = 2.8 MB each), textures and command buffers. */
static const uint32_t POOL_MB_TRY[] = { 64, 48, 32, 16 };
#define PAGE 4096u

static struct {
    void *lock;
    uint8_t *va;
    uint32_t phys, pages, used, peak, hint;
    uint32_t *bitmap;
    struct gbo *zombies;
    int ready;
    int selftest;           /* 1 OK; < 0 the step that failed */
    uint32_t selftest_us, w0, w1;
    uint32_t dumped_seq, reset_seq;
} g;

void gpu_lock(void) { lck_mtx_lock(g.lock); }

/* The kernel address of a GPU (physical) address in the pool, or NULL. */
void *gpu_pool_kva(uint32_t phys)
{
    if (!g.ready || phys < g.phys || phys - g.phys >= g.pages * PAGE)
        return NULL;
    return g.va + (phys - g.phys);
}
void gpu_unlock(void) { lck_mtx_unlock(g.lock); }
int gpu_ready(void) { return g.ready; }

uint64_t gpu_now_ns(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

int gpu_retired(uint32_t seq)
{
    return seq == 0 || (int32_t)(gpu_hw_retired() - seq) >= 0;
}

uint32_t gpu_last_submitted(void)
{
    return gpu_hw_submitted();
}

/* ---- the pool ---- */

static int pool_init(void)
{
    for (unsigned i = 0; i < sizeof POOL_MB_TRY / sizeof POOL_MB_TRY[0]; i++) {
        uint32_t bytes = POOL_MB_TRY[i] << 20, phys = 0;
        void *va = IOMallocContiguous(bytes, PAGE, &phys);
        if (!va)
            continue;
        g.pages = bytes / PAGE;
        g.bitmap = IOMalloc(g.pages / 8u);
        if (!g.bitmap) {
            IOFreeContiguous(va, bytes);
            return -1;
        }
        bzero(g.bitmap, g.pages / 8u);
        g.va = va;
        g.phys = phys;
        return 0;
    }
    return -1;
}

static int bit(uint32_t i) { return (g.bitmap[i >> 5] >> (i & 31u)) & 1u; }
static void set_bits(uint32_t first, uint32_t n, int v)
{
    for (uint32_t i = first; i < first + n; i++) {
        if (v)
            g.bitmap[i >> 5] |= 1u << (i & 31u);
        else
            g.bitmap[i >> 5] &= ~(1u << (i & 31u));
    }
}

/* First fit from the hint, then from the start. Lock held. */
static int pool_alloc(uint32_t n, uint32_t *first)
{
    for (int pass = 0; pass < 2; pass++) {
        uint32_t start = pass ? 0 : g.hint, end = pass ? g.hint : g.pages;
        uint32_t run = 0;
        for (uint32_t i = start; i < end; i++) {
            if (bit(i)) {
                run = 0;
                continue;
            }
            if (++run == n) {
                *first = i + 1u - n;
                set_bits(*first, n, 1);
                g.hint = *first + n < g.pages ? *first + n : 0;
                g.used += n;
                if (g.used > g.peak)
                    g.peak = g.used;
                return 0;
            }
        }
    }
    return -1;
}

static void bo_free_now(struct gbo *bo)
{
    if (bo->external) {
        IOFree(bo, sizeof(*bo));
        return;
    }
    uint32_t first = (bo->phys - g.phys) / PAGE, n = bo->size / PAGE;
    set_bits(first, n, 0);
    g.used -= n;
    IOFree(bo, sizeof(*bo));
}

/* Frees the zombies whose last submit has retired. Lock held. */
static void reap(void)
{
    struct gbo **pp = &g.zombies;
    while (*pp) {
        struct gbo *bo = *pp;
        if (gpu_retired(bo->fence)) {
            *pp = bo->next;
            bo_free_now(bo);
        } else {
            pp = &bo->next;
        }
    }
}

struct gbo *gpu_bo_new(uint32_t size, uint32_t flags)
{
    if (!g.ready || !size || size > (g.pages * PAGE))
        return 0;
    size = (size + PAGE - 1u) & ~(PAGE - 1u);
    struct gbo *bo = IOMalloc(sizeof(*bo));
    if (!bo)
        return 0;
    bzero(bo, sizeof(*bo));
    uint32_t first;
    gpu_lock();
    reap();
    int rc = pool_alloc(size / PAGE, &first);
    gpu_unlock();
    if (rc) {
        IOFree(bo, sizeof(*bo));
        return 0;
    }
    bo->phys = g.phys + first * PAGE;
    bo->size = size;
    bo->flags = flags;
    bo->va = g.va + first * PAGE;
    bzero(bo->va, size);
    flush_dcache((uint32_t)(uintptr_t)bo->va, size, 0);
    return bo;
}

struct gbo *gpu_bo_wrap(uint32_t phys, uint32_t size)
{
    struct gbo *bo = IOMalloc(sizeof(*bo));
    if (!bo)
        return 0;
    bzero(bo, sizeof(*bo));
    bo->phys = phys;
    bo->size = (size + PAGE - 1u) & ~(PAGE - 1u);
    bo->flags = MSM_BO_WC;
    bo->external = 1;
    return bo;
}

void gpu_bo_put(struct gbo *bo)
{
    if (!bo)
        return;
    gpu_lock();
    if (gpu_retired(bo->fence)) {
        bo_free_now(bo);
    } else {
        bo->next = g.zombies;
        g.zombies = bo;
    }
    gpu_unlock();
}

/* ---- submits and fences ---- */

uint32_t gpu_submit_locked(struct gbo *const *ib, const uint32_t *off, const uint32_t *bytes, unsigned n,
                           struct gbo *const *bos, unsigned nbos)
{
    enum { MAXIB = 64 };
    uint32_t iova[MAXIB], ndw[MAXIB];
    if (n > MAXIB)
        return 0;
    for (unsigned i = 0; i < n; i++) {
        iova[i] = ib[i]->phys + off[i];
        ndw[i] = bytes[i] / 4u;
    }
    /* Every buffer of the submit cleaned from the data cache to RAM (by the
     * pool's kernel alias; the caches are physically tagged), in case user
     * space's mappings are cached despite kIOMapWriteCombineCache: the first
     * GL submit of a process hung the GPU (G5b-G5d) as if the GPU read stale
     * commands or shaders. Timed, to see what it costs. */
    static uint32_t flushes;
    uint64_t f0 = gpu_now_ns();
    uint32_t fbytes = 0;
    for (unsigned i = 0; i < n; i++) {
        if (!ib[i]->va)
            continue;
        flush_dcache((uint32_t)(uintptr_t)ib[i]->va, ib[i]->size, 0);
        fbytes += ib[i]->size;
    }
    for (unsigned i = 0; i < nbos; i++) {
        if (!bos[i]->va)
            continue;           /* external (a flip buffer): the CPU never writes it cached */
        flush_dcache((uint32_t)(uintptr_t)bos[i]->va, bos[i]->size, 0);
        fbytes += bos[i]->size;
    }
    if (++flushes <= 3 || flushes % 1000 == 0)
        LOG("submit flush %u: %u buffers, %u KB in %u us", flushes, n + nbos, fbytes / 1024u,
            (uint32_t)((gpu_now_ns() - f0) / 1000u));
    reap();
    uint32_t seq = gpu_hw_submit(iova, ndw, n);
    if (!seq)
        return 0;
    for (unsigned i = 0; i < nbos; i++)
        bos[i]->fence = seq;
    for (unsigned i = 0; i < n; i++)
        ib[i]->fence = seq;
    return seq;
}

/*
 * Wait statistics, every 5 s with waits: how long waits took, how many
 * outlasted the 1 ms spin, the submits in the window, and the GPU's busy
 * cycles (RBBM PWR_1) over the window. While the GPU is the bottleneck it is
 * busy through the waits, so busy cycles / wait time ~ its clock.
 */
static uint32_t mb_us[5];               /* MB/s: read, write, copy (cached); WC write, WC read (mem_bench) */

static void bimc_sweep_log(void);

static void wait_stat(uint64_t d, int slow)
{
    static uint32_t waits, slept, sub_last;
    static uint64_t wait_ns, max_ns, t_last, busy_last;
    uint64_t now = gpu_now_ns();
    if (!t_last) {
        t_last = now;
        busy_last = gpu_hw_busy_cycles();
        sub_last = gpu_hw_submitted();
    }
    waits++;
    slept += (uint32_t)slow;
    wait_ns += d;
    if (d > max_ns)
        max_ns = d;
    if (now - t_last < 5000000000ull)
        return;
    uint64_t busy = gpu_hw_busy_cycles();
    uint32_t sub = gpu_hw_submitted();
    LOG("waits: %u in %u ms (%u submits): %u us on average, %u us longest, %u past the 1 ms spin, %u ms waiting; "
        "GPU busy %u k cycles",
        waits, (uint32_t)((now - t_last) / 1000000u), sub - sub_last, (uint32_t)(wait_ns / 1000u / waits),
        (uint32_t)(max_ns / 1000u), slept, (uint32_t)(wait_ns / 1000000u), (uint32_t)((busy - busy_last) / 1000u));
    static int mb_said;
    if (mb_said < 3)
        bimc_sweep_log();
    if (mb_said++ < 3)
        LOG("memory (CPU, MB/s): cached read %u, write %u, copy %u; GPU pool (write-combined) write %u, read %u",
            mb_us[0], mb_us[1], mb_us[2], mb_us[3], mb_us[4]);
    t_last = now;
    busy_last = busy;
    sub_last = sub;
    waits = slept = 0;
    wait_ns = max_ns = 0;
}

IOReturn gpu_wait(uint32_t seq, uint64_t deadline_ns)
{
    if (gpu_retired(seq))
        return kIOReturnSuccess;
    uint64_t start = gpu_now_ns();
    /* Spin 1 ms, then sleep in 1 ms steps. Run C16 spun up to 20 ms: waits
     * took as long as with sleeps (~27 ms: the GPU's own time), and the spin
     * only took a CPU from CoreAnimation and the apps. */
    for (int i = 0; i < 100; i++) {
        if (gpu_retired(seq)) {
            wait_stat(gpu_now_ns() - start, 0);
            return kIOReturnSuccess;
        }
        if (!(i & 15) && gpu_now_ns() >= deadline_ns)
            return kIOReturnTimeout;    /* a "busy?" poll (zero timeout): no spin */
        IODelay(10);
    }
    for (;;) {
        uint64_t now = gpu_now_ns();
        if (gpu_retired(seq)) {
            wait_stat(now - start, 1);
            return kIOReturnSuccess;
        }
        if (now >= deadline_ns)
            return kIOReturnTimeout;
        if (now - start > 2000000000ull && g.dumped_seq != seq) {
            g.dumped_seq = seq;
            gpu_hw_dump("fence not retired after 2 s");
        }
        /* A hang: reset the GPU (gpu_hw_recover retires every fence), 4 s
         * after the report, so surniamon (every 3 s) has saved it first. */
        if (now - start > 6000000000ull && g.reset_seq != seq) {
            g.reset_seq = seq;
            gpu_lock();
            if (!gpu_retired(seq))
                gpu_hw_recover();
            gpu_unlock();
            continue;
        }
        IOSleep(1);
    }
}

/* ---- the self-test ---- */

#define CP_MEM_WRITE 0x3du
#define ST_W0        0xC0FFEE42u
#define ST_W1        0x5EEDBEEFu

static void selftest(void)
{
    struct gbo *ibo = gpu_bo_new(PAGE, MSM_BO_WC), *dst = gpu_bo_new(PAGE, MSM_BO_WC);
    if (!ibo || !dst) {
        g.selftest = -1;
        goto out;
    }
    uint32_t *ib = (uint32_t *)ibo->va, n = 0;
    ib[n++] = 0xC0000000u | (1u << 16) | (CP_MEM_WRITE << 8);   /* PKT3(CP_MEM_WRITE, 2) */
    ib[n++] = dst->phys;
    ib[n++] = ST_W0;
    ib[n++] = 0xC0000000u | (1u << 16) | (CP_MEM_WRITE << 8);
    ib[n++] = dst->phys + 4u;
    ib[n++] = ST_W1;
    flush_dcache((uint32_t)(uintptr_t)ib, n * 4u, 0);
    __asm__ volatile("dsb sy" ::: "memory");

    uint32_t off = 0, bytes = n * 4u;
    struct gbo *bos[2] = { ibo, dst };
    uint64_t t0 = gpu_now_ns();
    gpu_lock();
    uint32_t seq = gpu_submit_locked(&ibo, &off, &bytes, 1, bos, 2);
    gpu_unlock();
    if (!seq) {
        g.selftest = -2;
        goto out;
    }
    if (gpu_wait(seq, t0 + 500000000ull) != kIOReturnSuccess) {
        g.selftest = -3;
        gpu_hw_dump("self-test fence");
        goto out;
    }
    g.selftest_us = (uint32_t)((gpu_now_ns() - t0) / 1000u);
    volatile uint32_t *w = (volatile uint32_t *)dst->va;
    flush_dcache((uint32_t)(uintptr_t)w, 32, 0);
    g.w0 = w[0];
    g.w1 = w[1];
    g.selftest = (g.w0 == ST_W0 && g.w1 == ST_W1) ? 1 : -4;
out:
    gpu_bo_put(ibo);
    gpu_bo_put(dst);
}

/*
 * The SMMU proof (smmu.c): buffer A's page is remapped to buffer B, then the
 * GPU writes to A's address. With translation working the word lands in B
 * and A stays zero; in bypass it lands in A (harmless either way). A hang
 * (the walk failing for the ring itself): translation off and a GPU reset.
 */
#define SMMU_W 0x600DCAFEu

static __attribute__((unused)) void smmu_selftest(void)
{
    if (gpu_smmu_prepare())
        return;
    struct gbo *ibo = gpu_bo_new(PAGE, MSM_BO_WC), *a = gpu_bo_new(PAGE, MSM_BO_WC),
               *b = gpu_bo_new(PAGE, MSM_BO_WC);
    if (!ibo || !a || !b || gpu_smmu_map(a->phys, &b->phys, 1)) {
        gpu_smmu_result(0, 0, 0);
        goto out;
    }
    uint32_t *ib = (uint32_t *)ibo->va, n = 0;
    ib[n++] = 0xC0000000u | (1u << 16) | (CP_MEM_WRITE << 8);
    ib[n++] = a->phys;
    ib[n++] = SMMU_W;
    flush_dcache((uint32_t)(uintptr_t)ib, n * 4u, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    gpu_smmu_enable();

    uint32_t off = 0, bytes = n * 4u;
    struct gbo *bos[3] = { ibo, a, b };
    uint64_t t0 = gpu_now_ns();
    gpu_lock();
    uint32_t seq = gpu_submit_locked(&ibo, &off, &bytes, 1, bos, 3);
    gpu_unlock();
    int done = seq && gpu_wait(seq, t0 + 500000000ull) == kIOReturnSuccess;
    volatile uint32_t *wa = (volatile uint32_t *)a->va, *wb = (volatile uint32_t *)b->va;
    flush_dcache((uint32_t)(uintptr_t)wa, 32, 0);
    flush_dcache((uint32_t)(uintptr_t)wb, 32, 0);
    int ok = done && wb[0] == SMMU_W && wa[0] == 0;
    if (!done)
        LOG("smmu: the test submit %u did not finish", seq);
    gpu_smmu_result(ok, wb[0], wa[0]);
    if (!done) {
        gpu_hw_dump("smmu test");
        gpu_hw_recover();
    } else if (ok) {
        gpu_smmu_unmap(a->phys, 1);
    }
out:
    gpu_bo_put(ibo);
    gpu_bo_put(a);
    gpu_bo_put(b);
}

/*
 * Memory bandwidth as the CPU sees it (run C24). Raising bimc_gpu (runs C17
 * and C24: the sweep kept a faster setting) made frames ~10x slower and the
 * display black, so that clock stays as the boot chain left it. The GPU's
 * reads and writes run at 200-250 MB/s; is the DDR itself that slow? Word
 * loops (not memcpy) over 4 MB of cached memory, and over 1 MB of the GPU
 * pool (write-combined to the CPU, as texture uploads write it).
 */
static uint32_t mbps(uint32_t bytes, uint64_t ns)
{
    return ns ? (uint32_t)((uint64_t)bytes * 1000u / ns) : 0;   /* bytes/ns * 1000 = MB/s */
}

static uint32_t sum_words(const volatile uint32_t *p, uint32_t n)
{
    uint32_t s = 0;
    for (uint32_t i = 0; i < n; i += 8)
        s += p[i] + p[i + 1] + p[i + 2] + p[i + 3] + p[i + 4] + p[i + 5] + p[i + 6] + p[i + 7];
    return s;
}

static void set_words(volatile uint32_t *p, uint32_t n, uint32_t v)
{
    for (uint32_t i = 0; i < n; i += 8) {
        p[i] = v; p[i + 1] = v; p[i + 2] = v; p[i + 3] = v;
        p[i + 4] = v; p[i + 5] = v; p[i + 6] = v; p[i + 7] = v;
    }
}

static void copy_words(volatile uint32_t *d, const volatile uint32_t *s, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 8) {
        d[i] = s[i]; d[i + 1] = s[i + 1]; d[i + 2] = s[i + 2]; d[i + 3] = s[i + 3];
        d[i + 4] = s[i + 4]; d[i + 5] = s[i + 5]; d[i + 6] = s[i + 6]; d[i + 7] = s[i + 7];
    }
}

static volatile uint32_t mb_sink;

static void mem_bench(void)
{
    enum { BIG = 4u << 20, WCB = 1u << 20 };
    volatile uint32_t *c = IOMalloc(BIG);
    if (c) {
        set_words(c, BIG / 4u, 1);
        uint64_t t0 = gpu_now_ns();
        for (int r = 0; r < 4; r++)
            mb_sink += sum_words(c, BIG / 4u);
        uint64_t t1 = gpu_now_ns();
        for (int r = 0; r < 4; r++)
            set_words(c, BIG / 4u, (uint32_t)r);
        uint64_t t2 = gpu_now_ns();
        for (int r = 0; r < 4; r++)
            copy_words(c + BIG / 8u, c, BIG / 8u);
        uint64_t t3 = gpu_now_ns();
        mb_us[0] = mbps(4u * BIG, t1 - t0);
        mb_us[1] = mbps(4u * BIG, t2 - t1);
        mb_us[2] = mbps(4u * (BIG / 2u), t3 - t2);   /* bytes copied */
        IOFree((void *)c, BIG);
    }
    struct gbo *w = gpu_bo_new(WCB, MSM_BO_WC);
    if (w) {
        volatile uint32_t *p = (volatile uint32_t *)w->va;
        uint64_t t0 = gpu_now_ns();
        for (int r = 0; r < 4; r++)
            set_words(p, WCB / 4u, (uint32_t)r);
        uint64_t t1 = gpu_now_ns();
        mb_sink += sum_words(p, WCB / 16u);     /* 256 KB: uncached reads are slow */
        uint64_t t2 = gpu_now_ns();
        mb_us[3] = mbps(4u * WCB, t1 - t0);
        mb_us[4] = mbps(WCB / 4u, t2 - t1);
        gpu_bo_put(w);
    }
    LOG("memory (CPU, MB/s): cached read %u, write %u, copy %u; GPU pool (write-combined) write %u, read %u",
        mb_us[0], mb_us[1], mb_us[2], mb_us[3], mb_us[4]);
}

/*
 * BIMC level sweep (run C26). With bimc_gpu forced to 400 MHz (PORT400,
 * SMMU off) GPU reads got ~20x faster, but every frame stalled ~170 ms and
 * small writes never landed (self-test timed out): the RPM owns that clock
 * and sets the port up along with it (mainline: CLK_GET_RATE_NOCACHE), when
 * it moves the BIMC. Our 533 MHz vote never moved the BIMC off its boot
 * level (800 MHz measured, cfg 101 before and after), so the RPM never
 * touched bimc_gpu (19.2 MHz). Here the RPM is asked for other BIMC levels,
 * as Android's bus driver does: at each, the clocks are measured, a small
 * GPU write is timed, and the CP reads 1 MB. Kept: the level with the
 * fastest read whose write took under 3 ms; else back to 533333 kHz.
 */
#define SWEEP_BYTES (1u << 20)
#define CP_NOP 0x10u
#define NLEVELS 5
static const uint32_t bimc_khz[NLEVELS] = { 533333u, 800000u, 1066000u, 400000u, 266667u };
static uint32_t lv_clk[NLEVELS][4], lv_wr[NLEVELS], lv_rd[NLEVELS], lv_rc[NLEVELS];
static int lv_n = -1, lv_kept = -1;

static uint32_t timed_submit(struct gbo *ibo, uint32_t bytes, struct gbo *dst, uint64_t limit_ns)
{
    uint32_t off = 0;
    struct gbo *bos[2] = { ibo, dst };
    uint64_t t0 = gpu_now_ns();
    gpu_lock();
    uint32_t seq = gpu_submit_locked(&ibo, &off, &bytes, 1, bos, dst ? 2 : 1);
    gpu_unlock();
    if (!seq || gpu_wait(seq, t0 + limit_ns) != kIOReturnSuccess)
        return 0;
    uint32_t us = (uint32_t)((gpu_now_ns() - t0) / 1000u);
    return us ? us : 1;
}

static void bimc_sweep(void)
{
    struct gbo *rd = gpu_bo_new(SWEEP_BYTES, MSM_BO_WC), *wib = gpu_bo_new(PAGE, MSM_BO_WC),
               *dst = gpu_bo_new(PAGE, MSM_BO_WC);
    if (!rd || !wib || !dst) {
        LOG("bimc sweep: no buffers");
        goto out;
    }
    uint32_t *ib = (uint32_t *)rd->va;
    for (uint32_t i = 0; i < SWEEP_BYTES / 4u; i += 0x4000u) {
        ib[i] = 0xC0000000u | (0x3ffeu << 16) | (CP_NOP << 8);    /* PKT3(CP_NOP, 0x3fff): 64 KB */
        for (uint32_t k = 1; k < 0x4000u; k++)
            ib[i + k] = 0;
    }
    flush_dcache((uint32_t)(uintptr_t)ib, SWEEP_BYTES, 0);
    uint32_t *w = (uint32_t *)wib->va;
    w[0] = 0xC0000000u | (1u << 16) | (CP_MEM_WRITE << 8);
    w[1] = dst->phys;
    w[2] = 0;
    flush_dcache((uint32_t)(uintptr_t)w, 16, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    int best = 0;
    for (int i = 0; i < NLEVELS; i++) {
        lv_rc[i] = (uint32_t)gpu_bimc_vote(bimc_khz[i]);
        IOSleep(5);
        gpu_bus_clocks(lv_clk[i]);
        w[2] = 0x5ee00000u + (uint32_t)i;
        flush_dcache((uint32_t)(uintptr_t)w, 16, 0);
        __asm__ volatile("dsb sy" ::: "memory");
        lv_wr[i] = timed_submit(wib, 12, dst, 200000000ull);
        uint32_t r1 = lv_wr[i] ? timed_submit(rd, SWEEP_BYTES, NULL, 400000000ull) : 0;
        uint32_t r2 = r1 ? timed_submit(rd, SWEEP_BYTES, NULL, 400000000ull) : 0;
        lv_rd[i] = r1 && r2 ? (r1 < r2 ? r1 : r2) : 0;
        lv_n = i + 1;
        LOG("bimc sweep %u kHz (%s): bimc %u bimc_gpu %u bimc_gfx %u gfx_tbu %u kHz; write %u us, 1 MB read %u us",
            bimc_khz[i], lv_rc[i] ? "REFUSED" : "ok", lv_clk[i][0], lv_clk[i][1], lv_clk[i][2], lv_clk[i][3], lv_wr[i],
            lv_rd[i]);
        if (!lv_wr[i] || !lv_rd[i]) {
            LOG("bimc sweep: the GPU did not finish at %u kHz: back to %u, recovering", bimc_khz[i], bimc_khz[0]);
            gpu_bimc_vote(bimc_khz[0]);
            gpu_hw_recover();
            lv_kept = 0;
            goto out;
        }
        if (!lv_rc[i] && lv_wr[i] < 3000u && lv_rd[i] < lv_rd[best])
            best = i;
    }
    gpu_bimc_vote(bimc_khz[best]);
    lv_kept = best;
    LOG("bimc sweep: keeping %u kHz (1 MB read %u us; %u us at %u kHz)", bimc_khz[best], lv_rd[best], lv_rd[0],
        bimc_khz[0]);
out:
    if (rd)
        gpu_bo_put(rd);
    if (wib)
        gpu_bo_put(wib);
    if (dst)
        gpu_bo_put(dst);
}

static void bimc_sweep_log(void)
{
    for (int i = 0; i < lv_n; i++)
        LOG("bimc sweep %u kHz%s: bimc %u bimc_gpu %u gfx_tbu %u kHz; write %u us, 1 MB read %u us%s", bimc_khz[i],
            lv_rc[i] ? " REFUSED" : "", lv_clk[i][0], lv_clk[i][1], lv_clk[i][3], lv_wr[i], lv_rd[i],
            i == lv_kept ? " (kept)" : "");
}

void gpu_report(void)
{
    gpu_hw_report();
    gpu_smmu_report();
    LOG("pool %u MB at %08x, %u of %u pages used (peak %u); self-test %d (%u us; %08x %08x)",
        g.pages * PAGE >> 20, g.phys, g.used, g.pages, g.peak, g.selftest, g.selftest_us, g.w0, g.w1);
}

/* ---- IOService ---- */

struct gsvc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOSERVICE - sizeof(vfn *)];
};

static int gsvc_start(struct gsvc *s, void *provider)
{
    if (!IOService_start(s, provider))
        return 0;
    g.lock = IOLockAlloc();
    int hw = g.lock ? gpu_hw_start() : -10;
    int pool = hw ? -1 : pool_init();
    if (hw || pool) {
        LOG("not started: hardware %d, pool %d", hw, pool);
        gpu_hw_report();
        IOService_stop(s, provider);
        return 0;
    }
    g.ready = 1;
    selftest();
#ifndef GPU_NO_SMMU         /* `make NO_SMMU=1`: the safe image, out/surnia-sd-safe.img */
    if (g.selftest == 1)
        smmu_selftest();
#else
    LOG("smmu: not tried (built with NO_SMMU)");
#endif
    mem_bench();
    if (g.selftest == 1)
        bimc_sweep();
    gpu_report();
    IOService_registerService(s, 0);
    return 1;
}

static IOReturn gsvc_newUserClient(struct gsvc *s, task_t task, void *security, uint32_t type, void **handler)
{
    void *u = gpuuc_alloc();
    if (!u)
        return kIOReturnNoMemory;
    if (!VCALL(u, VT_INITWITHTASK3, int (*)(void *, task_t, void *, uint32_t))(u, task, security, type) ||
        !IOService_attach(u, s)) {
        os_release(u);
        return kIOReturnError;
    }
    if (!VCALL(u, VT_START, int (*)(void *, void *))(u, s)) {
        IOService_detach(u, s);
        os_release(u);
        return kIOReturnError;
    }
    *handler = u;
    return kIOReturnSuccess;
}

static struct { vfn *vptr; uint32_t fields[5]; } gsvc_meta;
static vfn gsvc_meta_vt[VT_META_SLOTS];
static vfn gsvc_vt[VT_IOSERVICE_SLOTS];   /* this kext's slot has room (audio.c does the same) */

static const void *gsvc_getMetaClass(const void *self) { return &gsvc_meta; }

static struct gsvc *gsvc_d1(struct gsvc *s)
{
    IOService_dtor(s);
    return s;
}

static void gsvc_d0(struct gsvc *s)
{
    IOService_dtor(s);
    OSObject_delete(s, sizeof(*s));
}

static void *gsvc_alloc(const void *meta)
{
    struct gsvc *s = OSObject_new(sizeof(*s));
    if (!s)
        return 0;
    bzero(s, sizeof(*s));
    IOService_ctor(s, &gsvc_meta);
    s->vptr = gsvc_vt;
    OSMetaClass_instanceConstructed(&gsvc_meta);
    return s;
}

void gpu_meta_init(void)
{
    vfn *base = VT_SLOTS(IOService_vtable);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        gsvc_vt[i] = base[i];
    gsvc_vt[VT_D1] = (vfn)gsvc_d1;
    gsvc_vt[VT_D0] = (vfn)gsvc_d0;
    gsvc_vt[VT_GETMETACLASS] = (vfn)gsvc_getMetaClass;
    gsvc_vt[VT_START] = (vfn)gsvc_start;
    gsvc_vt[VT_NEWUSERCLIENT4] = (vfn)gsvc_newUserClient;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        gsvc_meta_vt[i] = mvt[i];
    gsvc_meta_vt[VT_META_ALLOC] = (vfn)gsvc_alloc;
    OSMetaClass_ctor(&gsvc_meta, MSMGPU_CLASS, IOService_gMetaClass, sizeof(struct gsvc));
    gsvc_meta.vptr = gsvc_meta_vt;
    gpuuc_meta_init();
}

void gpu_meta_fini(void)
{
    gpuuc_meta_fini();
    OSMetaClass_dtor(&gsvc_meta);
}
