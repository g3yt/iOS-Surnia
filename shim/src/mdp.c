/* MDP5 register access (device only). */
#include "io.h"
#include "lib.h"
#include "mdp.h"
#include "soc.h"

static const uint32_t pipe_base[MDP_NPIPES] = {
    MDP_PIPE_VIG0, MDP_PIPE_RGB0, MDP_PIPE_RGB1, MDP_PIPE_DMA0
};

void mdp_read_snapshot(struct mdp_snapshot *s)
{
    k_memset(s, 0, sizeof(*s));

    /*
     * The GCC branch registers are always accessible. The MDP registers are
     * not: with the MDSS AHB clock gated, a read stalls the bus and the CPU
     * never returns. So the MDP is only touched when LK left it clocked.
     */
    s->cbcr_ahb = readl(GCC_MDSS_AHB_CBCR);
    s->cbcr_axi = readl(GCC_MDSS_AXI_CBCR);
    s->cbcr_mdp = readl(GCC_MDSS_MDP_CBCR);
    s->clocks_on = !(s->cbcr_ahb & GCC_CBCR_CLK_OFF) && !(s->cbcr_mdp & GCC_CBCR_CLK_OFF);
    if (!s->clocks_on)
        return;

    s->hw_version = readl(MDP_HW_VERSION);
    if ((s->hw_version >> 28) != 1)
        return;

    s->ctl0_layer0 = readl(MDP_CTL0 + MDP_CTL_LAYER0);
    s->ctl0_op = readl(MDP_CTL0 + MDP_CTL_OP);
    s->intf1_timing_en = readl(MDP_INTF1 + MDP_INTF_TIMING_ENGINE_EN);

    for (int i = 0; i < MDP_NPIPES; i++) {
        uint32_t b = pipe_base[i];
        struct mdp_pipe_regs *p = &s->pipe[i];
        p->src_size = readl(b + SSPP_SRC_SIZE);
        p->src_img_size = readl(b + SSPP_SRC_IMG_SIZE);
        p->src_xy = readl(b + SSPP_SRC_XY);
        p->out_size = readl(b + SSPP_OUT_SIZE);
        p->out_xy = readl(b + SSPP_OUT_XY);
        p->src0_addr = readl(b + SSPP_SRC0_ADDR);
        p->stride_a = readl(b + SSPP_SRC_STRIDE_A);
        p->src_format = readl(b + SSPP_SRC_FORMAT);
        p->src_unpack = readl(b + SSPP_SRC_UNPACK);
        p->op_mode = readl(b + SSPP_SRC_OP_MODE);
    }
}

void mdp_kick(const struct mdp_scanout *so)
{
    /*
     * Video mode fetches the buffer every frame by itself. Command mode
     * panels keep their own copy, so each update needs one CTL start,
     * which is what LK's command-mode path writes too.
     */
    if (so && so->cmd_mode)
        writel(1, MDP_CTL0 + MDP_CTL_START);
}

void mdp_retarget_xrgb8888(struct mdp_scanout *so, uint32_t addr, uint32_t stride)
{
    mdp_retarget(so, addr, stride, MDP_UNPACK_XRGB8888);
}

void mdp_retarget(struct mdp_scanout *so, uint32_t addr, uint32_t stride, uint32_t unpack)
{
    static const uint32_t flush_bit[MDP_NPIPES] = {
        MDP_FLUSH_VIG0, MDP_FLUSH_RGB0, MDP_FLUSH_RGB1, MDP_FLUSH_DMA0
    };
    uint32_t b = pipe_base[so->pipe];
    /* SRC_FORMAT: G/B/R/A 8 bpc, no alpha blend, cpp 4, 4 elements, tight. */
    uint32_t fmt = so->src_format & ~(0xFFu | (1u << 8) | (3u << 9) | (3u << 12));
    fmt |= 0xFFu | (3u << 9) | (3u << 12) | (1u << 17);
    writel(addr, b + SSPP_SRC0_ADDR);
    writel((readl(b + SSPP_SRC_STRIDE_A) & 0xFFFF0000u) | stride, b + SSPP_SRC_STRIDE_A);
    writel(fmt, b + SSPP_SRC_FORMAT);
    writel(unpack, b + SSPP_SRC_UNPACK);
    writel(flush_bit[so->pipe], MDP_CTL0 + MDP_CTL_FLUSH);
    so->addr = addr;
    so->stride = stride;
    so->cpp = 4;
    so->unpack = unpack;
    so->src_format = fmt;
    mdp_kick(so);
}

int mdp_vig_check(const struct mdp_scanout *so, struct mdp_vig_plan *p)
{
    uint32_t w[MDP_SMP_REGS], r[MDP_SMP_REGS];
    for (int i = 0; i < MDP_SMP_REGS; i++) {
        w[i] = readl(MDP_SMP_ALLOC_W(i));
        r[i] = readl(MDP_SMP_ALLOC_R(i));
    }
    int rc = mdp_vig_plan(so, readl(MDP_CTL0 + MDP_CTL_LAYER0), w, r, p);
    if (rc) {
        /* Keep what was read, for the caller's log. */
        for (int i = 0; i < MDP_SMP_REGS; i++) {
            p->alloc_w[i] = w[i];
            p->alloc_r[i] = r[i];
        }
        p->layer0 = readl(MDP_CTL0 + MDP_CTL_LAYER0);
    }
    return rc;
}

void mdp_vig_switch(struct mdp_scanout *so, const struct mdp_vig_plan *p, uint32_t addr, uint32_t stride,
                    uint32_t unpack, uint32_t src_w, uint32_t src_h, uint32_t step_x, uint32_t step_y)
{
    static const uint32_t flush_bit[MDP_NPIPES] = {
        MDP_FLUSH_VIG0, MDP_FLUSH_RGB0, MDP_FLUSH_RGB1, MDP_FLUSH_DMA0
    };
    uint32_t from = pipe_base[so->pipe], v = MDP_PIPE_VIG0;
    uint32_t size = (src_h & 0xFFFFu) << 16 | (src_w & 0xFFFFu);
    /* Same format as mdp_retarget: 8 bpc, cpp 4, 4 elements, tight. */
    uint32_t fmt = so->src_format & ~(0xFFu | (1u << 8) | (3u << 9) | (3u << 12));
    fmt |= 0xFFu | (3u << 9) | (3u << 12) | (1u << 17);

    /* VIG0, as mainline's mdp5_hwpipe_mode_set writes a pipe (all of these
     * are double-buffered: nothing shows before the CTL flush). */
    writel(size, v + SSPP_SRC_IMG_SIZE);
    writel(size, v + SSPP_SRC_SIZE);
    writel(0, v + SSPP_SRC_XY);
    writel(readl(from + SSPP_OUT_SIZE), v + SSPP_OUT_SIZE);
    writel(readl(from + SSPP_OUT_XY), v + SSPP_OUT_XY);
    writel(fmt, v + SSPP_SRC_FORMAT);
    writel(unpack, v + SSPP_SRC_UNPACK);
    writel(readl(from + SSPP_SRC_OP_MODE) & ((1u << 13) | (1u << 14)), v + SSPP_SRC_OP_MODE);
    writel(0, v + SSPP_SRC_ADDR_SW_STATUS);
    writel(readl(from + SSPP_FETCH_CONFIG), v + SSPP_FETCH_CONFIG);
    /* FIFO watermarks at 1/4, 2/4, 3/4 of VIG0's pool (mdp5_smp.c): 16-byte entries. */
    uint32_t wm = p->blocks * (MDP_SMP_BLOCK_SIZE / 16u) / 4u;
    writel(wm, v + SSPP_REQPRIO_FIFO_WM_0);
    writel(wm * 2u, v + SSPP_REQPRIO_FIFO_WM_1);
    writel(wm * 3u, v + SSPP_REQPRIO_FIFO_WM_2);
    writel(step_x, v + SSPP_SCALE_PHASE_STEP_X);
    writel(step_y, v + SSPP_SCALE_PHASE_STEP_Y);
    writel(step_x, v + SSPP_SCALE_CR_PHASE_STEP_X);
    writel(step_y, v + SSPP_SCALE_CR_PHASE_STEP_Y);
    writel(0, v + SSPP_SCALE_INIT_PHASE_X);
    writel(0, v + SSPP_SCALE_INIT_PHASE_Y);
    writel(0, v + SSPP_DECIMATION);
    /* Bilinear on every component (RGB has no subsampled planes: 1 and 2
     * are B and R). Run 80 used PCMN, mainline's downscale filter, and the
     * panel showed nothing; bilinear needs no coefficient table. Steps of
     * 0: no scaling (boot-arg msmfb_tall=2, the A/B test). */
    writel(step_x ? SSPP_SCALE_X_EN | SSPP_SCALE_Y_EN | SSPP_SCALE_FILTERS(SSPP_FILTER_BIL) : 0,
           v + SSPP_SCALE_CONFIG);
    /* CSC off and both its formats RGB. Mainline clears only CSC_1_EN;
     * runs 80-81 read back 0x40000 (source = YUV) left in VIG0, and VIG0
     * then put nothing of iOS's frame on the panel, scaled or not. */
    writel(readl(v + SSPP_VIG_OP_MODE) & ~SSPP_VIG_OP_MODE_CSC_ALL, v + SSPP_VIG_OP_MODE);
    writel(stride, v + SSPP_SRC_STRIDE_A);
    writel(addr, v + SSPP_SRC0_ADDR);

    /* Free blocks to VIG0 (LK's pipe keeps its own), then VIG0 into the
     * RGB pipe's mixer stage and the RGB pipe out, landing together. */
    for (int i = 0; i < MDP_SMP_REGS; i++) {
        writel(p->alloc_w[i], MDP_SMP_ALLOC_W(i));
        writel(p->alloc_r[i], MDP_SMP_ALLOC_R(i));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    writel(p->layer0, MDP_CTL0 + MDP_CTL_LAYER0);
    writel(MDP_FLUSH_VIG0 | flush_bit[so->pipe] | MDP_FLUSH_LM0 | MDP_FLUSH_CTL, MDP_CTL0 + MDP_CTL_FLUSH);

    so->pipe = MDP_VIG0;
    so->addr = addr;
    so->stride = stride;
    so->cpp = 4;
    so->unpack = unpack;
    so->src_format = fmt;
    mdp_kick(so);
}
