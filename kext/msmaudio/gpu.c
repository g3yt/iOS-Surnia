/*
 * The Adreno 306's hardware layer (GPU plan step 2): power, clocks, the
 * command processor and its ring, submits and fences. The MSMGPU service
 * (gpusvc.c) and its user client (gpuuc.c) sit on top.
 *
 * From mainline gcc-msm8916.c / msm8916.dtsi / a3xx_gpu.c:
 *  - OXILI_GDSC at GCC+0x5901c: bit 0 SW_COLLAPSE (1 = off), bit 31 PWR_ON;
 *    the wait fields (bits 23:12) first, as gdsc.c.
 *  - gfx3d_clk_src, an RCG2 at GCC+0x59000 (CMD; CFG +4 = src << 8 | 2*div-1).
 *    Source 0 = XO: 19.2 MHz, where power_up starts it; source 3 = GPLL0
 *    (800 MHz, mainline's P_GPLL0_AUX), divider 2: 400 MHz, the stock DT's
 *    top GPU level (gpu-pwrlevels 400/310/200/19.2 MHz). clock_up switches
 *    to it only after the RPM acknowledged MX and CX at the SUPER_TURBO
 *    corner (6; downstream's vdd_dig HIGH, which 400 MHz needs; mainline
 *    holds every corner there until sync_state). Any refusal: stay on XO.
 *  - Branches (bit 0 enable, bit 31 CLK_OFF): oxili_gfx3d 0x59020,
 *    oxili_gmem 0x59024, oxili_ahb 0x59028, bimc_gfx 0x31024, bimc_gpu 0x31040.
 *  - GPU registers at 0x01c00000. RBBM_HW_VERSION is dword 0.
 *  - The GPU SMMU (0x01f08000) is left in bypass by TZ (G0b: SCTLR M = 0),
 *    so the GPU uses physical addresses: every buffer is physically
 *    contiguous (gpusvc.c's pool).
 *
 * G0 (2026-12-19, docs/GPU-PLAN.md) proved each piece on the phone: power and
 * clocks, the a300 microcode, CP_ME_INIT from a ring, register and memory
 * writes, the CACHE_FLUSH_TS fence.
 *
 * Submits follow a3xx_submit (Linux): per command buffer a
 * CP_INDIRECT_BUFFER_PFD (address, size in dwords) and a type-2 NOP; then
 * the seqno into CP_SCRATCH_REG2, HLSQ_FLUSH, CP_WAIT_FOR_IDLE, and
 * CACHE_FLUSH_TS writing the seqno to the fence word in memory. Interrupts
 * stay masked: fences are polled (gpusvc.c). The ring and the fence page
 * are written and read through their cached kernel mapping with explicit
 * clean/invalidate, as G0 did.
 *
 * The caller (gpusvc.c) serializes gpu_hw_submit; gpu_hw_retired reads one
 * word and needs no lock.
 */
#include "kern.h"
#include "msmaudio.h"
#include "gpufw.h"

#define GCC_PHYS   0x01800000u
#define GCC_LEN    0x80000u
#define GPU_PHYS   0x01c00000u

#define GDSCR          0x5901c
#define GDSC_COLLAPSE  (1u << 0)
#define GDSC_PWR_ON    (1u << 31)
#define GDSC_WAITS     0x00FFF000u           /* EN_REST 23:20, EN_FEW 19:16, CLK_DIS 15:12 */
#define GDSC_WAIT_VALS ((2u << 20) | (8u << 16) | (2u << 12))
#define GFX3D_CMD      0x59000
#define GFX3D_CFG      0x59004
#define BR_ON          (1u << 0)
#define BR_OFF_STATUS  (1u << 31)

static const uint32_t branches[] = { 0x59028 /* ahb */, 0x59020 /* gfx3d */, 0x59024 /* gmem */,
                                     0x31024 /* bimc_gfx */, 0x31040 /* bimc_gpu */ };
#define NBR (sizeof branches / sizeof branches[0])

/* GPU registers (dword offsets; a3xx.xml, adreno_common.xml) */
#define RBBM_CLOCK_CTL         0x0010
#define RBBM_SP_HYST_CNT       0x0012
#define RBBM_AHB_CTL0          0x0020
#define RBBM_AHB_CTL1          0x0021
#define RBBM_AHB_ERROR_STATUS  0x0027
#define RBBM_STATUS            0x0030
#define RBBM_WAIT_IDLE_CLOCKS  0x0033
#define RBBM_IFACE_HANG_INT    0x0050
#define RBBM_INT_0_MASK        0x0063
#define RBBM_INT_0_STATUS      0x0064
#define RBBM_PERFCTR_CTL       0x0080
#define RBBM_GPU_BUSY_MASKED   0x0088
#define RBBM_RBBM_CTL          0x0100
#define CP_RB_BASE             0x01c0
#define CP_RB_CNTL             0x01c1
#define CP_RB_RPTR             0x01c4
#define CP_RB_WPTR             0x01c5
#define CP_PFP_UCODE_ADDR      0x01c9
#define CP_PFP_UCODE_DATA      0x01ca
#define CP_QUEUE_THRESHOLDS    0x01d5
#define CP_ME_CNTL             0x01f6
#define CP_ME_STATUS           0x01f7
#define CP_ME_RAM_WADDR        0x01f8
#define CP_ME_RAM_DATA         0x01fa
#define CP_DEBUG               0x01fc
#define CP_IB1_BASE            0x0458
#define CP_IB1_BUFSZ           0x0459
#define CP_IB2_BASE            0x045a
#define CP_IB2_BUFSZ           0x045b
#define CP_HW_FAULT            0x045c
#define CP_PROTECT_CTRL        0x045e
#define CP_PROTECT_STATUS      0x045f
#define CP_PROTECT0            0x0460
#define CP_STAT                0x047f
#define CP_SCRATCH_REG2        0x057a
#define UCHE_CACHE_MODE_CTL    0x0e82
#define VBIF_OUT_RD_LIM_CONF0  0x3034
#define VBIF_OUT_WR_LIM_CONF0  0x3035
#define VBIF_RR_QOS_ARB        0x3049
#define GPU_MAP_LEN            0x10000u   /* up to VBIF (0x3049 * 4) */

/* PM4 */
#define PKT0(reg, n)           ((((n) - 1u) << 16) | (reg))
#define PKT2                   0x80000000u
#define PKT3(op, n)            (0xC0000000u | (((n) - 1u) << 16) | ((op) << 8))
#define CP_ME_HALT             (1u << 28)
#define CP_ME_INIT             0x48u
#define CP_WAIT_FOR_IDLE       0x26u
#define CP_INDIRECT_BUFFER_PFD 0x37u
#define CP_EVENT_WRITE         0x46u
#define CACHE_FLUSH_TS         0x04u
#define HLSQ_FLUSH             0x07u
#define CP_SET_CONSTANT        0x2du
/* CP_REG(HLSQ_CL_KERNEL_GROUP_X_REG 0x2215): Linux's a3xx "dummy set-constant
 * to trigger context rollover" after every submit (adreno_submit). */
#define CP_REG_HLSQ_CL_GROUP_X ((0x4u << 16) | (0x2215u - 0x2000u))
#define RBBM_SW_RESET_CMD      0x0018

/* The ring: 32 KB (8192 dwords). CP_RB_CNTL BUFSZ = log2(bytes / 8). */
#define RING_BYTES             32768u
#define RING_DW                (RING_BYTES / 4u)
#define RB_CNTL_BUFSZ          12u
#define RB_CNTL_BLKSZ          2u         /* log2(32 / 8) */
#define RB_CNTL_NO_UPDATE      (1u << 27)
#define SUBMIT_TAIL_DW         17u        /* the fence sequence after the IBs */

static struct {
    volatile uint32_t *gcc, *gpu;
    uint32_t *ring;                 /* cached kernel mapping; RING_BYTES */
    uint32_t ring_phys;
    volatile uint32_t *fence;       /* its own page; word 0 = the last retired seqno */
    uint32_t fence_phys;
    uint32_t wptr;                  /* next ring dword */
    uint32_t seqno;                 /* last submitted */
    uint32_t hw_version, me_init_us;
    int stage;                      /* gpu_hw_start's progress, for the report */
    int up;
    unsigned resets;                /* gpu_hw_recover's */
} h;

#define R(off) (*(volatile uint32_t *)((volatile uint8_t *)h.gcc + (off)))

/* The last submits, for a hang report: seqno, ring dwords [from, to), the IB
 * count and the first and last IBs. */
#define HIST 8u
static struct sub_hist {
    uint32_t seq, from, to, n, iova0, ndw0, iova1, ndw1;
} hist[HIST];
static unsigned hist_n;

static uint32_t wait_rptr(uint32_t wptr)
{
    for (uint32_t us = 0; us < 100000u; us += 10) {
        if (h.gpu[CP_RB_RPTR] == wptr)
            return us;
        IODelay(10);
    }
    return ~0u;
}

int rpm_vote(uint32_t type, uint32_t id, const uint32_t (*kv)[2], unsigned n);   /* kext/msmfb/rpm.c */
#define RPM_SMPA        0x61706d73u     /* "smpa" */
#define RPM_LDOA        0x616f646cu     /* "ldoa" */
#define RPM_KEY_CORNER  0x6e726f63u     /* "corn" */
#define RPM_KEY_ENABLE  0x6e657773u     /* "swen" */
#define CORNER_SUPER_TURBO 6u
#define GPLL0_STATUS    0x2101c
#define GPLL0_ACTIVE    (1u << 17)
#define GFX3D_CFG_400   0x303u          /* source 3 (GPLL0), divider 2 (2*2-1) */

static uint32_t gpu_hz = 19200000u;

/*
 * The memory buses, through the RPM (mainline clk-smd-rpm.c, msm8916):
 * BIMC (DDR) is "clk2" 0, SNOC "clk1" 1, PCNOC "clk1" 0, rates in kHz
 * ("KHz"). Nothing voted them, and the GPU took 15-37 ms for ~10 draws a
 * frame in both GMEM and sysmem rendering (run C14), as if starved of
 * memory bandwidth. The RPM grants the nearest level it has. Logged: GCC's
 * bimc_ddr_clk_src (0x32004) and bimc_gpu_clk_src (0x31028) RCGs, before
 * and after.
 */
#define RPM_CLK1        0x316b6c63u     /* "clk1": bus clocks */
#define RPM_CLK2        0x326b6c63u     /* "clk2": memory clocks */
#define RPM_KEY_KHZ     0x007a484bu     /* "KHz" */
#define RPM_BSLV        0x766c7362u     /* "bslv": bus slave bandwidth */
#define RPM_KEY_BW      0x00007762u     /* "bw": bytes/s, 64-bit (rpmcore.c) */
#define BIMC_DDR_RCGR   0x32004
#define BIMC_GPU_RCGR   0x31028

/*
 * The GPU's port into BIMC (gcc-msm8916.c bimc_gpu_clk_src, CMD 0x31028,
 * parents xo 0 / gpll0 1 / bimc_pll 2; its branches gcc_bimc_gfx_clk 0x31024
 * and gcc_bimc_gpu_clk 0x31040). Run C16 read its CFG as 0: the XO, 19.2
 * MHz, with every GPU memory access through it: ~27 ms a frame. 400 MHz is
 * gpll0 / 2 in mainline's table (CFG src 1, div 2*2-1).
 */
#define BIMC_GFX_CBCR      0x31024
#define BIMC_GPU_CBCR      0x31040


/*
 * The GPU's BIMC master port QoS (run C22). Android's bus driver
 * (msm_bus_bimc.c; msm8916-bus.dtsi: mas-gfx, qport 2, qos-mode "fixed",
 * prio 0) turns the port's bandwidth limiter (BKE) off and overrides its
 * priority. Its throttle rules cap the GPU at 600 MB/s or 1.2 GB/s for
 * small bandwidth votes: a limiter left on by the boot chain would explain
 * the 200-250 MB/s the benchmark found with every clock measured right
 * (runs C20-C22). The RPM vote of run C22 (clk2 2, "bimc_gpu") left
 * bimc_gpu at 19.2 MHz and made the self-test 11x slower: gone. Master
 * port n's registers: BIMC 0x400000 + 0x8000 + 0x4000 n.
 */
#define BIMC_M_PHYS(n)      (0x00408000u + 0x4000u * (n))
#define M_CONFIG_INFO_0     0x020
#define M_CLK_CTRL          0x200
#define M_MODE              0x210
#define M_PRIOLVL_OVERRIDE  0x230
#define M_RD_CMD_OVERRIDE   0x240
#define M_WR_CMD_OVERRIDE   0x250
#define M_BKE_EN            0x300
#define M_BKE_GP            0x304
#define M_BKE_GC            0x308
#define M_BKE_THH           0x320
#define M_BKE_THM           0x324
#define M_BKE_THL           0x328
#define M_BKE_HEALTH_0      0x340
#define GFX_QPORT           2

static volatile uint8_t *bimc_m[3];
static uint32_t qos_start[6];  /* the GPU port's at start: BKE en, gp, gc, thh, prio, rd */

static uint32_t mreg(int n, uint32_t off)
{
    return bimc_m[n] ? *(volatile uint32_t *)(bimc_m[n] + off) : 0xdeadbeefu;
}

static void qos_log(const char *when, int n)
{
    IOLog("msmgpu: BIMC port %d %s: cfg0 %08x clk %08x mode %08x prio %08x rd %08x wr %08x; BKE en %08x gp %08x "
          "gc %08x th %08x/%08x/%08x health0 %08x\n",
          n, when, mreg(n, M_CONFIG_INFO_0), mreg(n, M_CLK_CTRL), mreg(n, M_MODE), mreg(n, M_PRIOLVL_OVERRIDE),
          mreg(n, M_RD_CMD_OVERRIDE), mreg(n, M_WR_CMD_OVERRIDE), mreg(n, M_BKE_EN), mreg(n, M_BKE_GP),
          mreg(n, M_BKE_GC), mreg(n, M_BKE_THH), mreg(n, M_BKE_THM), mreg(n, M_BKE_THL), mreg(n, M_BKE_HEALTH_0));
}

static uint32_t measure_khz(uint32_t sel);

static void gpu_qos_fixed(void)
{
    for (int n = 0; n < 3; n++)
        if (!bimc_m[n])
            bimc_m[n] = (volatile uint8_t *)ml_io_map(BIMC_M_PHYS(n), 0x1000);
    if (!bimc_m[GFX_QPORT]) {
        IOLog("msmgpu: BIMC port registers not mapped\n");
        return;
    }
    qos_log("(apps) at start", 0);
    qos_log("(gpu) at start", GFX_QPORT);
    qos_start[0] = mreg(GFX_QPORT, M_BKE_EN);
    qos_start[1] = mreg(GFX_QPORT, M_BKE_GP);
    qos_start[2] = mreg(GFX_QPORT, M_BKE_GC);
    qos_start[3] = mreg(GFX_QPORT, M_BKE_THH);
    qos_start[4] = mreg(GFX_QPORT, M_PRIOLVL_OVERRIDE);
    qos_start[5] = mreg(GFX_QPORT, M_RD_CMD_OVERRIDE);
    volatile uint32_t *m = (volatile uint32_t *)bimc_m[GFX_QPORT];
    /* msm_bus_bimc_set_qos_mode(FIXED): BKE off, then the priority level
     * and read/write AREQPRIO overrides on (their levels kept). */
    m[M_BKE_EN / 4] &= ~1u;
    __asm__ volatile("dsb sy" ::: "memory");
    m[M_PRIOLVL_OVERRIDE / 4] = (m[M_PRIOLVL_OVERRIDE / 4] & 0x301u) | 1u;
    m[M_RD_CMD_OVERRIDE / 4] = (m[M_RD_CMD_OVERRIDE / 4] & 0x3071f7fu) | 0x40u;
    m[M_WR_CMD_OVERRIDE / 4] = (m[M_WR_CMD_OVERRIDE / 4] & 0x3071f7fu) | 0x40u;
    __asm__ volatile("dsb sy" ::: "memory");
    qos_log("(gpu) fixed mode", GFX_QPORT);
}

static int bus_refused = -1;      /* votes refused, -1: not voted */
static uint32_t bus_before[2];

static void bus_up(void)
{
    static const struct { uint32_t type, id, khz; const char *name; } bus[] = {
        { RPM_CLK2, 0, 533333u, "bimc" },
        { RPM_CLK1, 1, 266667u, "snoc" },
        { RPM_CLK1, 0, 133333u, "pcnoc" },
    };
    uint32_t d0 = R(BIMC_DDR_RCGR + 4), g0 = R(BIMC_GPU_RCGR + 4);
    bus_before[0] = d0;
    bus_before[1] = g0;
    bus_refused = 0;
    /* Run C32, stock Android 5.1 on this phone (rpm_smd debug_mask): before
     * its "clk2" 0 kHz votes (400000/532939, as ours) it sends the EBI
     * slave's bandwidth, "bslv" 0 "bw" (64-bit bytes/s, 0.8-2.8 GB/s), and
     * the RPM then runs BIMC at 400/533 MHz with bimc_gpu, bimc_gfx and
     * gfx_tbu at half that (200/266.5 MHz). We never sent "bw": BIMC stayed
     * at the boot loader's 800 MHz (GPLL0) and bimc_gpu at 19.2 MHz. */
    {
        const uint32_t bw[1][2] = { { RPM_KEY_BW, 3200000000u } };
        if (rpm_vote(RPM_BSLV, 0, bw, 1)) {
            IOLog("msmgpu: EBI bandwidth vote refused\n");
            bus_refused++;
        }
    }
    for (unsigned i = 0; i < sizeof(bus) / sizeof(bus[0]); i++) {
        const uint32_t kv[1][2] = { { RPM_KEY_KHZ, bus[i].khz } };
        if (rpm_vote(bus[i].type, bus[i].id, kv, 1)) {
            IOLog("msmgpu: %s %u kHz vote refused\n", bus[i].name, bus[i].khz);
            bus_refused++;
        }
    }
    IODelay(100);
    IOLog("msmgpu: bus votes done; bimc_ddr RCG cfg %08x -> %08x, bimc_gpu RCG cfg %08x -> %08x\n", d0,
          R(BIMC_DDR_RCGR + 4), g0, R(BIMC_GPU_RCGR + 4));
}

/* 400 MHz, after the voltage votes; the rate gpu_hw_freq reports. */
static void clock_up(void)
{
    static const uint32_t corner[2][2] = { { RPM_KEY_ENABLE, 1 }, { RPM_KEY_CORNER, CORNER_SUPER_TURBO } };
    if (!(R(GPLL0_STATUS) & GPLL0_ACTIVE)) {
        IOLog("msmgpu: GPLL0 not running; staying at 19.2 MHz\n");
        return;
    }
    if (rpm_vote(RPM_LDOA, 3, corner, 2) || rpm_vote(RPM_SMPA, 1, corner, 2)) {
        IOLog("msmgpu: MX/CX corner vote refused; staying at 19.2 MHz\n");
        return;
    }
    R(GFX3D_CFG) = (R(GFX3D_CFG) & ~0x71Fu) | GFX3D_CFG_400;
    R(GFX3D_CMD) |= 1u;
    int i;
    for (i = 0; i < 500 && (R(GFX3D_CMD) & 1u); i++)
        IODelay(1);
    if (R(GFX3D_CMD) & (1u | (1u << 31))) {      /* UPDATE stuck or ROOT_OFF: back to XO */
        IOLog("msmgpu: 400 MHz switch failed (CMD %08x); back to 19.2 MHz\n", R(GFX3D_CMD));
        R(GFX3D_CFG) = (R(GFX3D_CFG) & ~0x71Fu) | 0x001u;
        R(GFX3D_CMD) |= 1u;
        return;
    }
    gpu_hz = 400000000u;
    bus_up();
    gpu_qos_fixed();
    IOLog("msmgpu: MX/CX at SUPER_TURBO; gfx3d at 400 MHz (CFG %08x, %d us)\n", R(GFX3D_CFG), i);
}

uint32_t gpu_hw_freq(void)
{
    return gpu_hz;
}

/* GPU busy cycles (RBBM_PERFCTR_PWR_1, on since RBBM_RBBM_CTL 0x30000;
 * mainline's a3xx busy counter), 64 bits. */
#define RBBM_PERFCTR_PWR_1_LO 0x00ec
#define RBBM_PERFCTR_PWR_1_HI 0x00ed
uint64_t gpu_hw_busy_cycles(void)
{
    if (!h.up)
        return 0;
    uint32_t hi, lo;
    do {
        hi = h.gpu[RBBM_PERFCTR_PWR_1_HI];
        lo = h.gpu[RBBM_PERFCTR_PWR_1_LO];
    } while (hi != h.gpu[RBBM_PERFCTR_PWR_1_HI]);
    return (uint64_t)hi << 32 | lo;
}

static int power_up(void)
{
    R(GDSCR) = (R(GDSCR) & ~GDSC_WAITS) | GDSC_WAIT_VALS;
    R(GDSCR) &= ~GDSC_COLLAPSE;
    for (int i = 0; i < 500 && !(R(GDSCR) & GDSC_PWR_ON); i++)
        IODelay(1);
    if (!(R(GDSCR) & GDSC_PWR_ON))
        return -2;
    /* The core clock from XO, divider 1 (CFG 0x001), then the branches. */
    R(GFX3D_CFG) = (R(GFX3D_CFG) & ~0x71Fu) | 0x001u;
    R(GFX3D_CMD) |= 1u;                       /* UPDATE */
    for (int i = 0; i < 500 && (R(GFX3D_CMD) & 1u); i++)
        IODelay(1);
    for (unsigned i = 0; i < NBR; i++)
        R(branches[i]) |= BR_ON;
    for (unsigned i = 0; i < NBR; i++) {
        for (int t = 0; t < 200 && (R(branches[i]) & BR_OFF_STATUS); t++)
            IODelay(1);
        if (R(branches[i]) & BR_OFF_STATUS)
            return -3;
    }
    return 0;
}

static void ring_put(uint32_t v)
{
    h.ring[h.wptr] = v;
    h.wptr = (h.wptr + 1u) & (RING_DW - 1u);
}

/* Cleans the ring dwords [from, h.wptr) to RAM (wrapping), then tells the CP.
 * wptr may be exactly 0 after a wrap: nothing to flush then (kern.h). */
static void ring_kick(uint32_t from)
{
    if (h.wptr >= from) {
        flush_dcache((uint32_t)(uintptr_t)&h.ring[from], (h.wptr - from) * 4u, 0);
    } else {
        flush_dcache((uint32_t)(uintptr_t)&h.ring[from], (RING_DW - from) * 4u, 0);
        flush_dcache((uint32_t)(uintptr_t)h.ring, h.wptr * 4u, 0);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    h.gpu[CP_RB_WPTR] = h.wptr;
}

static int cp_start(void);

int gpu_hw_start(void)
{
    if (h.up)
        return 0;
    h.gcc = (volatile uint32_t *)ml_io_map(GCC_PHYS, GCC_LEN);
    h.gpu = (volatile uint32_t *)ml_io_map(GPU_PHYS, GPU_MAP_LEN);
    if (!h.gcc || !h.gpu)
        return h.stage = -1;
    int rc = power_up();
    if (rc)
        return h.stage = rc;
    clock_up();
    h.hw_version = h.gpu[0];

    h.ring = (uint32_t *)IOMallocContiguous(RING_BYTES, 4096, &h.ring_phys);
    uint32_t fphys = 0;
    uint32_t *fpage = (uint32_t *)IOMallocContiguous(4096, 4096, &fphys);
    if (!h.ring || !fpage)
        return h.stage = -4;
    bzero(h.ring, RING_BYTES);
    bzero(fpage, 4096);
    flush_dcache((uint32_t)(uintptr_t)h.ring, RING_BYTES, 0);
    flush_dcache((uint32_t)(uintptr_t)fpage, 4096, 0);
    h.fence = fpage;
    h.fence_phys = fphys;
    int st = cp_start();
    if (st)
        return h.stage = st;
    h.up = 1;
    h.stage = 1;
    return 0;
}

/* a3xx_hw_init's registers, the microcode, the ring (emptied) and CP_ME_INIT:
 * at start-up and again after a reset. 0, or -5 when ME_INIT never retires. */
static int cp_start(void)
{
    bzero(h.ring, RING_BYTES);
    flush_dcache((uint32_t)(uintptr_t)h.ring, RING_BYTES, 0);

    /* a3xx_hw_init, the A306 branches */
    h.gpu[VBIF_RR_QOS_ARB] = 0x0003;
    h.gpu[VBIF_OUT_RD_LIM_CONF0] = 0x0000000a;
    h.gpu[VBIF_OUT_WR_LIM_CONF0] = 0x0000000a;
    h.gpu[RBBM_GPU_BUSY_MASKED] = 0xffffffffu;
    h.gpu[RBBM_SP_HYST_CNT] = 0x10;
    h.gpu[RBBM_WAIT_IDLE_CLOCKS] = 0x10;
    h.gpu[RBBM_AHB_CTL0] = 0x00000001;
    h.gpu[RBBM_AHB_CTL1] = 0xa6ffffffu;
    h.gpu[RBBM_RBBM_CTL] = 0x00030000;
    h.gpu[RBBM_IFACE_HANG_INT] = 0x00010fff;
    h.gpu[UCHE_CACHE_MODE_CTL] = 0x00000001;
    h.gpu[RBBM_CLOCK_CTL] = 0xaaaaaaaau;
    h.gpu[RBBM_PERFCTR_CTL] = 0x01;
    h.gpu[RBBM_INT_0_MASK] = 0;              /* polled: no interrupt handler */

    h.gpu[CP_RB_CNTL] = RB_CNTL_BUFSZ | (RB_CNTL_BLKSZ << 8) | RB_CNTL_NO_UPDATE;
    h.gpu[CP_RB_BASE] = h.ring_phys;
    h.gpu[CP_PROTECT_CTRL] = 0x00000007;
    static const uint32_t protect[13] = { 0x63000040, 0x62000080, 0x600000cc, 0x60000108, 0x64000140,
                                          0x66000400, 0x65000700, 0x610007d8, 0x620007e0, 0x61001178,
                                          0x64001180, 0x60003300, 0x6b00c000 };
    for (int i = 0; i < 13; i++)
        h.gpu[CP_PROTECT0 + i] = protect[i];

    h.gpu[CP_DEBUG] = (1u << 27) | (1u << 25);   /* DYNAMIC_CLK_DISABLE | MIU_128BIT_WRITE_ENABLE */
    h.gpu[CP_ME_RAM_WADDR] = 0;
    for (unsigned i = 1; i < sizeof gpu_pm4 / 4; i++)
        h.gpu[CP_ME_RAM_DATA] = gpu_pm4[i];
    h.gpu[CP_PFP_UCODE_ADDR] = 0;
    for (unsigned i = 1; i < sizeof gpu_pfp / 4; i++)
        h.gpu[CP_PFP_UCODE_DATA] = gpu_pfp[i];
    h.gpu[CP_QUEUE_THRESHOLDS] = 2u | (6u << 8) | (14u << 16);
    h.gpu[CP_RB_WPTR] = 0;
    h.wptr = 0;

    /* CP_ME_INIT (a3xx_me_init) */
    static const uint32_t me_init[17] = { 0x000003f7, 0, 0, 0, 0x00000080, 0x00000100, 0x00000180, 0x00006600,
                                          0x00000150, 0x0000014e, 0x00000154, 0x00000001, 0, 0, 0, 0, 0 };
    ring_put(PKT3(CP_ME_INIT, 17u));
    for (int i = 0; i < 17; i++)
        ring_put(me_init[i]);
    h.gpu[CP_ME_CNTL] = 0;                   /* run */
    ring_kick(0);
    h.me_init_us = wait_rptr(h.wptr);
    if (h.me_init_us == ~0u) {
        h.gpu[CP_ME_CNTL] = CP_ME_HALT;
        return -5;
    }
    return 0;
}

/*
 * A hung GPU (a fence 2 s late): halt the CP, soft-reset the core, start the
 * CP again on an empty ring and mark every submitted fence retired, so the
 * waiters wake (their frames are lost) and later submits run. The caller
 * holds gpusvc's lock. 0, or cp_start's error (the GPU is then left down).
 */
int gpu_hw_recover(void)
{
    if (!h.up)
        return -1;
    h.gpu[CP_ME_CNTL] = CP_ME_HALT;
    h.gpu[RBBM_SW_RESET_CMD] = 1;
    (void)h.gpu[RBBM_SW_RESET_CMD];
    IODelay(100);
    h.gpu[RBBM_SW_RESET_CMD] = 0;
    IODelay(100);
    h.resets++;
    int rc = cp_start();
    h.fence[0] = h.seqno;
    flush_dcache((uint32_t)(uintptr_t)h.fence, 32, 0);
    if (rc)
        h.up = 0;
    IOLog("msmgpu: reset %u: %s; fences up to %u marked retired\n", h.resets, rc ? "CP did not start" : "CP running",
          h.seqno);
    return rc;
}

int gpu_hw_up(void)
{
    return h.up;
}

uint32_t gpu_hw_retired(void)
{
    if (!h.up)
        return 0;
    /* Clean + invalidate: the CPU never writes this line, so the clean is a
     * no-op and the invalidate drops a stale copy (as G0c). */
    flush_dcache((uint32_t)(uintptr_t)h.fence, 32, 0);
    return h.fence[0];
}

uint32_t gpu_hw_submitted(void)
{
    return h.seqno;
}

static uint32_t ring_free(void)
{
    uint32_t rptr = h.gpu[CP_RB_RPTR] & (RING_DW - 1u);
    return (rptr - h.wptr - 1u) & (RING_DW - 1u);
}

#ifdef GPU_LAB
static void lab_on_submit(const uint32_t *iova, const uint32_t *ndw, unsigned n, uint32_t seq);
#endif

/*
 * Queues n indirect buffers (physical addresses and sizes in dwords) and the
 * fence; returns the new seqno, or 0 when the ring stays full for 100 ms or
 * the submit could never fit. The caller holds gpusvc's lock.
 */
uint32_t gpu_hw_submit(const uint32_t *iova, const uint32_t *ndw, unsigned n)
{
    if (!h.up)
        return 0;
    uint32_t need = n * 4u + SUBMIT_TAIL_DW;
    if (need >= RING_DW - 1u)
        return 0;
    for (int t = 0; ring_free() < need; t++) {
        if (t >= 10000)
            return 0;
        IODelay(10);
    }
    uint32_t from = h.wptr;
    for (unsigned i = 0; i < n; i++) {
        ring_put(PKT3(CP_INDIRECT_BUFFER_PFD, 2u));
        ring_put(iova[i]);
        ring_put(ndw[i]);
        ring_put(PKT2);
    }
    uint32_t seq = h.seqno + 1u;
    if (seq == 0)
        seq = 1;
    ring_put(PKT0(CP_SCRATCH_REG2, 1u));
    ring_put(seq);
    ring_put(PKT3(CP_EVENT_WRITE, 1u));
    ring_put(HLSQ_FLUSH);
    ring_put(PKT3(CP_WAIT_FOR_IDLE, 1u));
    ring_put(0);
    ring_put(PKT3(CP_EVENT_WRITE, 3u));
    ring_put(CACHE_FLUSH_TS);
    ring_put(h.fence_phys);
    ring_put(seq);
    ring_put(PKT3(CP_SET_CONSTANT, 2u));
    ring_put(CP_REG_HLSQ_CL_GROUP_X);
    ring_put(0);
    ring_kick(from);
    h.seqno = seq;
    hist[hist_n++ % HIST] = (struct sub_hist){ seq, from, h.wptr, n, iova[0], ndw[0], iova[n - 1], ndw[n - 1] };
#ifdef GPU_LAB
    lab_on_submit(iova, ndw, n, seq);
#endif
    return seq;
}

/* State for a hang report: what the CP was doing. */
void gpu_hw_dump(const char *why)
{
    if (!h.up)
        return;
    IOLog("msmgpu: %s: retired %u submitted %u rptr %u wptr %u scratch2 %u; rbbm %08x cp_stat %08x me %08x "
          "ib1 %08x/%u ib2 %08x/%u hw_fault %08x protect %08x int0 %08x ahb_err %08x\n",
          why, gpu_hw_retired(), h.seqno, h.gpu[CP_RB_RPTR], h.wptr, h.gpu[CP_SCRATCH_REG2], h.gpu[RBBM_STATUS],
          h.gpu[CP_STAT], h.gpu[CP_ME_STATUS], h.gpu[CP_IB1_BASE], h.gpu[CP_IB1_BUFSZ], h.gpu[CP_IB2_BASE],
          h.gpu[CP_IB2_BUFSZ], h.gpu[CP_HW_FAULT], h.gpu[CP_PROTECT_STATUS], h.gpu[RBBM_INT_0_STATUS],
          h.gpu[RBBM_AHB_ERROR_STATUS]);
    for (unsigned i = hist_n > HIST ? hist_n - HIST : 0; i < hist_n; i++) {
        const struct sub_hist *s = &hist[i % HIST];
        IOLog("msmgpu:   submit %u: ring %u..%u, %u IBs, first %08x/%u, last %08x/%u\n", s->seq, s->from, s->to, s->n,
              s->iova0, s->ndw0, s->iova1, s->ndw1);
    }
    /* The ring around the CP's read pointer (8 dwords before, 16 from it). */
    uint32_t rp = h.gpu[CP_RB_RPTR] & (RING_DW - 1u);
    for (unsigned row = 0; row < 3; row++) {
        uint32_t a = (rp - 8u + row * 8u) & (RING_DW - 1u), *r = h.ring;
        IOLog("msmgpu:   ring %4u: %08x %08x %08x %08x %08x %08x %08x %08x\n", a, r[a], r[(a + 1) & (RING_DW - 1u)],
              r[(a + 2) & (RING_DW - 1u)], r[(a + 3) & (RING_DW - 1u)], r[(a + 4) & (RING_DW - 1u)],
              r[(a + 5) & (RING_DW - 1u)], r[(a + 6) & (RING_DW - 1u)], r[(a + 7) & (RING_DW - 1u)]);
    }
    /* The first 16 dwords of the IB the CP is in, and of the hung submit's first IB. */
    uint32_t at[2] = { h.gpu[CP_IB1_BASE], hist_n ? hist[(hist_n - 1) % HIST].iova0 : 0 };
    for (int k = 0; k < 2; k++) {
        const volatile uint32_t *p = at[k] ? (const volatile uint32_t *)gpu_pool_kva(at[k]) : NULL;
        if (!p)
            continue;
        flush_dcache((uint32_t)(uintptr_t)p, 64, 0);
        IOLog("msmgpu:   %s %08x: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
              k ? "submit IB" : "CP IB1", at[k], p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10],
              p[11], p[12], p[13], p[14], p[15]);
    }
}

/*
 * The GCC's clock measurement circuit (linux-msm debugcc, platforms/msm8936.c:
 * the MSM8939's GCC, the MSM8916's sibling; the selectors are taken as the
 * same, checked by gfx3d reading the 400 MHz programmed). The debug mux at
 * GCC_DEBUG_CLK_CTL (selector in bits 0-8, divider 4 in bits 12-15, on with
 * bit 16) feeds a counter that runs for a number of XO/4 ticks. Run C20:
 * full-screen GPU reads and writes ran at 200-250 MB/s, about a twentieth of
 * the DDR's; this tells which clock on the way is slow. Reads only (the
 * debug mux and the XO/4 branch are restored).
 */
#define GCC_DEBUG_CLK_CTL 0x74000
#define GCC_FREQ_MEASURE_CTL 0x74004
#define GCC_FREQ_MEASURE_STATUS 0x74008
#define GCC_XO_DIV4_CBCR 0x30034

static int measure_ticks(uint32_t ticks, uint32_t *count)
{
    R(GCC_FREQ_MEASURE_CTL) = ticks;
    for (int i = 0; R(GCC_FREQ_MEASURE_STATUS) & (1u << 25); i++)
        if (i > 200000)
            return -1;
    R(GCC_FREQ_MEASURE_CTL) = ticks | (1u << 20);
    IODelay(100);
    for (int i = 0; !(R(GCC_FREQ_MEASURE_STATUS) & (1u << 25)); i++) {
        if (i > 1000)
            return -1;
        IODelay(50);
    }
    *count = R(GCC_FREQ_MEASURE_STATUS) & 0x1ffffffu;
    R(GCC_FREQ_MEASURE_CTL) = ticks;
    return 0;
}

/* kHz; 0 = off (not running), -1u = the counter did not answer. */
static uint32_t measure_khz(uint32_t sel)
{
    uint32_t dbg = R(GCC_DEBUG_CLK_CTL), xo4 = R(GCC_XO_DIV4_CBCR), shortc = 0, full = 0;
    R(GCC_DEBUG_CLK_CTL) = (dbg & ~0x1ffffu & ~0xf000u) | (sel & 0x1ffu) | (3u << 12) | (1u << 16);
    R(GCC_XO_DIV4_CBCR) = xo4 | 1u;
    int bad = measure_ticks(0x1000, &shortc) || measure_ticks(0x10000, &full);
    R(GCC_XO_DIV4_CBCR) = xo4;
    R(GCC_DEBUG_CLK_CTL) = dbg;
    if (bad)
        return 0xffffffffu;
    if (full == shortc)
        return 0;
    uint64_t hz = ((uint64_t)full * 10u + 15u) * 4800000u / (0x10000u * 10u + 35u) * 4u;
    return (uint32_t)(hz / 1000u);
}

static void measure_report(void)
{
    static const struct { const char *name; uint16_t sel; } clk[] = {
        { "gfx3d", 490 }, { "gmem", 496 }, { "bimc_gpu", 343 }, { "bimc_gfx", 45 },
        { "bimc", 340 }, { "ddr_ch0", 346 }, { "gfx_tbu", 82 }, { "gfx_tcu", 83 },
    };
    char line[200];
    uint32_t n = 0;
    for (unsigned i = 0; i < sizeof clk / sizeof clk[0]; i++) {
        uint32_t k = measure_khz(clk[i].sel);
        if (k == 0xffffffffu)
            n += (uint32_t)snprintf(line + n, sizeof line - n, " %s ?", clk[i].name);
        else
            n += (uint32_t)snprintf(line + n, sizeof line - n, " %s %u.%u", clk[i].name, k / 1000u, k % 1000u / 100u);
        if (n >= sizeof line)
            break;
    }
    IOLog("msmgpu: clocks measured (MHz; 0 = gated):%s\n", line);
}

/* The bimc_gpu RCG (feeding gcc_bimc_gfx, gcc_bimc_gpu and, measured,
 * gcc_gfx_tbu) set to CFG cfg (src << 8 | 2 div - 1); the old CFG back. For
 * the start-up sweep (gpusvc.c port_sweep). */
uint32_t gpu_port_cfg(uint32_t cfg)
{
    uint32_t old = R(BIMC_GPU_RCGR + 4);
    R(BIMC_GPU_RCGR + 4) = (old & ~0x71Fu) | (cfg & 0x71Fu);
    R(BIMC_GPU_RCGR) |= 1u;
    for (int i = 0; i < 500 && (R(BIMC_GPU_RCGR) & 1u); i++)
        IODelay(1);
    return old & 0x71Fu;
}

/* The BIMC GPU master port's clock gating (M_CLK_CTRL: bit 0 core, bit 1
 * master clock gating; 3 at boot): set to v unless v is ~0; the old value
 * back. */
uint32_t gpu_port_gating(uint32_t v)
{
    if (!bimc_m[GFX_QPORT])
        return 0xffffffffu;
    volatile uint32_t *r = (volatile uint32_t *)(bimc_m[GFX_QPORT] + M_CLK_CTRL);
    uint32_t old = *r & 3u;
    if (v != 0xffffffffu) {
        *r = (*r & ~3u) | (v & 3u);
        __asm__ volatile("dsb sy" ::: "memory");
    }
    return old;
}

void gpu_port_clocks(uint32_t khz[3])
{
    khz[0] = measure_khz(343);  /* gcc_bimc_gpu */
    khz[1] = measure_khz(45);   /* gcc_bimc_gfx */
    khz[2] = measure_khz(82);   /* gcc_gfx_tbu */
}

/* The BIMC (DDR) clock vote, through the RPM ("clk2" 0, kHz), and the
 * clocks it moves: bimc, bimc_gpu, bimc_gfx, gfx_tbu (kHz). For the
 * start-up sweep (gpusvc.c bimc_sweep). */
int gpu_bimc_vote(uint32_t khz)
{
    const uint32_t kv[1][2] = { { RPM_KEY_KHZ, khz } };
    return rpm_vote(RPM_CLK2, 0, kv, 1);
}

void gpu_bus_clocks(uint32_t khz[4])
{
    khz[0] = measure_khz(340);
    khz[1] = measure_khz(343);
    khz[2] = measure_khz(45);
    khz[3] = measure_khz(82);
}

/* Run C33: the same registers dumped on stock Android with the GPU on
 * (tools/android/peek.c through /dev/mem), for a side-by-side diff. Rows
 * of 8 words with anything but 0 or the unimplemented-register pattern. */
static void dump_rows(const char *what, uint32_t phys, volatile uint32_t *v, uint32_t words)
{
    for (uint32_t i = 0; i < words; i += 8) {
        uint32_t w[8], any = 0;
        for (int k = 0; k < 8; k++) {
            w[k] = v[i + k];
            any |= w[k] && w[k] != 0xdeafbeadu && (w[k] & 0xffffff00u) != 0xdeadbe00u;
        }
        if (any)
        {
            IOLog("msmgpu: regs %s %08x: %08x %08x %08x %08x %08x %08x %08x %08x\n", what, phys + 4u * i, w[0], w[1],
                  w[2], w[3], w[4], w[5], w[6], w[7]);
            IOSleep(50);    /* run C34: a burst of rows overran the kernel's message buffer before syslogd read it */
        }
    }
}

void gpu_reg_dump(void)
{
    IOLog("msmgpu: regs: dumping (gpu %p, gcc %p, bimc port %p)\n", h.gpu, h.gcc, bimc_m[GFX_QPORT]);
    if (!h.gpu || !h.gcc)
        return;
    dump_rows("rbbm", 0x01c00000u, h.gpu, 0x110);
    dump_rows("uche", 0x01c03a00u, h.gpu + 0xe80, 0x40);
    dump_rows("vbif", 0x01c0c000u, h.gpu + 0x3000, 0x80);
    dump_rows("gcc", 0x01831000u, (volatile uint32_t *)((volatile uint8_t *)h.gcc + 0x31000), 0x50);
    dump_rows("gcc", 0x01859000u, (volatile uint32_t *)((volatile uint8_t *)h.gcc + 0x59000), 0x30);
    if (bimc_m[GFX_QPORT]) {
        volatile uint32_t *m = (volatile uint32_t *)bimc_m[GFX_QPORT];
        dump_rows("bimc2", 0x00410000u, m, 0x40);
        dump_rows("bimc2", 0x00410200u, m + 0x80, 0x20);
        dump_rows("bimc2", 0x00410300u, m + 0xc0, 0x20);
    }
}

void gpu_hw_report(void)
{
    measure_report();
    IOLog("msmgpu: BIMC gpu port at start: BKE en %08x gp %08x gc %08x thh %08x prio %08x rd %08x\n", qos_start[0],
          qos_start[1], qos_start[2], qos_start[3], qos_start[4], qos_start[5]);
    qos_log("(gpu) now", GFX_QPORT);
    qos_log("(apps) now", 0);
    IOLog("msmgpu: hw stage %d, %u MHz, RBBM_HW_VERSION %08x, ring %08x (32 KB), fence %08x, ME_INIT %d us, "
          "submitted %u retired %u, resets %u\n",
          h.stage, gpu_hz / 1000000u, h.hw_version, h.ring_phys, h.fence_phys, (int)h.me_init_us, h.seqno, gpu_hw_retired(),
          h.resets);
    IOLog("msmgpu: bus votes: %d refused; bimc_ddr RCG cfg %08x (boot %08x), bimc_gpu RCG cmd %08x cfg %08x (boot %08x), "
          "gfx CBCR %08x, gpu CBCR %08x\n",
          bus_refused, R(BIMC_DDR_RCGR + 4), bus_before[0], R(BIMC_GPU_RCGR), R(BIMC_GPU_RCGR + 4), bus_before[1],
          R(BIMC_GFX_CBCR), R(BIMC_GPU_CBCR));
}

/*
 * Text into the console buffer of stock Android's ramoops (0xaf020000, RAM
 * iOS never uses: xnu.h), which survives a warm reset (Power held ~9 s):
 * out/android-debug.img shows it as /sys/fs/pstore/console-ramoops.
 */
#define RL_PHYS 0xaf020000u
#define RL_ZONE 0x40000u
#define RL_CAP  (RL_ZONE - 12u)
void gpu_ramlog(const char *s)
{
    static volatile uint32_t *hdr;      /* persistent_ram_buffer: sig, start (next write), size */
    static uint32_t at, size;
    if (!hdr) {
        hdr = (volatile uint32_t *)ml_io_map(RL_PHYS, RL_ZONE);
        if (!hdr)
            return;
        hdr[0] = 0x43474244u;          /* "DBGC" */
    }
    volatile uint8_t *d = (volatile uint8_t *)(hdr + 3);
    for (; *s; s++) {
        d[at] = (uint8_t)*s;
        at = at + 1u < RL_CAP ? at + 1u : 0;
        if (size < RL_CAP)
            size++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    hdr[1] = at;
    hdr[2] = size;
    __asm__ volatile("dsb sy" ::: "memory");
}

/*
 * The flight recorder: the kernel's message buffer (10B329: the static
 * struct msgbuf at 0x802e8ef8) followed into gpu_ramlog every 100 ms, with a
 * heartbeat every 2 s, so a freeze shows its last moments and whether the
 * kernel was still running.
 */
int spmi_read(uint8_t sid, uint16_t addr, uint8_t *val);        /* kext/msmfb */
extern volatile uint32_t sd_stats[6];                           /* the same: sdblk.c */
#define KMSGBUF ((volatile uint32_t *)0x802e8ef8u)   /* magic, size, write index, read index, buffer */
#include "watch.c"
/*
 * iOS's sandbox lets apps open user clients by class name, Apple's names:
 * Calendar was refused "MSMFramebufferUserClient" and UIKit's screen snapshot
 * then released a surface it never got (2026-12-22). Apple's class of the
 * allowed name is in the kernel too, so ours cannot be registered as that;
 * instead our two client classes report it (OSMetaClass +0xc, the name's
 * OSSymbol, all getClassName reads). 1 when both are done.
 */
static int sandbox_names(void)
{
    static const char *const ours[2] = { "MSMFramebufferUserClient", "MSMGPUClient" };
    static uint8_t done;
    for (int i = 0; i < 2; i++) {
        void **meta = done & (1u << i) ? 0 : OSMetaClass_getMetaClassWithName(OSSymbol_withCStringNoCopy(ours[i]));
        const char *now = meta ? OSMetaClass_getClassName(meta) : 0;
        if (!now || now[0] != 'M')
            continue;
        meta[3] = (void *)(uintptr_t)OSSymbol_withCStringNoCopy("IOMobileFramebufferUserClient");
        done |= (uint8_t)(1u << i);
        IOLog("msmgpu: %s goes by %s\n", ours[i], OSMetaClass_getClassName(meta));
    }
    return done == 3;
}

static void recorder(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    int ok = KMSGBUF[0] == 0x063061u && KMSGBUF[1] >= 256u && KMSGBUF[1] <= 0x400000u && KMSGBUF[2] < KMSGBUF[1];
    uint32_t r = ok ? (KMSGBUF[2] + 1u) % KMSGBUF[1] : 0;
    char out[128];
    gpu_ramlog(ok ? "[recorder on]\n" : "[recorder: no message buffer]\n");
    for (uint32_t t = 0;; t++) {
        watch_alive();
        static int named;
        if (!named)
            named = sandbox_names();
        if (ok) {
            const volatile char *b = (const volatile char *)(uintptr_t)KMSGBUF[4];
            uint32_t n = 0, w = KMSGBUF[2];
            while (r != w) {
                char c = b[r];
                r = r + 1u < KMSGBUF[1] ? r + 1u : 0;
                if (c)
                    out[n++] = c;
                if (n == sizeof out - 1u || (r == w && n)) {
                    out[n] = 0;
                    gpu_ramlog(out);
                    n = 0;
                }
            }
            if (n) {
                out[n] = 0;
                gpu_ramlog(out);
            }
        }
        if (t % 20u == 0) {
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            /* PM8916 S1 (CX) and L3 (MX) set points: stock Android has S1 at
             * 37 for 310 MHz, 3f for 400 MHz, L3 at 49; S2 (CPUs) at 38 for
             * 800 MHz, 40 for 998, 43 for 1094, 47 for 1210 (CPR on). */
            uint8_t cx = 0, mx = 0, apc = 0;
            spmi_read(1, 0x1441, &cx);
            spmi_read(1, 0x4241, &mx);
            spmi_read(1, 0x1741, &apc);
            snprintf(out, sizeof out, "[hb %u ms gpu %u/%u st %08x port %x cx %02x mx %02x cpu %02x]\n",
                     (uint32_t)(ns / 1000000u), h.seqno, gpu_hw_retired(), h.up ? h.gpu[RBBM_STATUS] : 0,
                     R(BIMC_GPU_RCGR + 4), cx, mx, apc);
            gpu_ramlog(out);
            /* iOS's free pages, the card's requests (asked/done), KB read and written,
             * ms spent, and how long the one in hand has taken (kext/msmfb/sdblk.c) */
            uint32_t t0 = sd_stats[5], now = (uint32_t)mach_absolute_time();     /* 19.2 MHz */
            snprintf(out, sizeof out, "[free %u sd %u/%u r %u w %u KB busy %u now %u]\n", *(volatile uint32_t *)0x80326304u,
                     sd_stats[0], sd_stats[1], sd_stats[2] / 2u, sd_stats[3] / 2u, sd_stats[4] / 75u, t0 ? (now - t0) / 19200u : 0);
            gpu_ramlog(out);
            gpu_hang_check();
#ifdef REC_REBOOT               /* seconds: a test build that comes back to fastboot by itself */
            if (t >= REC_REBOOT * 10u) {    /* rounds of 100 ms from the recorder's start: the clock runs in fastboot too */
                volatile uint32_t *imem = (volatile uint32_t *)ml_io_map(0x08600000u, 0x1000);
                volatile uint32_t *ps = (volatile uint32_t *)ml_io_map(0x004ab000u, 0x1000);
                gpu_ramlog("[recorder: to fastboot]\n");
                imem[0x65c / 4] = 0x77665500u;
                __asm__ volatile("dsb sy" ::: "memory");
                ps[0] = 0;
                __asm__ volatile("dsb sy" ::: "memory");
            }
#endif
        }
        IOSleep(100);
    }
}

#ifdef STRESS
#include "stress.c"
#endif

#ifdef LAT
#include "lat.c"
#endif

#ifdef GSTRESS
#include "gpustress.c"
#endif

#ifdef WCN
#include "wcnss.c"
#endif

void gpu_recorder_start(void)
{
    void *th = 0;
    kernel_thread_start(recorder, 0, &th);
#ifdef STRESS
    st_start();
#endif
#ifdef LAT
    lat_start();
#endif
#ifdef GSTRESS
    gs_start();
#endif
#ifdef WCN
    wcn_start();
#endif
}

#ifdef GPU_LAB
#include "gpulab.c"
#endif
