/*
 * A full-screen game's picture shown by the display itself, without backboardd's
 * copy (3.6 ms of GPU time a frame, 2026-12-23). The game draws upright, 540 x 960,
 * into memory in one piece (msmaudio's import.c, "upright"); when it is all there
 * is on screen, backboardd's engine draws nothing and says so (scan-out sync op 2),
 * and the swap of its flip buffer shows that memory instead. Called through hooks:
 * the kexts with the display and GPU drivers have no room left.
 */
#include "kern.h"
#include "msmio.h"
#include "soc.h"
#include "../msmfb/msmfb.h"
#include "../msmaudio/msmdrm.h"
#include "../msmaudio/gpusvc.h"

#define LOG(fmt, ...) IOLog("msmshow: " fmt "\n", ##__VA_ARGS__)
#define OVER 0x100u             /* scan_alt: the picture is upside down */

/* msmfb */
extern struct fbdev *scan_dev;
extern int scan_pend;
extern uint32_t scan_alt[2];
extern void (*scan_alt_pipe)(uint32_t alt, uint32_t *addr, uint32_t *stride);
void fb_scanout_fence(uint32_t k, uint32_t seq, int (*retired)(uint32_t));
/* msmaudio */
extern struct import_slot slots[];
extern uint32_t up_phys[];
extern IOReturn (*show_hook)(uint32_t index, uint32_t op);

static uint32_t now_alt, prev_alt, shown;       /* on screen, and until the panel's next frame */

/* VIG0 for the next flip (all double-buffered; the caller writes the address and
 * flushes). alt 0: iOS's own 640 x 1136 frame, scaled, as mdp_vig_switch set it. */
static void pipe(uint32_t alt, uint32_t *addr, uint32_t *stride)
{
    static uint32_t size0, img0, scale0, op0;
    static int saved;
    const uint32_t v = MDP_PIPE_VIG0;
    prev_alt = now_alt;
    now_alt = alt;
    if (alt && ++shown == 50)
        LOG("50 shown; now src %08x size %08x scale %08x op %08x out %08x, flush %08x, errors %08x", msm_readl(v + SSPP_SRC0_ADDR),
            msm_readl(v + SSPP_SRC_SIZE), msm_readl(v + SSPP_SCALE_CONFIG), msm_readl(v + SSPP_SRC_OP_MODE),
            msm_readl(v + SSPP_OUT_SIZE), msm_readl(MDP_CTL0 + MDP_CTL_FLUSH), msm_readl(MDP_BASE + 0x14u));
    if (alt) {
        *addr = up_phys[(alt & 0xffu) - 1u];
        *stride = UP_PITCH;
    }
    if (alt == prev_alt || (!alt && !saved))
        return;
    if (!saved) {
        saved = 1;
        size0 = msm_readl(v + SSPP_SRC_SIZE);
        img0 = msm_readl(v + SSPP_SRC_IMG_SIZE);
        scale0 = msm_readl(v + SSPP_SCALE_CONFIG);
        op0 = msm_readl(v + SSPP_SRC_OP_MODE);
        LOG("a game's picture goes to the display directly (iOS's: size %08x, scale %08x, op %08x)", size0, scale0, op0);
    }
    uint32_t size = UP_H << 16 | UP_W;
    msm_writel(alt ? size : size0, v + SSPP_SRC_SIZE);
    msm_writel(alt ? size : img0, v + SSPP_SRC_IMG_SIZE);
    msm_writel(alt ? 0 : scale0, v + SSPP_SCALE_CONFIG);
    msm_writel(alt & OVER ? op0 ^ (3u << 13) : op0, v + SSPP_SRC_OP_MODE);     /* flip left-right, up-down */
}

static uint32_t picture_of(uint32_t sid)
{
    uint32_t up = 0;
    gpu_lock();
    for (unsigned k = 0; k < NSLOT; k++)
        if (sid && slots[k].sid == sid)
            up = slots[k].up;
    gpu_unlock();
    return up;
}

static int on_screen(struct fbdev *d, uint32_t up)
{
    if ((now_alt & 0xffu) == up || (scan_pend && (scan_alt[scan_pend - 1] & 0xffu) == up))
        return 1;
    return (prev_alt & 0xffu) == up && d->hw_frames && msm_readl(MDP_INTF1 + MDP_INTF_FRAME_COUNT) == d->flip_frame;
}

/* op 2: flip buffer index & 1 shows surface op >> 8's picture (index bit 8: upside
 * down). op 3: waits until that picture is off the screen: the game draws there next. */
static IOReturn show(uint32_t index, uint32_t op)
{
    struct fbdev *d = scan_dev;
    uint32_t up = picture_of(op >> 8);
    if (!up || !d)
        return kIOReturnNotFound;
    if ((op & 0xffu) == 2u) {
        fb_scanout_fence(index & 1u, gpu_last_submitted(), gpu_retired);
        scan_alt[index & 1u] = up | (index & OVER);
        return kIOReturnSuccess;
    }
    for (int i = 0; i < 50; i++) {
        lck_mtx_lock(d->swap_lock);
        int busy = on_screen(d, up);
        lck_mtx_unlock(d->swap_lock);
        if (!busy)
            return kIOReturnSuccess;
        IOSleep(1);
    }
    static uint32_t late;
    if (late++ < 5)
        LOG("picture %u still on screen after 50 ms", up);
    return kIOReturnSuccess;
}

void show_init(void)
{
    scan_alt_pipe = pipe;
    show_hook = show;
}
