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
