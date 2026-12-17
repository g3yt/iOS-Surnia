/*
 * Chooses the scanout LK left running (portable; host-tested).
 *
 * LK's continuous splash programs one source pipe with the physical
 * address of its framebuffer and leaves the mixer, interface and panel
 * running. Nothing about the panel is assumed: the pipe registers give
 * the size, the stride, bytes per pixel and the byte order.
 */
#include "mdp.h"
#include "soc.h"

static const char *const pipe_names[MDP_NPIPES] = { "VIG0", "RGB0", "RGB1", "DMA0" };

/* CTL LAYER bitfield position of each pipe's mixer stage (mdp5.xml). */
static const uint8_t stage_shift[MDP_NPIPES] = { 0, 9, 12, 18 };

const char *mdp_pipe_name(int pipe)
{
    return (pipe >= 0 && pipe < MDP_NPIPES) ? pipe_names[pipe] : "?";
}

int mdp_pick_scanout(const struct mdp_snapshot *s, const struct memmap *m, struct mdp_scanout *out)
{
    if (!s->clocks_on)
        return MDP_PICK_NO_CLOCKS;
    /* MDP5 major 1 (minor 6 on msm8916): anything else is not the block we expect. */
    if ((s->hw_version >> 28) != 1)
        return MDP_PICK_BAD_HW;

    int best = -1;
    uint64_t best_score = 0;
    struct mdp_scanout cand, chosen;

    for (int i = 0; i < MDP_NPIPES; i++) {
        const struct mdp_pipe_regs *p = &s->pipe[i];
        uint32_t w = p->src_size & 0xFFFF, h = p->src_size >> 16;
        if (!w || !h) {
            w = p->src_img_size & 0xFFFF;
            h = p->src_img_size >> 16;
        }
        uint32_t cpp = ((p->src_format >> 9) & 3) + 1;
        uint32_t stride = p->stride_a & 0xFFFF;
        uint32_t x = p->src_xy & 0xFFFF, y = p->src_xy >> 16;

        if (!p->src0_addr || w < 16 || h < 16 || w > 4096 || h > 4096)
            continue;
        if (cpp < 2 || stride < w * cpp)
            continue;
        if (p->op_mode & 1)       /* BWC_EN: compressed, cannot draw into it */
            continue;
        if ((p->src_format >> 19) & 3) /* FETCH_TYPE != interleaved */
            continue;

        uint64_t addr = (uint64_t)p->src0_addr + (uint64_t)y * stride + (uint64_t)x * cpp;
        uint64_t bytes = (uint64_t)stride * (h - 1) + (uint64_t)w * cpp;
        if (m && m->nram) {
            if (!memmap_in_ram(m, addr, bytes))
                continue;
        } else if (addr < DRAM_BASE || addr + bytes > DRAM_END) {
            continue;
        }

        cand.pipe = i;
        cand.addr = (uint32_t)addr;
        cand.width = w;
        cand.height = h;
        cand.stride = stride;
        cand.cpp = cpp;
        cand.unpack = p->src_unpack;
        cand.src_format = p->src_format;
        cand.out_w = p->out_size & 0xFFFF;
        cand.out_h = p->out_size >> 16;
        cand.staged = ((s->ctl0_layer0 >> stage_shift[i]) & 7) != 0;
        cand.cmd_mode = (s->ctl0_op & MDP_CTL_OP_CMD_MODE) != 0;
        cand.timing_engine_on = s->intf1_timing_en & 1;
        cand.flips = p->op_mode & ((1u << 13) | (1u << 14));

        /* Staged pipes win; among equals, the largest surface. */
        uint64_t score = (uint64_t)w * h + (cand.staged ? (1ull << 40) : 0);
        if (score > best_score) {
            best_score = score;
            best = i;
            chosen = cand;
        }
    }
    if (best < 0)
        return MDP_PICK_NONE;
    *out = chosen;
    return 0;
}
