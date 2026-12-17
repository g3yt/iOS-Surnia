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

/* SMP client id of each pipe's first plane (mdp5_cfg.c msm8x16_config). */
static const uint8_t smp_client[MDP_NPIPES] = { 1, 7, 8, 4 };

static uint32_t smp_byte(const uint32_t *regs, uint32_t blk)
{
    return (regs[blk / 3u] >> (8u * (blk % 3u))) & 0xFFu;
}

static void smp_set(uint32_t *regs, uint32_t blk, uint32_t client)
{
    uint32_t sh = 8u * (blk % 3u);
    regs[blk / 3u] = (regs[blk / 3u] & ~(0xFFu << sh)) | client << sh;
}

int mdp_vig_plan(const struct mdp_scanout *so, uint32_t ctl0_layer0, const uint32_t alloc_w[MDP_SMP_REGS],
                 const uint32_t alloc_r[MDP_SMP_REGS], struct mdp_vig_plan *p)
{
    if (so->pipe != MDP_RGB0 && so->pipe != MDP_RGB1)
        return MDP_VIG_NOT_RGB;
    uint32_t stage = (ctl0_layer0 >> stage_shift[so->pipe]) & 7u;
    if (!stage || so->cmd_mode || !so->timing_engine_on)
        return MDP_VIG_NOT_RGB;
    if ((ctl0_layer0 >> stage_shift[MDP_VIG0]) & 7u)
        return MDP_VIG_BUSY;

    uint32_t from = smp_client[so->pipe], vig = smp_client[MDP_VIG0];
    uint32_t held = 0, free_mask = 0, nfree = 0;
    for (uint32_t b = 0; b < MDP_SMP_BLOCKS; b++) {
        uint32_t w = smp_byte(alloc_w, b), r = smp_byte(alloc_r, b);
        if (w == vig || r == vig)
            return MDP_VIG_BUSY;
        if (w == from)
            held++;
        if (!w && !r) {
            free_mask |= 1u << b;
            nfree++;
        }
    }
    if (!held)
        return MDP_VIG_NO_SMP;
    if (!nfree)
        return MDP_VIG_NO_FREE;

    /* As many blocks as LK gave its pipe (sized for the panel's width), at
     * least 2: one 8 KiB block holds 2 lines of a 640-wide XRGB frame, and
     * the scaler reads ahead when it shrinks. */
    uint32_t want = held > 2u ? held : 2u;
    for (int i = 0; i < MDP_SMP_REGS; i++) {
        p->alloc_w[i] = alloc_w[i];
        p->alloc_r[i] = alloc_r[i];
    }
    p->blocks = 0;
    for (uint32_t b = 0; b < MDP_SMP_BLOCKS && p->blocks < want; b++) {
        if (free_mask & (1u << b)) {
            smp_set(p->alloc_w, b, vig);
            smp_set(p->alloc_r, b, vig);
            p->blocks++;
        }
    }
    p->from_blocks = held;
    p->stage = stage;
    p->layer0 = (ctl0_layer0 & ~(7u << stage_shift[so->pipe]) & ~(7u << stage_shift[MDP_VIG0])) |
                stage << stage_shift[MDP_VIG0];
    return 0;
}
