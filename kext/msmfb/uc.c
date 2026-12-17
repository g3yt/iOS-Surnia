/*
 * The user client IOMobileFramebuffer.framework opens on AppleCLCD
 * (IOMobileFramebufferOpen -> IOServiceOpen type 0).
 *
 * Selector numbers and argument counts are those of iOS 6.1.3's
 * IOMobileFramebuffer.framework (the kern_* functions; scalars are 64-bit):
 *
 *   1 SwapSurface       in 2 (surface id, options)
 *   2 WaitSurface       in 2
 *   3 GetLayerDefaultSurface        out 1   unsupported: QuartzCore goes on
 *                                           without it (cbnz in IOMFBDisplay)
 *   4 SwapBegin                     out 1   swap id
 *   5 SwapEnd           struct 216          the swap record (fbcore.h)
 *   6 SwapWait          in 3
 *   7 GetID                         out 1
 *   8 GetDisplaySize                out 2   width, height
 *   9 Enable/DisableVSyncNotifications in 2 (callback, refcon; 0, 0 = off)
 *  12 RequestPowerChange in 1
 *  14 SetFlags          in 2        out 1
 *  15 SetDebugFlags     in 2        out 1
 *  18 IsMainDisplay                 out 1
 *  20 SwapSignal        in 2
 *  21 Enable/DisableHotPlugDetectNotifications in 2
 *  22 SetDisplayDevice  in 1
 *  26 printDisplayRegs
 *
 * The rest (TV out, digital out, gamma, statistics, CRC, mirroring, white
 * on black, DAC gain, line 21, dithering) concern hardware this display
 * path does not have or does not drive, and answer kIOReturnUnsupported.
 */
#include "msmfb.h"

/* IOExternalMethodArguments (version 1, 32-bit kernel). */
struct ext_args {
    uint32_t version, selector;
    ipc_port_t async_wake_port;
    void *async_reference;
    uint32_t async_reference_count;
    const uint64_t *scalar_in;
    uint32_t scalar_in_count;
    const void *struct_in;
    uint32_t struct_in_size;
    void *struct_in_desc;
    uint64_t *scalar_out;
    uint32_t scalar_out_count;
    void *struct_out;
    uint32_t struct_out_size;
    void *struct_out_desc;
};

struct sel {
    uint8_t in, out;
    uint16_t struct_in;       /* exact size, or 0 */
};

#define NSEL 27
static const struct sel sels[NSEL] = {
    [1] = { 2, 0, 0 }, [2] = { 2, 0, 0 }, [3] = { 0, 1, 0 }, [4] = { 0, 1, 0 },
    [5] = { 0, 0, FB_SWAP_RECORD_SIZE }, [6] = { 3, 0, 0 }, [7] = { 0, 1, 0 },
    [8] = { 0, 2, 0 }, [9] = { 2, 0, 0 }, [12] = { 1, 0, 0 }, [14] = { 2, 1, 0 },
    [15] = { 2, 1, 0 }, [18] = { 0, 1, 0 }, [20] = { 2, 0, 0 }, [21] = { 2, 0, 0 },
    [22] = { 1, 0, 0 }, [26] = { 0, 0, 0 },
};
static const uint32_t implemented = 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6 |
                                    1u << 7 | 1u << 8 | 1u << 9 | 1u << 12 | 1u << 14 | 1u << 15 |
                                    1u << 18 | 1u << 20 | 1u << 21 | 1u << 22 | 1u << 26;

void uc_notify(struct fb_uc *u, int type, const uint32_t ref[FB_ASYNC_REF_WORDS], const uint32_t *args,
               uint32_t nargs)
{
    ipc_port_t port = u->s.port[type];
    if (!port)
        return;
    uint32_t msg[FB_ASYNC_MSG_MAX / 4];
    uint32_t size = fb_async_msg((uint8_t *)msg, (uint32_t)port, ref, kIOReturnSuccess, args, nargs);
    /* A client that stopped reading loses vsyncs rather than stalling the timer. */
    mach_msg_send_from_kernel_with_options_legacy(msg, size, MACH_SEND_TIMEOUT, 0);
}

static IOReturn set_flags(uint32_t *flags, const uint64_t *in, uint64_t *out)
{
    uint32_t mask = (uint32_t)in[0], value = (uint32_t)in[1];
    *flags = (*flags & ~mask) | (value & mask);
    out[0] = *flags;
    return kIOReturnSuccess;
}

static IOReturn uc_externalMethod(struct fb_uc *u, uint32_t selector, struct ext_args *a, void *dispatch,
                                  void *target, void *reference)
{
    struct clcd *c = u->s.owner;
    if (!c)
        return kIOReturnNotReady;
    struct fbdev *d = &c->d;
    /* Each refused selector is logged once: a call iOS needs that this
     * driver turns down would otherwise leave no trace. */
    static uint32_t told;
    int refused = selector >= NSEL || !(implemented & (1u << selector));
    const struct sel *s = refused ? 0 : &sels[selector];
    if (!refused && (a->scalar_in_count != s->in || a->scalar_out_count < s->out ||
                     (s->struct_in && (a->struct_in_size != s->struct_in || !a->struct_in))))
        refused = 2;
    if (refused) {
        if (selector < 32 && !(told & (1u << selector))) {
            told |= 1u << selector;
            IOLog("msmfb: selector %u %s (in %u, out %u, struct %u)\n", selector,
                  refused == 2 ? "has the wrong arguments" : "unsupported", a->scalar_in_count,
                  a->scalar_out_count, a->struct_in_size);
        }
        return refused == 2 ? kIOReturnBadArgument : kIOReturnUnsupported;
    }
    a->scalar_out_count = s->out;
    const uint64_t *in = a->scalar_in;
    uint64_t *out = a->scalar_out;

    switch (selector) {
    case 1:
        return fb_show_surface(c, (uint32_t)in[0]);
    case 2:     /* the copy is done when SwapSurface returns */
        return kIOReturnSuccess;
    case 3:
        return kIOReturnUnsupported;
    case 4:
        lck_mtx_lock(d->lock);
        if (++d->swap_seq == 0)
            d->swap_seq = 1;
        out[0] = d->swap_seq;
        lck_mtx_unlock(d->lock);
        return kIOReturnSuccess;
    case 5:
        return fb_swap(c, a->struct_in, a->struct_in_size);
    case 6:     /* swaps complete inside SwapEnd: nothing is ever pending */
        return kIOReturnSuccess;
    case 7:
        out[0] = 0;
        return kIOReturnSuccess;
    case 8:
        out[0] = d->g.disp_w;
        out[1] = d->g.disp_h;
        return kIOReturnSuccess;
    case 9:
        lck_mtx_lock(d->lock);
        if (in[0]) {
            bzero(u->s.vsync_ref, sizeof(u->s.vsync_ref));
            IOUserClient_setAsyncReference(u->s.vsync_ref, u->s.port[FB_NOTIFY_VSYNC],
                                           (void *)(uint32_t)in[0], (void *)(uint32_t)in[1]);
            u->s.vsync_on = 1;
        } else {
            u->s.vsync_on = 0;
        }
        fb_vsync_changed(c);
        lck_mtx_unlock(d->lock);
        return kIOReturnSuccess;
    case 12:
        fb_power_change(c, (uint32_t)in[0]);
        return kIOReturnSuccess;
    case 14:
        return set_flags(&d->flags, in, out);
    case 15:
        return set_flags(&d->debug_flags, in, out);
    case 18:
        out[0] = 1;
        return kIOReturnSuccess;
    case 20:    /* waiters are woken by SwapEnd itself */
        return kIOReturnSuccess;
    case 21:    /* the internal panel never comes or goes */
        lck_mtx_lock(d->lock);
        bzero(u->s.hotplug_ref, sizeof(u->s.hotplug_ref));
        if (in[0])
            IOUserClient_setAsyncReference(u->s.hotplug_ref, u->s.port[FB_NOTIFY_HOTPLUG],
                                           (void *)(uint32_t)in[0], (void *)(uint32_t)in[1]);
        u->s.hotplug_on = in[0] != 0;
        lck_mtx_unlock(d->lock);
        return kIOReturnSuccess;
    case 22:
        d->display_device = (uint32_t)in[0];
        return kIOReturnSuccess;
    case 26:
        fb_print_regs(c);
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

static IOReturn uc_registerNotificationPort(struct fb_uc *u, ipc_port_t port, uint32_t type, uint32_t refcon)
{
    if (type >= FB_NOTIFY_TYPES)
        return kIOReturnUnsupported;
    struct clcd *c = u->s.owner;
    if (c)
        lck_mtx_lock(c->d.lock);
    ipc_port_t old = u->s.port[type];
    u->s.port[type] = port;
    if (type == FB_NOTIFY_VSYNC)
        u->s.vsync_ref[0] = (uint32_t)port;
    if (c)
        lck_mtx_unlock(c->d.lock);
    if (old)
        ipc_port_release_send(old);
    return kIOReturnSuccess;
}

static void release_ports(struct fb_uc *u)
{
    for (int i = 0; i < FB_NOTIFY_TYPES; i++)
        if (u->s.port[i]) {
            ipc_port_release_send(u->s.port[i]);
            u->s.port[i] = 0;
        }
}

static IOReturn uc_clientClose(struct fb_uc *u)
{
    struct clcd *c = u->s.owner;
    if (c) {
        fb_remove_client(c, u);
        lck_mtx_lock(c->d.lock);
        u->s.vsync_on = 0;
        fb_vsync_changed(c);
        lck_mtx_unlock(c->d.lock);
    }
    release_ports(u);
    IOService_terminate(u, 0);
    return kIOReturnSuccess;
}

static int uc_initWithTask(struct fb_uc *u, task_t task, void *security, uint32_t type)
{
    if (!IOUserClient_initWithTask(u, task, security, type))
        return 0;
    u->s.task = task;
    return 1;
}

static int uc_start(struct fb_uc *u, struct clcd *provider)
{
    if (!IOService_start(u, provider))
        return 0;
    u->s.owner = provider;
    if (!fb_add_client(provider, u)) {
        u->s.owner = 0;
        IOService_stop(u, provider);
        return 0;
    }
    return 1;
}

static void uc_free(struct fb_uc *u)
{
    if (u->s.owner)
        fb_remove_client(u->s.owner, u);
    release_ports(u);
    IOUserClient_free(u);
}

/* ---- class plumbing ---- */

static struct { vfn *vptr; uint32_t fields[5]; } uc_meta;
static vfn uc_meta_vt[VT_META_SLOTS];
static vfn *uc_vt;   /* VT_IOUSERCLIENT_SLOTS slots, kmod_vt_alloc */

static const void *uc_getMetaClass(const void *self) { return &uc_meta; }

static struct fb_uc *uc_d1(struct fb_uc *u)
{
    IOUserClient_dtor(u);
    return u;
}

static void uc_d0(struct fb_uc *u)
{
    IOUserClient_dtor(u);
    OSObject_delete(u, sizeof(*u));
}

struct fb_uc *uc_alloc(void)
{
    struct fb_uc *u = OSObject_new(sizeof(*u));
    if (!u)
        return 0;
    bzero(u, sizeof(*u));
    IOUserClient_ctor(u, &uc_meta);
    u->vptr = uc_vt;
    OSMetaClass_instanceConstructed(&uc_meta);
    return u;
}

static void *uc_meta_alloc(const void *meta) { return uc_alloc(); }

void uc_meta_init(void)
{
    vfn *base = VT_SLOTS(IOUserClient_vtable);
    uc_vt = kmod_vt_alloc(VT_IOUSERCLIENT_SLOTS);
    for (int i = 0; i < VT_IOUSERCLIENT_SLOTS; i++)
        uc_vt[i] = base[i];
    uc_vt[VT_D1] = (vfn)uc_d1;
    uc_vt[VT_D0] = (vfn)uc_d0;
    uc_vt[VT_GETMETACLASS] = (vfn)uc_getMetaClass;
    uc_vt[VT_FREE] = (vfn)uc_free;
    uc_vt[VT_START] = (vfn)uc_start;
    uc_vt[VT_EXTERNALMETHOD] = (vfn)uc_externalMethod;
    uc_vt[VT_INITWITHTASK3] = (vfn)uc_initWithTask;
    uc_vt[VT_CLIENTCLOSE] = (vfn)uc_clientClose;
    uc_vt[VT_REGNOTIFYPORT32] = (vfn)uc_registerNotificationPort;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        uc_meta_vt[i] = mvt[i];
    uc_meta_vt[VT_META_ALLOC] = (vfn)uc_meta_alloc;
    OSMetaClass_ctor(&uc_meta, "MSMFramebufferUserClient", IOUserClient_gMetaClass, sizeof(struct fb_uc));
    uc_meta.vptr = uc_meta_vt;
}

void uc_meta_fini(void)
{
    OSMetaClass_dtor(&uc_meta);
}
