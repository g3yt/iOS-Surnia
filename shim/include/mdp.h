/* MDP5 (MSM8916, v1.6) continuous-splash discovery. */
#ifndef SURNIA_MDP_H
#define SURNIA_MDP_H

#include <stdint.h>
#include "memmap.h"

enum { MDP_VIG0, MDP_RGB0, MDP_RGB1, MDP_DMA0, MDP_NPIPES };

struct mdp_pipe_regs {
    uint32_t src_size, src_img_size, src_xy, out_size, out_xy;
    uint32_t src0_addr, stride_a, src_format, src_unpack, op_mode;
};

struct mdp_snapshot {
    int clocks_on;
    uint32_t cbcr_ahb, cbcr_axi, cbcr_mdp;
    uint32_t hw_version;
    uint32_t ctl0_layer0, ctl0_op;
    uint32_t intf1_timing_en;
    struct mdp_pipe_regs pipe[MDP_NPIPES];
};

struct mdp_scanout {
    int pipe;
    uint32_t addr;          /* physical address of the first visible pixel */
    uint32_t width, height, stride, cpp, unpack, src_format;
    uint32_t out_w, out_h;
    int staged;             /* pipe is staged on mixer 0 by CTL0 */
    int cmd_mode;           /* DSI command mode: needs a CTL start per update */
    int timing_engine_on;   /* INTF1 is scanning (video mode) */
    uint32_t flips;         /* SRC_OP_MODE flip bits, reported only */
};

#define MDP_PICK_NO_CLOCKS  (-1)
#define MDP_PICK_BAD_HW     (-2)
#define MDP_PICK_NONE       (-3)

/* Device only: reads clocks, then (only if they are on) the MDP registers. */
void mdp_read_snapshot(struct mdp_snapshot *s);
/* Portable: chooses the pipe LK is scanning out from. `m` may be NULL. */
int mdp_pick_scanout(const struct mdp_snapshot *s, const struct memmap *m, struct mdp_scanout *out);
/* Device only: in command mode, sends the framebuffer to the panel once. */
void mdp_kick(const struct mdp_scanout *so);
/*
 * Point the scanout pipe at a new XRGB8888 buffer (bytes B,G,R,X, as XNU's
 * video console writes them) and flush it; the change lands at the next
 * frame. Sizes and position stay as LK set them.
 */
void mdp_retarget_xrgb8888(struct mdp_scanout *so, uint32_t addr, uint32_t stride);
/* The same for any 4-byte format: `unpack` is the SRC_UNPACK byte order. */
void mdp_retarget(struct mdp_scanout *so, uint32_t addr, uint32_t stride, uint32_t unpack);
#define MDP_UNPACK_XRGB8888 0x03020001u   /* ELEM0=B ELEM1=G ELEM2=R ELEM3=A */
const char *mdp_pipe_name(int pipe);

/*
 * Moving the scanout from LK's RGB pipe to VIG0, the only pipe on msm8x16
 * with a scaler, so a frame larger than the panel is scaled onto it.
 * VIG0 gets SMP blocks of its own from the free ones (LK's pipe keeps its
 * blocks, so it fetches undisturbed until the flush lands), takes over the
 * RGB pipe's mixer stage, and the RGB pipe is unstaged, in one CTL flush.
 */
#define MDP_SMP_REGS 3
struct mdp_vig_plan {
    uint32_t alloc_w[MDP_SMP_REGS], alloc_r[MDP_SMP_REGS];  /* as they will be written */
    uint32_t blocks;        /* SMP blocks given to VIG0 */
    uint32_t from_blocks;   /* SMP blocks LK's pipe holds */
    uint32_t layer0;        /* CTL0 LAYER0 as it will be written */
    uint32_t stage;         /* the mixer stage VIG0 takes over */
};
#define MDP_VIG_NOT_RGB  (-1)   /* scanout is not a staged RGB pipe in video mode */
#define MDP_VIG_BUSY     (-2)   /* VIG0 is staged or holds SMP blocks already */
#define MDP_VIG_NO_SMP   (-3)   /* LK's pipe holds no SMP blocks: client ids unconfirmed */
#define MDP_VIG_NO_FREE  (-4)   /* no free SMP block */
/* Portable: plans the move from the registers' current values. 0 or MDP_VIG_*. */
int mdp_vig_plan(const struct mdp_scanout *so, uint32_t ctl0_layer0, const uint32_t alloc_w[MDP_SMP_REGS],
                 const uint32_t alloc_r[MDP_SMP_REGS], struct mdp_vig_plan *p);
/* Device only, reads registers only: mdp_vig_plan on the live values. */
int mdp_vig_check(const struct mdp_scanout *so, struct mdp_vig_plan *p);
/*
 * Device only: programs VIG0 to fetch src_w x src_h from addr and scale it
 * to the RGB pipe's output rectangle, applies the plan and flushes; the
 * change lands at the next frame. so->pipe becomes MDP_VIG0, so later
 * mdp_retarget calls move VIG0. step_x/y: fb_phase_step-style 1.0 = 1 << 21;
 * both 0: no scaling (VIG0 fetches src_w x src_h as it is).
 */
void mdp_vig_switch(struct mdp_scanout *so, const struct mdp_vig_plan *p, uint32_t addr, uint32_t stride,
                    uint32_t unpack, uint32_t src_w, uint32_t src_h, uint32_t step_x, uint32_t step_y);

#endif
