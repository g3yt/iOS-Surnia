/*
 * MSMGPU: the Adreno 306 as an IOService (GPU plan step 2). Matched on
 * IOResources (tools/kextinject.py, the audio kext's personalities); its
 * user client (gpuuc.c) speaks Linux's msm DRM ABI (msmdrm.h).
 *
 * Memory: the GPU SMMU is in bypass (G0b), so the GPU sees physical
 * addresses and every buffer must be physically contiguous. The pool is RAM
 * iOS does not have (pool_unused below); failing that, one large contiguous
 * piece of iOS's, taken at start while it is unfragmented (POOL_MB_TRY, the
 * first that succeeds). Page runs are handed out from it
 * (first fit over a bitmap). New buffers are zeroed through the pool's
 * cached kernel mapping and cleaned to RAM; user space maps them
 * write-combined (msmdrm.h), so CPU and GPU agree without cache maintenance.
 *
 * Lifetimes: each buffer remembers the last submit that used it; closing a
 * busy buffer parks it on a zombie list, freed once that submit retires
 * (reaped on every allocation and submit).
 *
 * Fences are polled (no GPU interrupt yet): a short spin, then 1 ms sleeps.
 * When no fence retires for 2 s the CP state is logged (gpu_hang_check); at 6 s
 * the GPU is reset (gpu_hw_recover): the hung work is lost, what follows runs.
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

/*
 * iOS runs in the 510 MB from 0xa0000000 up (270 from 0xaf100000 before 2026-12-23);
 * 0x8c300000-0xa0000000 is free in the phone's device tree and nobody's. The pool lives there: a game's textures alone want more
 * than the 64 MB that could be taken from iOS (2026-12-22). When iOS has
 * the large window (a root in RAM, mem_size 827 MB) that range is its own.
 * The kernel would map it as device memory, 14 to 40 times slower; the hook
 * patches/hooks/poolmap.s makes it write-combined, in here and in programs.
 */
#define UNUSED_PHYS 0x90000000u
static const uint32_t UNUSED_MB_TRY[] = { 256, 192, 128, 96 };

/* Fallback, RAM taken from iOS for good: 64 MB holds a few full-screen render
 * targets (640x1136x4 = 2.8 MB each), textures and command buffers. */
static const uint32_t POOL_MB_TRY[] = { 64, 48, 32, 16 };
#define PAGE 4096u

static struct {
    void *lock;
    uint8_t *va;
    uint32_t phys, pages, used, peak;
    uint32_t *bitmap;
    struct gbo *zombies;
    int ready;
    int wc;                 /* never in the data cache, in here or in programs (poolmap.s) */
    int selftest;           /* 1 OK; < 0 the step that failed */
    uint32_t selftest_us, w0, w1;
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

static int pool_set(void *va, uint32_t phys, uint32_t bytes)
{
    g.bitmap = IOMalloc(bytes / PAGE / 8u);
    if (!g.bitmap)
        return -1;
    bzero(g.bitmap, bytes / PAGE / 8u);
    g.pages = bytes / PAGE;
    if (phys < MIC_RING_PHYS && phys + bytes > MIC_RING_PHYS)
        g.pages = (MIC_RING_PHYS - phys) / PAGE;        /* the rest is the two sound rings */
    g.va = va;
    g.phys = phys;
    return 0;
}

/* Every megabyte keeps its own mark, in RAM and not only in the cache. */
static int unused_ok(uint8_t *va, uint32_t bytes)
{
    uint32_t bad = 0;
    for (uint32_t o = 0; o < bytes; o += 1u << 20) {
        *(volatile uint32_t *)(va + o) = ~o;
        flush_dcache((uint32_t)(uintptr_t)(va + o), 64, 0);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t o = 0; o < bytes; o += 1u << 20)
        bad += *(volatile uint32_t *)(va + o) != ~o;
    if (bad)
        LOG("pool: %u of %u MB of the unused RAM do not hold data", bad, bytes >> 20);
    return !bad;
}

static int pool_unused(void)
{
    if (mem_size > IOS_HIGH_MAX) {
        LOG("pool: iOS has %u MB, the RAM below is its own", mem_size >> 20);
        return -1;
    }
    for (unsigned i = 0; i < sizeof UNUSED_MB_TRY / sizeof UNUSED_MB_TRY[0]; i++) {
        uint32_t bytes = UNUSED_MB_TRY[i] << 20;
        void *md = IOMemoryDescriptor_withPhysicalAddress(UNUSED_PHYS, bytes, kIODirectionInOut);
        void *map = md ? IOMemoryDescriptor_map(md, kIOMapWriteCombineCache) : 0;
        if (map) {              /* kept for good */
            uint8_t *va = (uint8_t *)(uintptr_t)IOMemoryMap_getVirtualAddress(map);
            if (va && unused_ok(va, bytes) && !pool_set(va, UNUSED_PHYS, bytes)) {
                g.wc = 1;
                return 0;
            }
            os_release(map);
        }
        if (md)
            os_release(md);
        LOG("pool: no %u MB in the unused RAM", UNUSED_MB_TRY[i]);
    }
    return -1;
}

static int pool_init(void)
{
    if (!pool_unused())
        return 0;
    for (unsigned i = 0; i < sizeof POOL_MB_TRY / sizeof POOL_MB_TRY[0]; i++) {
        uint32_t bytes = POOL_MB_TRY[i] << 20, phys = 0;
        void *va = IOMallocContiguous(bytes, PAGE, &phys);
        if (!va)
            continue;
        if (!pool_set(va, phys, bytes))
            return 0;
        IOFreeContiguous(va, bytes);
        return -1;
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

/* First fit: buffers of 256 KB and up from the bottom, smaller ones from the
 * top, so that small ones don't cut up the room for big ones (2026-12-22: 1 MB
 * refused with 6800 of 16384 pages free). Lock held. */
#define BIG_PAGES 64u
static int pool_alloc(uint32_t n, uint32_t *first)
{
    int up = n >= BIG_PAGES;
    uint32_t run = 0;
    for (uint32_t k = 0; k < g.pages; k++) {
        uint32_t i = up ? k : g.pages - 1u - k;
        if (bit(i)) {
            run = 0;
            continue;
        }
        if (++run < n)
            continue;
        *first = up ? i + 1u - n : i;
        set_bits(*first, n, 1);
        g.used += n;
        if (g.used > g.peak)
            g.peak = g.used;
        return 0;
    }
    return -1;
}

static void bo_free_now(struct gbo *bo)
{
    if (bo->external) {
        if (bo->import)
            gpu_import_put(bo->import);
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
        /* Full: buffers already given back come free when the GPU is done
         * with what it has. Wait for that once. */
        static uint32_t said;
        gpu_wait(gpu_last_submitted(), gpu_now_ns() + 1000000000ull);
        gpu_lock();
        reap();
        rc = pool_alloc(size / PAGE, &first);
        gpu_unlock();
        if (said++ < 8)
            LOG("pool: no room for %u KB (%u of %u pages used): %s", size / 1024u, g.used, g.pages,
                rc ? "refused" : "found some after waiting for the GPU");
    }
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
     * commands or shaders. Timed, to see what it costs: 12.7 ms a frame for
     * Geometry Dash's 72 MB of textures. The pool in unused RAM is never in
     * the cache: there the barrier alone drains what was written. */
    if (g.wc) {
        __asm__ volatile("dsb sy" ::: "memory");
        goto clean;
    }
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
clean:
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

static void port_log(void);
static uint32_t port_boot_cfg;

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
    /* No clock change here. A watchdog put bimc_gpu back to 19.2 MHz when waits
     * averaged over 80 ms; the speed test (2026-12-22) only had a long queue,
     * and everything after it ran at a tenth of the memory speed. 200 MHz is
     * proven (lab run L3, and what Android uses). */
    static int mb_said;
    if (mb_said < 3)
        port_log();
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
        IOSleep(1);
    }
}

/*
 * Every 2 s, from the recorder (gpu.c): a hang is unfinished work with no
 * fence retiring at all. Report it, and 4 s later (surniamon saves the report
 * every 3 s) reset the GPU, which retires every fence. Not in gpu_wait: most
 * waits give up after 1 s, so a hang on 2026-12-22 was never reset.
 */
void gpu_hang_check(void)
{
    static uint32_t seen, beats;
    if (!g.ready)
        return;
    uint32_t done = gpu_hw_retired();
    if (done != seen || gpu_retired(gpu_hw_submitted())) {
        seen = done;
        beats = 0;
        return;
    }
    beats++;
    if (beats == 1)
        gpu_hw_dump("no fence retired for 2 s");
    if (beats < 3)
        return;
    beats = 0;
    gpu_lock();
    if (gpu_hw_retired() == done && !gpu_retired(gpu_hw_submitted()))
        gpu_hw_recover();
    gpu_unlock();
}

/* More than half the pool in use: a program is far ahead of the GPU. */
int gpu_pool_tight(void)
{
    return g.used > g.pages / 2u;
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

static uint32_t port_khz[4];     /* bimc, bimc_gpu, bimc_gfx, gfx_tbu, after port_up */

/*
 * The GPU's port into BIMC at 200 MHz (GPLL0 / 4, CFG 0x107), as stock
 * Android runs it (0x107 or 0x207, 200 or 266.5 MHz); the boot loader leaves
 * it at XO, 19.2 MHz. Lab run L3 (gpulab.c), a real frame replayed: 11.5 ms
 * at XO, 3.5 at 100 MHz, 2.9 at 200 (every time), and a GPU hang at 400
 * (0x103). The black displays of C17-C31 came from builds that visited 400:
 * NEVER set 0x103. The GPU is idle here.
 */
#define PORT_CFG_200 0x107u
static void port_up(void)
{
    port_boot_cfg = gpu_port_cfg(PORT_CFG_200);
    IODelay(100);
    gpu_bus_clocks(port_khz);
    LOG("GPU memory port: cfg %03x -> %03x, measured %u kHz", port_boot_cfg, PORT_CFG_200, port_khz[1]);
}

static void port_log(void)
{
    LOG("clocks: bimc %u bimc_gpu %u bimc_gfx %u gfx_tbu %u kHz", port_khz[0], port_khz[1], port_khz[2], port_khz[3]);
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
    gpu_import_init();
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
    if (g.selftest == 1) {
        port_up();
    }
    gpu_report();
#ifndef GPU_LAB
    gpu_recorder_start();
#endif
#ifdef GPU_LAB
    gpu_lab_start();
#endif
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
