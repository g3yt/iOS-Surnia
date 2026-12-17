/* Device side of the kernel loader (shim/src/xnu.c). */
#ifndef SURNIA_XNU_DEV_H
#define SURNIA_XNU_DEV_H
#include "fb.h"
#include "fdt.h"
#include "mdp.h"
#include "xnu.h"

struct xnu_stage {
    struct macho_image k;
    struct xnu_plan p;
    struct xnu_video video;
    struct xnu_dt_params dtp;
    const char *bootargs;
    uint32_t smp_cpu1;   /* 1 = core 1 is parked and goes to iOS (smp.h): xnu_finish edits the tree */
};

/*
 * Parse, place and copy the kernel and device tree into their final RAM.
 * fill: word written over all kernel memory first (0 normally; a pattern
 * shows which words the kernel never wrote). Segments and their zero tails
 * are copied over it.
 */
/*
 * The root filesystem image: either the bytes themselves (copied into place),
 * or an LZMA payload entry ("SRNLZMA1", size, CRC, stream) decoded straight
 * into place, which needs a split layout (xnu.h; the caller has the MMU and
 * D-cache on for it, see mmu.h).
 */
struct xnu_root {
    const uint8_t *data;
    uint32_t size;
    int lzma;
};
int xnu_stage(struct xnu_stage *st, const uint8_t *kernel, uint32_t ksize, const uint8_t *dtree,
              uint32_t dsize, const struct xnu_root *root, const struct xnu_split *split,
              const struct memmap *m, const char *bootargs, uint32_t fill);
/* Switch the panel to an XRGB8888 buffer for the kernel (fb is redirected too). */
int xnu_setup_video(struct xnu_stage *st, const struct dt_info *dt, struct mdp_scanout *so,
                    struct fb *fb);
/* Device tree fixups and boot_args, once the video buffer is known. */
int xnu_finish(struct xnu_stage *st);
void xnu_record_write(volatile struct xnu_record *r, const struct xnu_stage *st, uint32_t boot_count,
                      uint32_t watchdog_s);
__attribute__((noreturn)) void xnu_handoff(const struct xnu_stage *st, uint32_t watchdog_s,
                                           volatile struct xnu_record *r);
/* Report a previous kernel run; returns 1 if there was one to report. */
/* Status-bar text (main.c). */
void shim_status(const char *text);

/* kernel/ksize: the kernel file from the payload (for the __DATA comparison), or NULL. */
/* peek: up to 4 kernel VAs to walk and dump (0 = unused), or NULL. */
int xnu_postmortem(volatile struct xnu_record *r, const uint8_t *kernel, uint32_t ksize, const uint32_t *peek);
/* The kernel's panic log decoded from /pram by the post-mortem, or NULL. */
const char *xnu_panic_log(uint32_t *len);

#endif
