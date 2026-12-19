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
 */
#include "kern.h"
#include "msmaudio.h"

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

static struct {
    uint32_t gdsc_before, rcg_cfg_before, br_before[NBR];
    uint32_t gdsc_on, rcg_cmd, br_after[NBR];
    uint32_t hw_version, status, regs[8];
    int stage;      /* how far it got: 1 mapped, 2 GDSC on, 3 clocks on, 4 GPU read, 5 off again */
    int done;
} g;

#define R(off) (*(volatile uint32_t *)((volatile uint8_t *)gcc + (off)))

void gpu_probe(void)
{
    volatile uint32_t *gcc = (volatile uint32_t *)ml_io_map(GCC_PHYS, GCC_LEN);
    volatile uint32_t *gpu = (volatile uint32_t *)ml_io_map(GPU_PHYS, 0x1000);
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

off:
    /* Back to how it was: branches off, then the power domain collapsed. */
    for (unsigned i = 0; i < NBR; i++)
        if (!(g.br_before[i] & BR_ON))
            R(branches[i]) &= ~BR_ON;
    if (g.gdsc_before & GDSC_COLLAPSE)
        R(GDSCR) |= GDSC_COLLAPSE;
    if (g.stage == 4)
        g.stage = 5;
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
    if (g.stage >= 4)
        IOLog("msmgpu: RBBM_HW_VERSION %08x RBBM_STATUS %08x; dwords 0-7: %08x %08x %08x %08x %08x %08x %08x %08x\n",
              g.hw_version, g.status, g.regs[0], g.regs[1], g.regs[2], g.regs[3], g.regs[4], g.regs[5], g.regs[6],
              g.regs[7]);
}
