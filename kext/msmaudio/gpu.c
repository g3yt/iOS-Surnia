/*
 * GPU stage G0a (docs/GPU-PLAN.md): power the Adreno 306 up, read its
 * identity and status registers, power it down again.
 *
 * From mainline gcc-msm8916.c / msm8916.dtsi:
 *  - OXILI_GDSC, GDSCR at GCC+0x5901c: bit 0 SW_COLLAPSE (1 = off), bit 31
 *    PWR_ON; gdsc.c programs the wait fields (bits 23:12) first.
 *  - gfx3d_clk_src, an RCG2 at GCC+0x59000 (CMD; CFG +4 = src << 8 | 2*div-1).
 *    Source 0 = XO: 19.2 MHz, the slowest and safest rate (the GPU OPPs are
 *    19.2 MHz and 400 MHz).
 *  - Branches (bit 0 enable, bit 31 CLK_OFF): oxili_gfx3d 0x59020,
 *    oxili_gmem 0x59024, oxili_ahb 0x59028, bimc_gfx 0x31024, bimc_gpu
 *    0x31040.
 *  - GPU registers at 0x01c00000 (0x20000). RBBM_HW_VERSION is dword 0,
 *    RBBM_STATUS dword 0x30.
 *
 * An AHB read of an unclocked or unpowered block can hang the bus, so the
 * GPU is read only when the GDSC says powered and every branch says running.
 *
 * Run G0a (2026-12-19): all of that works; RBBM_HW_VERSION 00060000.
 *
 * G0b, the command processor (mainline a3xx_gpu.c a3xx_hw_init/me_init for
 * the A306): VBIF and RBBM setup, CP protection, the PM4 and PFP microcode
 * (linux-firmware a300_pm4.fw / a300_pfp.fw, word 0 skipped, embedded from
 * out/audio/gpufw.h), a 4 KB ring in contiguous memory at its physical
 * address, then two steps: CP_ME_INIT (RPTR reaching WPTR = the CP fetched
 * from RAM) and a type-0 write of CP_SCRATCH_REG2 (the fence). Nothing asks
 * the GPU to write memory, so a wrong SMMU setting cannot corrupt anything.
 * Interrupts stay masked (no handler); every wait has a timeout; the CP is
 * halted and the GPU powered down at the end.
 *
 * Run G0b (2026-12-19): stage 8. ME_INIT fetched in 10 us, the fence
 * register written; both SMMU context banks have SCTLR 30000000 (M = 0:
 * bypass, the GPU uses physical addresses).
 *
 * G0c: the GPU writes memory, at the end of the ring's own page: a
 * CP_MEM_WRITE, then the fence a3xx uses (CP_EVENT_WRITE CACHE_FLUSH_TS,
 * without its IRQ bit). Stage 9 = both words arrived.
 *
 * The GPU's SMMU (0x01f08000; context banks GFX3D_USER +0x1000 and
 * GFX3D_PRIV +0x2000, non-secure pages) is read first, with its clocks voted
 * on (GCC+0x4500c bits 12 cfg and 2 tcu): SCTLR bit 0 says whether TZ left
 * translation on, FSR/FAR say whether the ring fetch faulted.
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

#define CP_ME_HALT             (1u << 28)
#define CP_ME_INIT             0x48u
#define PKT0(reg, n)           ((((n) - 1u) << 16) | (reg))
#define PKT3(op, n)            (0xC0000000u | (((n) - 1u) << 16) | ((op) << 8))
#define FENCE_VALUE            0x600DF00Du
#define CP_MEM_WRITE           0x3du
#define CP_EVENT_WRITE         0x46u
#define CACHE_FLUSH_TS         0x04u
#define MEMW_VALUE             0xC0FFEE01u
#define TS_VALUE               0xC0FFEE02u
#define MEMW_WORD              0x3F0u      /* dword index in the ring page; the ring itself ends long before */
#define RING_BYTES             4096u
#define RB_CNTL_BUFSZ          9u         /* log2(4096 / 8) */
#define RB_CNTL_BLKSZ          2u         /* log2(32 / 8) */
#define RB_CNTL_NO_UPDATE      (1u << 27)

#define SMMU_PHYS              0x01f08000u
#define SMMU_VOTE              0x4500c    /* GCC APCS_SMMU_CLOCK_BRANCH_ENA_VOTE */
#define SMMU_VOTE_BITS         ((1u << 12) | (1u << 2))
#define SMMU_CFG_HALT          0x12038
#define SMMU_TCU_HALT          0x12020

static struct {
    uint32_t gdsc_before, rcg_cfg_before, br_before[NBR];
    uint32_t gdsc_on, rcg_cmd, br_after[NBR];
    uint32_t hw_version, status, regs[8];
    uint32_t smmu_halt[2], cb[2][3];      /* per context bank: SCTLR, FSR, FAR */
    uint32_t cb_after[2][3];
    uint32_t ring_phys, wptr1, rptr1, us1, wptr2, rptr2, us2, scratch;
    uint32_t wptr3, rptr3, us3, memw, ts;
    uint32_t cp_stat, me_status, rbbm_status, hw_fault, protect_status, int0, ahb_err;
    int stage;      /* 1 mapped, 2 GDSC on, 3 clocks on, 4 GPU read, 5 SMMU read, 6 microcode in,
                       7 ME_INIT fetched, 8 fence written; +10 = powered down again after */
    int done;
} g;

static void smmu_read(volatile uint32_t *smmu, uint32_t out[2][3])
{
    for (int b = 0; b < 2; b++) {
        volatile uint32_t *cb = (volatile uint32_t *)((volatile uint8_t *)smmu + 0x1000u * (b + 1));
        out[b][0] = cb[0x00 / 4];
        out[b][1] = cb[0x58 / 4];
        out[b][2] = cb[0x60 / 4];
    }
}

/* Waits until the CP's read pointer reaches wptr; returns the microseconds taken (or ~0). */
static uint32_t wait_rptr(volatile uint32_t *gpu, uint32_t wptr)
{
    for (uint32_t us = 0; us < 100000u; us += 10) {
        if (gpu[CP_RB_RPTR] == wptr)
            return us;
        IODelay(10);
    }
    return ~0u;
}

static void cp_run(volatile uint32_t *gpu, volatile uint32_t *gcc_unused)
{
    (void)gcc_unused;
    /* a3xx_hw_init, the A306 branches */
    gpu[VBIF_RR_QOS_ARB] = 0x0003;
    gpu[VBIF_OUT_RD_LIM_CONF0] = 0x0000000a;
    gpu[VBIF_OUT_WR_LIM_CONF0] = 0x0000000a;
    gpu[RBBM_GPU_BUSY_MASKED] = 0xffffffffu;
    gpu[RBBM_SP_HYST_CNT] = 0x10;
    gpu[RBBM_WAIT_IDLE_CLOCKS] = 0x10;
    gpu[RBBM_AHB_CTL0] = 0x00000001;
    gpu[RBBM_AHB_CTL1] = 0xa6ffffffu;
    gpu[RBBM_RBBM_CTL] = 0x00030000;
    gpu[RBBM_IFACE_HANG_INT] = 0x00010fff;
    gpu[UCHE_CACHE_MODE_CTL] = 0x00000001;
    gpu[RBBM_CLOCK_CTL] = 0xaaaaaaaau;
    gpu[RBBM_PERFCTR_CTL] = 0x01;
    gpu[RBBM_INT_0_MASK] = 0;              /* polled: no interrupt handler */

    uint32_t phys = 0;
    uint32_t *ring = (uint32_t *)IOMallocContiguous(RING_BYTES, RING_BYTES, &phys);
    if (!ring)
        return;
    g.ring_phys = phys;
    for (unsigned i = 0; i < RING_BYTES / 4; i++)
        ring[i] = 0;

    gpu[CP_RB_CNTL] = RB_CNTL_BUFSZ | (RB_CNTL_BLKSZ << 8) | RB_CNTL_NO_UPDATE;
    gpu[CP_RB_BASE] = phys;
    gpu[CP_PROTECT_CTRL] = 0x00000007;
    static const uint32_t protect[13] = { 0x63000040, 0x62000080, 0x600000cc, 0x60000108, 0x64000140,
                                          0x66000400, 0x65000700, 0x610007d8, 0x620007e0, 0x61001178,
                                          0x64001180, 0x60003300, 0x6b00c000 };
    for (int i = 0; i < 13; i++)
        gpu[CP_PROTECT0 + i] = protect[i];

    gpu[CP_DEBUG] = (1u << 27) | (1u << 25);   /* DYNAMIC_CLK_DISABLE | MIU_128BIT_WRITE_ENABLE */
    gpu[CP_ME_RAM_WADDR] = 0;
    for (unsigned i = 1; i < sizeof gpu_pm4 / 4; i++)
        gpu[CP_ME_RAM_DATA] = gpu_pm4[i];
    gpu[CP_PFP_UCODE_ADDR] = 0;
    for (unsigned i = 1; i < sizeof gpu_pfp / 4; i++)
        gpu[CP_PFP_UCODE_DATA] = gpu_pfp[i];
    gpu[CP_QUEUE_THRESHOLDS] = 2u | (6u << 8) | (14u << 16);
    g.stage = 6;

    /* Step 1: CP_ME_INIT (a3xx_me_init). */
    static const uint32_t me_init[17] = { 0x000003f7, 0, 0, 0, 0x00000080, 0x00000100, 0x00000180, 0x00006600,
                                          0x00000150, 0x0000014e, 0x00000154, 0x00000001, 0, 0, 0, 0, 0 };
    unsigned n = 0;
    ring[n++] = PKT3(CP_ME_INIT, 17u);
    for (int i = 0; i < 17; i++)
        ring[n++] = me_init[i];
    unsigned step1 = n;
    /* Step 2: the fence, a register write. */
    ring[n++] = PKT0(CP_SCRATCH_REG2, 1u);
    ring[n++] = FENCE_VALUE;
    unsigned step2 = n;
    /* Step 3: memory writes into this page. */
    ring[n++] = PKT3(CP_MEM_WRITE, 2u);
    ring[n++] = phys + MEMW_WORD * 4u;
    ring[n++] = MEMW_VALUE;
    ring[n++] = PKT3(CP_EVENT_WRITE, 3u);
    ring[n++] = CACHE_FLUSH_TS;
    ring[n++] = phys + (MEMW_WORD + 1u) * 4u;
    ring[n++] = TS_VALUE;
    flush_dcache((uint32_t)(uintptr_t)ring, RING_BYTES, 0);
    __asm__ volatile("dsb sy" ::: "memory");

    gpu[CP_ME_CNTL] = 0;                   /* run */
    gpu[CP_RB_WPTR] = step1;
    g.wptr1 = step1;
    g.us1 = wait_rptr(gpu, step1);
    g.rptr1 = gpu[CP_RB_RPTR];
    if (g.us1 != ~0u) {
        g.stage = 7;
        gpu[CP_RB_WPTR] = step2;
        g.wptr2 = step2;
        g.us2 = wait_rptr(gpu, step2);
        g.rptr2 = gpu[CP_RB_RPTR];
        for (int i = 0; i < 1000 && gpu[CP_SCRATCH_REG2] != FENCE_VALUE; i++)
            IODelay(10);
        g.scratch = gpu[CP_SCRATCH_REG2];
        if (g.scratch == FENCE_VALUE) {
            g.stage = 8;
            gpu[CP_RB_WPTR] = n;
            g.wptr3 = n;
            g.us3 = wait_rptr(gpu, n);
            g.rptr3 = gpu[CP_RB_RPTR];
            volatile uint32_t *w = (volatile uint32_t *)&ring[MEMW_WORD];
            for (int i = 0; i < 1000; i++) {
                /* Clean + invalidate: the line is clean (nothing written since
                 * the flush above), so this only drops the stale copy. */
                flush_dcache((uint32_t)(uintptr_t)w, 32, 0);
                if (w[0] == MEMW_VALUE && w[1] == TS_VALUE)
                    break;
                IODelay(10);
            }
            g.memw = w[0];
            g.ts = w[1];
            if (g.memw == MEMW_VALUE && g.ts == TS_VALUE)
                g.stage = 9;
        }
    }
    g.cp_stat = gpu[CP_STAT];
    g.me_status = gpu[CP_ME_STATUS];
    g.rbbm_status = gpu[RBBM_STATUS];
    g.hw_fault = gpu[CP_HW_FAULT];
    g.protect_status = gpu[CP_PROTECT_STATUS];
    g.int0 = gpu[RBBM_INT_0_STATUS];
    g.ahb_err = gpu[RBBM_AHB_ERROR_STATUS];

    gpu[CP_ME_CNTL] = CP_ME_HALT;
    IODelay(100);
    /* The ring stays allocated: freeing memory the CP might still fetch from
     * (if it never halted) is worse than 4 KB kept for good. */
}

#define R(off) (*(volatile uint32_t *)((volatile uint8_t *)gcc + (off)))

void gpu_probe(void)
{
    volatile uint32_t *gcc = (volatile uint32_t *)ml_io_map(GCC_PHYS, GCC_LEN);
    volatile uint32_t *gpu = (volatile uint32_t *)ml_io_map(GPU_PHYS, GPU_MAP_LEN);
    volatile uint32_t *smmu = (volatile uint32_t *)ml_io_map(SMMU_PHYS, 0x3000);
    g.done = 1;
    if (!gcc || !gpu)
        return;
    g.stage = 1;
    g.gdsc_before = R(GDSCR);
    g.rcg_cfg_before = R(GFX3D_CFG);
    for (unsigned i = 0; i < NBR; i++)
        g.br_before[i] = R(branches[i]);

    /* The power domain. */
    R(GDSCR) = (R(GDSCR) & ~GDSC_WAITS) | GDSC_WAIT_VALS;
    R(GDSCR) &= ~GDSC_COLLAPSE;
    for (int i = 0; i < 500 && !(R(GDSCR) & GDSC_PWR_ON); i++)
        IODelay(1);
    g.gdsc_on = R(GDSCR);
    if (!(g.gdsc_on & GDSC_PWR_ON))
        goto off;
    g.stage = 2;

    /* The core clock from XO, divider 1 (CFG 0x001), then the branches. */
    R(GFX3D_CFG) = (R(GFX3D_CFG) & ~0x71Fu) | 0x001u;
    R(GFX3D_CMD) |= 1u;                       /* UPDATE */
    for (int i = 0; i < 500 && (R(GFX3D_CMD) & 1u); i++)
        IODelay(1);
    for (unsigned i = 0; i < NBR; i++)
        R(branches[i]) |= BR_ON;
    int running = 1;
    for (unsigned i = 0; i < NBR; i++) {
        for (int t = 0; t < 200 && (R(branches[i]) & BR_OFF_STATUS); t++)
            IODelay(1);
        g.br_after[i] = R(branches[i]);
        if (g.br_after[i] & BR_OFF_STATUS)
            running = 0;
    }
    g.rcg_cmd = R(GFX3D_CMD);
    if (!running)
        goto off;
    g.stage = 3;

    g.hw_version = gpu[0];
    g.status = gpu[0x30];
    for (int i = 0; i < 8; i++)
        g.regs[i] = gpu[i];
    g.stage = 4;

    /* The GPU SMMU's context banks, with its clocks voted on. */
    if (smmu) {
        R(SMMU_VOTE) |= SMMU_VOTE_BITS;
        for (int t = 0; t < 200 && ((R(SMMU_CFG_HALT) | R(SMMU_TCU_HALT)) & BR_OFF_STATUS); t++)
            IODelay(1);
        g.smmu_halt[0] = R(SMMU_CFG_HALT);
        g.smmu_halt[1] = R(SMMU_TCU_HALT);
        if (!((g.smmu_halt[0] | g.smmu_halt[1]) & BR_OFF_STATUS)) {
            smmu_read(smmu, g.cb);
            g.stage = 5;
        }
    }

    cp_run(gpu, gcc);
    if (g.stage >= 5 && smmu)
        smmu_read(smmu, g.cb_after);

off:
    /* Back to how it was: branches off, then the power domain collapsed. */
    for (unsigned i = 0; i < NBR; i++)
        if (!(g.br_before[i] & BR_ON))
            R(branches[i]) &= ~BR_ON;
    if (g.gdsc_before & GDSC_COLLAPSE)
        R(GDSCR) |= GDSC_COLLAPSE;
    g.stage += 10;
    gpu_report();
}

void gpu_report(void)
{
    if (!g.done)
        return;
    IOLog("msmgpu: stage %d; before: gdsc %08x gfx3d cfg %08x br %08x %08x %08x %08x %08x\n", g.stage,
          g.gdsc_before, g.rcg_cfg_before, g.br_before[0], g.br_before[1], g.br_before[2], g.br_before[3],
          g.br_before[4]);
    IOLog("msmgpu: on: gdsc %08x gfx3d cmd %08x br %08x %08x %08x %08x %08x\n", g.gdsc_on, g.rcg_cmd,
          g.br_after[0], g.br_after[1], g.br_after[2], g.br_after[3], g.br_after[4]);
    int st = g.stage % 10;
    if (st >= 4)
        IOLog("msmgpu: RBBM_HW_VERSION %08x RBBM_STATUS %08x; dwords 0-7: %08x %08x %08x %08x %08x %08x %08x %08x\n",
              g.hw_version, g.status, g.regs[0], g.regs[1], g.regs[2], g.regs[3], g.regs[4], g.regs[5], g.regs[6],
              g.regs[7]);
    if (st >= 4)
        IOLog("msmgpu: smmu halt %08x %08x; user cb sctlr %08x fsr %08x far %08x, priv cb sctlr %08x fsr %08x far %08x\n",
              g.smmu_halt[0], g.smmu_halt[1], g.cb[0][0], g.cb[0][1], g.cb[0][2], g.cb[1][0], g.cb[1][1], g.cb[1][2]);
    if (st >= 6)
        IOLog("msmgpu: ring %08x: me_init wptr %u rptr %u (%d us), fence wptr %u rptr %u (%d us), scratch %08x\n",
              g.ring_phys, g.wptr1, g.rptr1, (int)g.us1, g.wptr2, g.rptr2, (int)g.us2, g.scratch);
    if (st >= 8)
        IOLog("msmgpu: memory writes: wptr %u rptr %u (%d us): mem_write %08x, cache_flush_ts %08x\n", g.wptr3,
              g.rptr3, (int)g.us3, g.memw, g.ts);
    if (st >= 6)
        IOLog("msmgpu: cp_stat %08x me_status %08x rbbm_status %08x hw_fault %08x protect %08x int0 %08x ahb_err %08x; "
              "after: user fsr %08x far %08x priv fsr %08x far %08x\n",
              g.cp_stat, g.me_status, g.rbbm_status, g.hw_fault, g.protect_status, g.int0, g.ahb_err, g.cb_after[0][1],
              g.cb_after[0][2], g.cb_after[1][1], g.cb_after[1][2]);
}
