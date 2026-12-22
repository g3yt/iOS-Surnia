/*
 * GPU lab (`make LAB=1`, #included at the end of gpu.c): experiments on real
 * frames with no card swap. The first slow submits from user space are
 * replayed, as they are, under each setting in lab_cfg[]: timed, with the
 * GPU's busy bits and the CP's position sampled. Results go into Android's
 * ramoops console buffer (0xaf020000, RAM iOS never uses: xnu.h), then the
 * phone warm-resets to fastboot (the shim left PS_HOLD on warm reset).
 * out/android-debug.img then shows them as /sys/fs/pstore/console-ramoops.
 * Every setting is put back after its turn.
 */

static struct {
    int runs, busy, small;
} lab;

static uint64_t lab_ns(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

#define LAB(fmt, ...) do { \
        char lb_[256]; \
        snprintf(lb_, sizeof lb_, "LAB " fmt "\n", ##__VA_ARGS__); \
        gpu_ramlog(lb_); \
    } while (0)

static void lab_reboot(const char *why)
{
    LAB("reboot: %s at %u ms", why, (uint32_t)(lab_ns() / 1000000u));
    volatile uint32_t *imem = (volatile uint32_t *)ml_io_map(0x08600000u, 0x1000);
    volatile uint32_t *hold = (volatile uint32_t *)ml_io_map(0x004ab000u, 0x1000);
    if (!imem || !hold)
        return;
    imem[0x65c / 4] = 0x77665500u;     /* LK: fastboot */
    __asm__ volatile("dsb sy" ::: "memory");
    hold[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void lab_deadline(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    while (lab_ns() < 210000000000ull)
        IOSleep(1000);
    lab_reboot("deadline");
    for (;;)
        IOSleep(1000);
}

void gpu_lab_start(void)
{
    void *th = 0;
    LAB("start at %u ms; bimc_ddr %x bimc_gpu %x", (uint32_t)(lab_ns() / 1000000u), R(BIMC_DDR_RCGR + 4),
        R(BIMC_GPU_RCGR + 4));
    if (kernel_thread_start(lab_deadline, 0, &th))
        LAB("no deadline thread");
}

struct lab_cfg {
    const char *name;
    uint32_t port;     /* bimc_gpu CFG */
    uint32_t gfx;      /* gfx3d CFG, 0 = as is */
    uint32_t clkctl;   /* RBBM_CLOCK_CTL */
    uint8_t android_qos, ungate;
};
static const struct lab_cfg lab_cfg[] = {
    { "base", 0, 0, 0xaaaaaaaau, 0, 0 },
    { "port100", 0x10f, 0, 0xaaaaaaaau, 0, 0 },
    { "port200", 0x107, 0, 0xaaaaaaaau, 0, 0 },
    { "port200+androidqos", 0x107, 0, 0xaaaaaaaau, 1, 0 },
    { "port200+ungated", 0x107, 0, 0xaaaaaaaau, 0, 1 },
    { "port200+rbbmclk0", 0x107, 0, 0, 0, 0 },
    { "port200+androidclk", 0x107, 0, 0xaaa8aaaau, 1, 0 },
    /* { "port400", 0x103 }: hung the GPU in run L3; never again. */
    { "base again", 0, 0, 0xaaaaaaaau, 0, 0 },
};

static void lab_gfx(uint32_t cfg)
{
    R(GFX3D_CFG) = (R(GFX3D_CFG) & ~0x71Fu) | cfg;
    R(GFX3D_CMD) |= 1u;
    for (int i = 0; i < 500 && (R(GFX3D_CMD) & 1u); i++)
        IODelay(1);
}

/* One submit, timed with interrupts off (run L1: times in steps of ~5 ms,
 * other threads' turns on the CPU), us; 0 = not done in 1.5 s. at[0]: the CP
 * passed the frame's commands (scratch register); at[1]: the fence is in RAM
 * (uncached read); the result: the driver's own cached fence read sees it. */
struct lab_smp { uint32_t n, bit[32], pos[24][3], npos; };
static volatile uint32_t *lab_ufence;
int ml_set_interrupts_enabled(int on);

static uint32_t lab_run(const uint32_t *iova, const uint32_t *ndw, unsigned n, struct lab_smp *s, uint32_t at[2])
{
    if (!lab_ufence)
        lab_ufence = (volatile uint32_t *)ml_io_map(h.fence_phys, 0x1000);
    at[0] = at[1] = 0;
    int was = ml_set_interrupts_enabled(0);
    uint64_t t0 = lab_ns();
    uint32_t seq = gpu_hw_submit(iova, ndw, n), us = 0;
    while (seq) {
        uint32_t now = (uint32_t)((lab_ns() - t0) / 1000u) + 1u;
        if (now > 1500000u)
            break;
        if (!at[0] && h.gpu[CP_SCRATCH_REG2] == seq)
            at[0] = now;
        if (!at[1] && lab_ufence && lab_ufence[0] == seq)
            at[1] = now;
        if ((int32_t)(gpu_hw_retired() - seq) >= 0) {
            us = now;
            break;
        }
        if (s) {
            uint32_t st = h.gpu[RBBM_STATUS], b = h.gpu[CP_IB1_BASE], z = h.gpu[CP_IB1_BUFSZ], k;
            s->n++;
            for (k = 0; k < 32; k++)
                s->bit[k] += (st >> k) & 1u;
            for (k = 0; k < s->npos && (s->pos[k][0] != b || s->pos[k][1] != z); k++)
                ;
            if (k == s->npos && k < 24) {
                s->pos[k][0] = b;
                s->pos[k][1] = z;
                s->pos[k][2] = 0;
                s->npos++;
            }
            if (k < 24)
                s->pos[k][2]++;
        }
        IODelay(2);
    }
    ml_set_interrupts_enabled(was);
    return us;
}

static struct lab_smp lab_s;
static const uint32_t none[2];     /* gpu_hw_submit's history reads [0] and [n - 1] */

static void lab_replay(const uint32_t *iova, const uint32_t *ndw, unsigned n)
{
    volatile uint32_t *m = (volatile uint32_t *)bimc_m[GFX_QPORT];
    if (!m)
        return;
    static const uint16_t qr[] = { M_BKE_EN, M_PRIOLVL_OVERRIDE, M_RD_CMD_OVERRIDE, M_WR_CMD_OVERRIDE,
                                   M_BKE_GP, M_BKE_GC, M_BKE_THM, M_BKE_THL, M_CLK_CTRL };
    static const uint32_t qa[] = { 1, 0, 0, 0, 0x60, 0x1770, 0xf448, 0xe890, 3 };
    uint32_t port0 = R(BIMC_GPU_RCGR + 4) & 0x71Fu, gfx0 = R(GFX3D_CFG) & 0x71Fu, q0[9];
    for (int i = 0; i < 9; i++)
        q0[i] = m[qr[i] / 4];
    for (unsigned c = 0; c < sizeof lab_cfg / sizeof lab_cfg[0]; c++) {
        const struct lab_cfg *k = &lab_cfg[c];
        if (k->android_qos)
            for (int i = 8; i >= 0; i--)
                m[qr[i] / 4] = qa[i];
        if (k->ungate)
            m[M_CLK_CTRL / 4] = 0;
        h.gpu[RBBM_CLOCK_CTL] = k->clkctl;
        if (k->gfx)
            lab_gfx(k->gfx);
        gpu_port_cfg(k->port);
        IODelay(100);
        uint32_t t[4], e[3], clk[3], ta[4][2], ea[3][2];
        gpu_port_clocks(clk);
        for (int i = 0; i < 3; i++)
            e[i] = lab_run(&none[1], &none[1], 0, 0, ea[i]);
        bzero(&lab_s, sizeof lab_s);
        for (int i = 0; i < 4; i++)
            t[i] = lab_run(iova, ndw, n, i == 3 ? &lab_s : 0, ta[i]);
        LAB("cfg %s: port %u kHz; us as cp/ram/seen: empty %u/%u/%u %u/%u/%u %u/%u/%u", k->name, clk[0], ea[0][0],
            ea[0][1], e[0], ea[1][0], ea[1][1], e[1], ea[2][0], ea[2][1], e[2]);
        LAB("  frame %u/%u/%u %u/%u/%u %u/%u/%u sampled %u/%u/%u, %u samples", ta[0][0], ta[0][1], t[0], ta[1][0],
            ta[1][1], t[1], ta[2][0], ta[2][1], t[2], ta[3][0], ta[3][1], t[3], lab_s.n);
        for (uint32_t b = 0; b < 32 && lab_s.n; b += 8)
            LAB("  busy%% bit %u: %u %u %u %u %u %u %u %u", b, lab_s.bit[b] * 100 / lab_s.n,
                lab_s.bit[b + 1] * 100 / lab_s.n, lab_s.bit[b + 2] * 100 / lab_s.n, lab_s.bit[b + 3] * 100 / lab_s.n,
                lab_s.bit[b + 4] * 100 / lab_s.n, lab_s.bit[b + 5] * 100 / lab_s.n, lab_s.bit[b + 6] * 100 / lab_s.n,
                lab_s.bit[b + 7] * 100 / lab_s.n);
        for (uint32_t i = 0; i < lab_s.npos; i++)
            if (lab_s.pos[i][2] * 20u > lab_s.n)
                LAB("  cp at ib %08x, %u dw left: %u%%", lab_s.pos[i][0], lab_s.pos[i][1],
                    lab_s.pos[i][2] * 100u / lab_s.n);
        gpu_port_cfg(port0);
        if (k->gfx)
            lab_gfx(gfx0);
        h.gpu[RBBM_CLOCK_CTL] = 0xaaaaaaaau;
        for (int i = 8; i >= 0; i--)
            m[qr[i] / 4] = q0[i];
        if (!t[0] || !t[1] || !t[2] || !t[3]) {
            LAB("a submit did not finish: stopping here");
            gpu_hw_dump("lab");
            lab_reboot("GPU stuck");
        }
    }
}

static void lab_dump(const char *what, uint32_t phys, uint32_t words)
{
    volatile uint32_t *v = (volatile uint32_t *)ml_io_map(phys, (words * 4u + 0xfffu) & ~0xfffu);
    LAB("## %s", what);
    for (uint32_t i = 0; v && i < words; i++) {
        uint32_t w = v[i];
        if (w)
            LAB("%08x: %08x", phys + 4u * i, w);
    }
}

/* gpu_hw_submit's tail, with gpusvc's lock held: the submitted buffers stay
 * alive until this returns. */
static void lab_on_submit(const uint32_t *iova, const uint32_t *ndw, unsigned n, uint32_t seq)
{
    static const uint32_t min_us[2] = { 8000, 60000 };   /* a one-pass frame, then a heavy one */
    if (lab.busy || lab.runs >= 2 || lab_ns() < 60000000000ull)
        return;
    lab.busy = 1;
    uint64_t t0 = lab_ns();
    while ((int32_t)(gpu_hw_retired() - seq) < 0 && lab_ns() - t0 < 2000000000ull)
        IODelay(20);
    uint32_t us = (uint32_t)((lab_ns() - t0) / 1000u), at[2];
    uint32_t dw = 0;
    for (unsigned i = 0; i < n; i++)
        dw += ndw[i];
    static uint32_t seen, slow;
    seen++;
    if (dw < 40 || us < 6000) {
        lab.busy = 0;
        return;
    }
    slow++;
    uint32_t r[2];
    for (int i = 0; i < 2; i++)
        r[i] = lab_run(iova, ndw, n, 0, at);
    if (slow <= 100)
        LAB("slow submit %u of %u at %u ms: %u dw, %u us; replays %u %u us (cp %u ram %u)", slow, seen,
            (uint32_t)(t0 / 1000000u), dw, us, r[0], r[1], at[0], at[1]);
    if (us >= min_us[lab.runs] || (lab.runs == 1 && ++lab.small > 25)) {
        lab.runs++;
        LAB("capture %d at %u ms: %u us, %u IBs, first %08x/%u", lab.runs, (uint32_t)(t0 / 1000000u), us, n, iova[0],
            ndw[0]);
        for (unsigned b = 0; b < n && b < 4; b++) {
            const uint32_t *w = gpu_pool_kva(iova[b]);
            for (uint32_t i = 0; w && i + 8 <= ndw[b] && i < 640; i += 8)
                LAB("ib%u+%03x: %08x %08x %08x %08x %08x %08x %08x %08x", b, i, w[i], w[i + 1], w[i + 2], w[i + 3],
                    w[i + 4], w[i + 5], w[i + 6], w[i + 7]);
        }
        lab_replay(iova, ndw, n);
        if (lab.runs == 2) {
            LAB("replays done; register dumps");
            lab_dump("gccsmmu", 0x01812000u, 0x20);
            lab_dump("gccbimc", 0x01831000u, 0x20);
            lab_dump("gccddr", 0x01832000u, 0x10);
            lab_dump("oxili", 0x01859000u, 0x10);
            for (uint32_t p = 0; p < 4; p++)
                lab_dump("bimcport", BIMC_M_PHYS(p), 0x100);
            lab_dump("rbbm", 0x01c00000u, 0x110);
            lab_dump("vbif", 0x01c0c000u, 0x80);
            lab_reboot("done");
        }
    }
    lab.busy = 0;
}
