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

#endif
