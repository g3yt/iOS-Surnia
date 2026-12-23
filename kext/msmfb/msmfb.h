/* MSM8916 drivers in one kext: the display service (fb.c, its user client
 * uc.c) and the SD/eMMC block devices (sdhc.c, sdblk.c). */
#ifndef MSMFB_MSMFB_H
#define MSMFB_MSMFB_H

#include <stdint.h>
#include "fbcore.h"
#include "iomap.h"
#include "kern.h"
#include "mdp.h"

#define MSMFB_BUNDLE_ID "org.surnia.driver.MSM8916"
#define MSMFB_MAX_CLIENTS 16

/* Async notification types (IOConnectSetNotificationPort). */
enum { FB_NOTIFY_VSYNC = 0, FB_NOTIFY_HOTPLUG = 1, FB_NOTIFY_CRC = 2, FB_NOTIFY_TYPES = 3 };

struct fb_uc;

struct fbdev {
    void *lock;               /* clients, vsync timer */
    void *swap_lock;          /* flip buffers, MDP pipe */

    struct mdp_scanout so;    /* the pipe LK lit (from the shim's retarget) */
    struct fb_geom g;
    uint32_t console_addr, console_stride;
    uint32_t flip_phys[4];    /* 0, 1: the flip buffers; 2, 3: fb_scanout_mix's */
    uint8_t *flip_va[4];
    void *flip_md, *flip_map;
    int front;                /* flip buffer on screen; -1: still the console */
    struct mdp_vig_plan vig;  /* tall frame: LK's pipe -> VIG0, done at the first flip */
    int vig_pending;
    int vig_noscale;          /* msmfb_tall=2: VIG0 without its scaler (A/B test) */

    int hw_frames;            /* the INTF frame counter runs */
    uint32_t lines;           /* a frame's lines, blanking included */
    uint64_t told;            /* the frame iOS last heard of */
    uint32_t frame_lo;        /* last 32-bit counter value, for widening */
    uint64_t frames;          /* vsyncs counted (hardware or timer) */
    uint32_t flip_frame;      /* counter when the last flip was written */
    uint64_t flip_time;
    uint64_t period;          /* one frame in mach absolute time */

    void *wl, *timer;
    int timer_on;

    void *surface_root;
    uint32_t swap_seq;
    uint32_t warned;          /* one-time log bits */

    uint32_t flags, debug_flags, power_state, display_device;
    uint32_t power_known;   /* a RequestPowerChange has set the backlight */
    void *bl_value;         /* OSNumber: IODisplayParameters brightness value */
    struct fb_uc *clients[MSMFB_MAX_CLIENTS];
};

/* AppleCLCD: the service QuartzCore opens (IOServiceMatching("AppleCLCD"))
 * and IOMobileFramebuffer.framework finds (IOServiceMatching(
 * "IOMobileFramebuffer")). Its metaclass descends from the family's
 * IOMobileFramebuffer metaclass for those lookups; its storage keeps room
 * for an IOMobileFramebuffer, whose methods it does not use. */
struct clcd {
    vfn *vptr;
    uint8_t base[SIZEOF_IOMFB - sizeof(vfn *)];
    struct fbdev d;
};

struct fb_uc_state {
    struct clcd *owner;
    task_t task;
    ipc_port_t port[FB_NOTIFY_TYPES];
    uint32_t vsync_ref[FB_ASYNC_REF_WORDS];
    int vsync_on;
    uint32_t hotplug_ref[FB_ASYNC_REF_WORDS];
    int hotplug_on;
};

struct fb_uc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOUSERCLIENT - sizeof(vfn *)];
    struct fb_uc_state s;
};

/* fb.c */
int fb_add_client(struct clcd *c, struct fb_uc *u);
void fb_remove_client(struct clcd *c, struct fb_uc *u);
void fb_vsync_changed(struct clcd *c);
IOReturn fb_swap(struct clcd *c, const void *rec, uint32_t len);
IOReturn fb_show_surface(struct clcd *c, uint32_t surface_id);
void fb_print_regs(struct clcd *c);
void fb_power_change(struct clcd *c, uint32_t state);

/* bl.c: the backlight. bl_power follows the display (off, or back on at the
 * last brightness); bl_brightness sets the level iOS asks for, 0..BL_MAX
 * (0 = off); bl_level is the level now. Callers hold the fbdev lock. */
#define BL_MAX 255u
void bl_power(int on);
/* bat.c: the battery thread (an IOPMPowerSource attached to provider) */
void bat_start(void *provider);
int bl_brightness(uint32_t v);
uint32_t bl_level(void);
void fb_meta_init(void);
void fb_meta_fini(void);

/* uc.c */
struct fb_uc *uc_alloc(void);
void uc_meta_init(void);
void uc_meta_fini(void);
/* Sends `args` to the client's port of `type`, if it has one. */
void uc_notify(struct fb_uc *u, int type, const uint32_t ref[FB_ASYNC_REF_WORDS],
               const uint32_t *args, uint32_t nargs);

/* sdblk.c (the SD/eMMC block device) */
void sd_meta_init(void);
void sd_meta_fini(void);
/* aesdev.c: the software IOAESAccelerator */
void aes_meta_init(void);
void aes_meta_fini(void);
/* kmod.c: storage for a class's vtable (`slots` entries), allocated when
 * the kext loads instead of kept in its image (the kext's prelinked slot
 * is fixed in size). Panics if the kernel has no memory at load. */
void *kmod_alloc(unsigned size);
vfn *kmod_vt_alloc(unsigned slots);
/* kmod.c: core 1 for iOS (shim/include/smp.h). smp_publish names `service`
 * as the parent of the CPU nodes' platform functions (before it registers);
 * smp_platform_function answers callAppleARMFunction for it: returns 1 and
 * sets *ret if the call was one of ours. */
void smp_publish(void *service);
/* The shim's secondary-CPU findings into the log (at start, and again from
 * bat.c about 60 s in, after the early log has scrolled away). */
void smp_report(void);
int smp_platform_function(const void *sym, void *p1, void *p2, IOReturn *ret);
/* rpm.c: switch an RPM-owned PMIC LDO (ldoa<ldo>) on or off, in the active
 * and sleep sets; 0 when the RPM acknowledged. Callers are serialised. */
int rpm_ldo(unsigned ldo, uint32_t uv, uint32_t ma, int on);
int rpm_vote(uint32_t type, uint32_t id, const uint32_t (*kv)[2], unsigned n);
#define rpm_ldo_on(ldo, uv, ma) rpm_ldo(ldo, uv, ma, 1)
/* ts.c: the touchscreen (MSMTouch) */
void ts_meta_init(void);
void ts_meta_fini(void);
struct mts_report;
void ts_copy_report(void *svc, struct mts_report *r);
/* tsuc.c: MSMTouchClient, the user client the HID daemon opens */
void *tsuc_alloc(void);
void tsuc_meta_init(void);
void tsuc_meta_fini(void);

#endif
