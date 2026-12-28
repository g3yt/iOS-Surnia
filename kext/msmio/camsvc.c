/*
 * The cameras for programs: a service of class AppleH2CamIn, which is what makes
 * iOS's camera code load a capture plug-in of ours (docs/CAMERA-PLAN.md), and its
 * client (camuser.h). One client at a time has a camera. Included by cam.c.
 */
#include "../msmaudio/msmdrm.h"
#include "../msmaudio/gpusvc.h"
#include "camuser.h"

#define NBUF       4u
#ifndef kIOReturnExclusiveAccess
#define kIOReturnExclusiveAccess ((IOReturn)0xe00002c5)
#endif
#ifndef kIOReturnNotOpen
#define kIOReturnNotOpen ((IOReturn)0xe00002cd)
#endif
#ifndef kIOMapCopybackCache
#define kIOMapCopybackCache 0x300u
#endif
#define FULL_BYTES (3u * 3200u * 1920u + 65536u)        /* three large pictures, in the graphics pool */
#define HALF_BYTES (NBUF * ((1600u * 960u + 4095u) & ~4095u))

static struct {
    void *lock;            /* everything but the frame loop's own state */
    void *owner;                /* the client whose camera runs */
    int cam, mode;
    /* kept once made. Small pictures lie in memory of iOS's own: programs read that
     * through the cache, the pool never (170 ms a picture instead of 20). */
    struct gbo *bo;
    void *half;
    uint32_t half_phys;
    uint32_t phys, bytes;       /* the one in use */
    uint8_t *va;
    uint32_t line, rows, step, nbuf;
    volatile int run, running;
    /* frame loop and CAM_WAIT, under `spin` */
    void *spin;
    uint32_t hw[2];             /* the buffers in the write master's two address registers */
    int latest, held;           /* newest whole picture; the client's; -1 none */
    volatile uint32_t seq;
    uint64_t when;
    uint32_t dropped;
    uint16_t id[2];
    volatile int ready;         /* cam_thread knows the sensors */
    uint8_t motor;              /* the focus motor's 7-bit address, 0 none */
    uint32_t lens;              /* where the motor was last sent */
} cs = { .latest = -1, .held = -1 };

static uint32_t buf_phys(uint32_t i) { return cs.phys + i * cs.step; }

static void frame_loop(void *arg, int wait_result)
{
    uint32_t idle = 0, first = 1;
    while (cs.run) {
        IOSleep(3);
        uint32_t s0 = rd(VFE(0x38)), s1 = rd(VFE(0x3c));
        wr(VFE(0x30), s0);
        wr(VFE(0x34), s1);
        wr(VFE(0x24), 1);
        if (!(s0 >> 8 & 1u)) {
            if (++idle == 500) {
                uint16_t on = 0, count = 0;
                if (cs.cam == CAM_REAR) {
                    sensor_read(REAR_ADDR, 0x0100, &on);
                    sensor_read(REAR_ADDR, 0x0005, &count);
                    STEP("rear sensor: on %04x, frames %04x", on, count);
                }
                STEP("no picture for 1.5 s: VFE %08x %08x; ISPIF %08x; decoder %08x, packets %u; PHY %08x", s0, s1,
                     rd(ISPIF(0x21c)), rd(CSID(0x68)), rd(CSID(0x90)), rd(PHY(0x18c)));
            }
            continue;
        }
        idle = 0;
        /* the register not in use now holds the picture just finished */
        uint32_t done = rd(VFE(0x268)) & 1u ? 0 : 1;
        lck_mtx_lock(cs.spin);
        uint32_t full = cs.hw[done], fresh = NBUF;
        for (uint32_t i = 0; i < cs.nbuf; i++)
            if (i != cs.hw[0] && i != cs.hw[1] && (int)i != cs.held && (int)i != cs.latest)
                fresh = i;
        if (fresh == NBUF && cs.latest >= 0 && cs.latest != cs.held) {
            fresh = (uint32_t)cs.latest;        /* nobody took it */
            cs.dropped++;
        }
        if (fresh < NBUF && !first) {
            wr(VFE(done ? 0x74 : 0x70), buf_phys(fresh));
            cs.hw[done] = fresh;
            /* the CPU's stale lines of it go; the memory has the picture */
            flush_dcache((uint32_t)(uintptr_t)cs.va + full * cs.step, cs.line * cs.rows, 0);
            cs.latest = (int)full;
            cs.when = mach_absolute_time();
            cs.seq++;
        }
        first = 0;
        lck_mtx_unlock(cs.spin);
    }
    cs.running = 0;
}

/* L10 is the cameras' alone. The focus motor's supply, L17, is also the screen's and the
 * sensor hub's (stock tree 13: always on) and is on when we start. NEVER switch it here:
 * the first image that did ran iOS on a black screen (2026-12-23). */
static void sensor_power(int cam, int on)
{
    if (!on) {
        all_off();
        clocks_off();
        rpm_ldo(10, 1800000u, 0, 0);
        return;
    }
    rpm_ldo(10, 1800000u, 100u, 1);     /* both sensors' digital supply */
    clocks_on();
    if (cam == CAM_REAR) {
        out(P_REAR_RESET, 0, 1);
        out(P_VANA, 1, 5);
        rcg(0x52000, 1, 1, 2, 67);
        branch(0x52018, 1);
        IOSleep(10);
        out(P_REAR_RESET, 1, 20);
    } else {
        out(P_VANA, 0, 0);
        out(P_FRONT_STANDBY, 0, 1);
        out(P_FRONT_STANDBY, 1, 1);
        out(P_FRONT_RESET, 0, 1);
        out(P_FRONT_RESET, 1, 10);
        out(P_VANA, 1, 6);
        out(P_FRONT_RESET, 0, 10);
        rcg(0x53000, 1, 1, 2, 67);
        branch(0x53018, 1);
        IOSleep(50);
        out(P_FRONT_RESET, 1, 1);
        out(P_FRONT_STANDBY, 0, 10);
    }
}

/* Under cs.lock. */
static void cam_stop(void)
{
    if (!cs.owner)
        return;
    wr(ISPIF(0x248), 0xfffffcffu);      /* stop at the frame's end */
    IOSleep(80);
    cs.run = 0;
    for (int i = 0; cs.running && i < 100; i++)
        IOSleep(5);
    wr(VFE(0x6c), 0);
    wr(VFE(0x4c), 1);
    IOSleep(40);
    if (cs.cam == CAM_REAR) {
        motor_off();
        sensor_write8(REAR_ADDR, 0x0100, 0);
    }
    cap_power(0);
    sensor_power(cs.cam, 0);
    STEP("off after %u pictures (%u not taken)", cs.seq, cs.dropped);
    cs.owner = 0;
}

static IOReturn cam_go(void *owner, int cam, int mode)
{
    if (cs.owner && cs.owner != owner)
        return kIOReturnExclusiveAccess;
    cam_stop();
    if (cam == CAM_REAR && mode) {
        if (!cs.bo && !(cs.bo = gpu_bo_new(FULL_BYTES, MSM_BO_WC)))
            return kIOReturnNoMemory;
        cs.phys = cs.bo->phys;
        cs.va = (uint8_t *)cs.bo->va;
        cs.bytes = cs.bo->size;
    } else {
        if (!cs.half)
            return kIOReturnNoMemory;
        cs.phys = cs.half_phys;
        cs.va = cs.half;
        cs.bytes = HALF_BYTES;
    }
    cs.cam = cam;
    cs.mode = cam == CAM_REAR ? mode : 0;
    cs.line = cam == CAM_FRONT ? 1280u : mode ? 3200u : 1600u;
    cs.rows = cam == CAM_FRONT ? 480u : mode ? 1920u : 960u;
    cs.step = (cs.line * cs.rows + 4095u) & ~4095u;
    cs.nbuf = cam == CAM_REAR && mode ? 3u : NBUF;
    cs.hw[0] = 0;
    cs.hw[1] = 1;
    cs.latest = cs.held = -1;
    cs.seq = cs.dropped = 0;
    sensor_power(cam, 1);
    cap_unit = cam == CAM_FRONT;
    cs.owner = owner;           /* from here on cam_stop undoes it all */
    uint16_t id = 0;
    int bad = cci_reset(cam == CAM_FRONT) || sensor_read(cam == CAM_FRONT ? FRONT_ADDR : REAR_ADDR, 0, &id) || cap_power(1);
    if (!bad) {
        cap_receiver();
        cap_writer(cs.line, cs.rows, buf_phys(0), buf_phys(1));
        bad = cam == CAM_FRONT ? front_configure() || sensor_write(FRONT_ADDR, 0x3400, 0x7a24)
                               : rear_configure(mode) || sensor_write8(REAR_ADDR, 0x0100, 1);
    }
    if (bad) {
        STEP("camera %d (ID %04x) does not start, bus status %08x", cam, id, last_status);
        cam_stop();
        return kIOReturnIOError;
    }
    if (cam == CAM_REAR && motor_on())
        STEP("the focus motor does not answer, status %08x", last_status);
    /* The write master only counts lines: let whole frames come before the
     * router opens, or every picture is shifted. */
    IOSleep(cam == CAM_FRONT ? 300 : 100);
    cs.run = cs.running = 1;
    void *th;
    if (kernel_thread_start(frame_loop, 0, &th)) {
        cs.run = cs.running = 0;
        cam_stop();
        return kIOReturnNoResources;
    }
    thread_deallocate(th);
    wr(ISPIF(0x248), 0xfffffdffu);      /* raw 0, channel 0: on at the next frame */
    STEP("camera %d mode %d started, buffers at %08x", cam, mode, cs.phys);
    return kIOReturnSuccess;
}

/* ---- the client ---- */

struct camargs {                /* IOExternalMethodArguments */
    uint32_t version, selector;
    uint32_t async_wake_port;
    void *async_reference;
    uint32_t async_reference_count;
    const uint64_t *in;
    uint32_t nin;
    const void *struct_in;
    uint32_t struct_in_size;
    void *struct_in_desc;
    uint64_t *out;
    uint32_t nout;
    void *struct_out;
    uint32_t struct_out_size;
    void *struct_out_desc;
};

struct camuc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOUSERCLIENT - sizeof(vfn *)];
    void *owner;
};

static IOReturn uc_method(struct camuc *u, uint32_t sel, struct camargs *a, void *dispatch, void *target, void *ref)
{
    static const uint8_t nin[CAM_NSEL] = { 2, 0, 2, 3, 1, 0, 1 }, nout[CAM_NSEL] = { 4, 0, 4, 0, 0, 3, 0 };
    if (!u->owner)
        return kIOReturnNotReady;
    if (sel >= CAM_NSEL || a->nin < nin[sel] || a->nout < nout[sel])
        return kIOReturnBadArgument;
    IOReturn rc = kIOReturnSuccess;
    const uint64_t *in = a->in;
    uint64_t *o = a->out;
    a->nout = nout[sel];
    if (sel == CAM_WAIT) {
        uint32_t last = (uint32_t)in[0], ms = in[1] > 2000 ? 2000u : (uint32_t)in[1];
        lck_mtx_lock(cs.spin);
        if (cs.owner == u)
            cs.held = -1;
        lck_mtx_unlock(cs.spin);
        for (uint32_t t = 0;; t += 3) {
            if (cs.owner != u || !cs.run)
                return kIOReturnNotOpen;
            lck_mtx_lock(cs.spin);
            int got = cs.latest >= 0 && cs.seq != last;
            if (got) {
                cs.held = cs.latest;
                o[0] = (uint32_t)cs.held;
                o[1] = cs.seq;
                o[2] = (uint32_t)cs.when;
                o[3] = (uint32_t)(cs.when >> 32);
            }
            lck_mtx_unlock(cs.spin);
            if (got)
                return kIOReturnSuccess;
            if (t >= ms)
                return kIOReturnTimeout;
            IOSleep(3);
        }
    }
    for (int i = 0; !cs.ready; i++) {
        if (i == 200)
            return kIOReturnNotReady;
        IOSleep(100);
    }
    lck_mtx_lock(cs.lock);
    switch (sel) {
    case CAM_START:
        rc = in[0] > 1 || in[1] > 1 ? kIOReturnBadArgument : cam_go(u, (int)in[0], (int)in[1]);
        o[0] = cs.cam == CAM_FRONT ? 640u : cs.mode ? 2560u : 1280u;
        o[1] = cs.rows;
        o[2] = cs.line;
        o[3] = cs.step;
        break;
    case CAM_STOP:
        if (cs.owner == u)
            cam_stop();
        break;
    case CAM_EXPOSE:
        rc = cs.owner != u || cs.cam != CAM_REAR || in[1] < 32 || in[1] > 512 || in[2] > 0xffff || in[0] + 13 > in[2] || !in[0]
                 ? kIOReturnBadArgument
                 : rear_exposure((uint32_t)in[0], (uint32_t)in[1], (uint32_t)in[2]) ? kIOReturnIOError : kIOReturnSuccess;
        break;
    case CAM_FOCUS:
        rc = cs.owner != u || cs.cam != CAM_REAR || !cs.motor || in[0] > 1023 ? kIOReturnUnsupported
                 : motor_to((uint32_t)in[0]) ? kIOReturnIOError : kIOReturnSuccess;
        break;
    case CAM_PATTERN:
        rc = cs.owner != u || cs.cam != CAM_REAR || in[0] > 4 ? kIOReturnBadArgument
                 : sensor_write8(REAR_ADDR, 0x0600, 0) || sensor_write8(REAR_ADDR, 0x0601, (uint8_t)in[0]) ? kIOReturnIOError
                 : kIOReturnSuccess;
        break;
    case CAM_INFO:
        o[0] = cs.id[0];
        o[1] = cs.id[1];
        o[2] = cs.motor;
        break;
    }
    lck_mtx_unlock(cs.lock);
    return rc;
}

static IOReturn uc_memory(struct camuc *u, uint32_t type, IOOptionBits *options, void **memory)
{
    if (!u->owner || type || cs.owner != u)
        return kIOReturnNotFound;
    void *md = IOMemoryDescriptor_withPhysicalAddress(cs.phys, cs.bytes, kIODirectionInOut);
    if (!md)
        return kIOReturnNoMemory;
    *options = kIOMapCopybackCache;     /* read by the CPU: frame_loop drops the stale lines */
    *memory = md;
    return kIOReturnSuccess;
}

static void uc_done(struct camuc *u)
{
    if (!cs.lock)
        return;
    lck_mtx_lock(cs.lock);
    if (cs.owner == u)
        cam_stop();
    lck_mtx_unlock(cs.lock);
}

static IOReturn uc_close(struct camuc *u)
{
    uc_done(u);
    u->owner = 0;
    IOService_terminate(u, 0);
    return kIOReturnSuccess;
}

static int uc_start(struct camuc *u, void *provider)
{
    if (!IOService_start(u, provider))
        return 0;
    u->owner = provider;
    return 1;
}

static void uc_free(struct camuc *u)
{
    uc_done(u);
    IOUserClient_free(u);
}

/* ---- class plumbing (as kext/msmaudio/gpusvc.c) ---- */

struct camsvc { vfn *vptr; uint8_t base[SIZEOF_IOSERVICE - sizeof(vfn *)]; };
static struct { vfn *vptr; uint32_t fields[5]; } svc_meta, uc_meta;
static vfn svc_meta_vt[VT_META_SLOTS], uc_meta_vt[VT_META_SLOTS], svc_vt[VT_IOSERVICE_SLOTS], uc_vt[VT_IOUSERCLIENT_SLOTS];

static const void *svc_getMetaClass(const void *self) { return &svc_meta; }
static const void *uc_getMetaClass(const void *self) { return &uc_meta; }
static void *svc_d1(void *s) { IOService_dtor(s); return s; }
static void svc_d0(void *s) { IOService_dtor(s); OSObject_delete(s, sizeof(struct camsvc)); }
static void *uc_d1(void *s) { IOUserClient_dtor(s); return s; }
static void uc_d0(void *s) { IOUserClient_dtor(s); OSObject_delete(s, sizeof(struct camuc)); }

static void *svc_alloc(const void *meta)
{
    struct camsvc *s = OSObject_new(sizeof *s);
    if (!s)
        return 0;
    bzero(s, sizeof *s);
    IOService_ctor(s, &svc_meta);
    s->vptr = svc_vt;
    OSMetaClass_instanceConstructed(&svc_meta);
    return s;
}

static void *uc_alloc(const void *meta)
{
    struct camuc *u = OSObject_new(sizeof *u);
    if (!u)
        return 0;
    bzero(u, sizeof *u);
    IOUserClient_ctor(u, &uc_meta);
    u->vptr = uc_vt;
    OSMetaClass_instanceConstructed(&uc_meta);
    return u;
}

static int svc_start(void *s, void *provider)
{
    if (cs.lock || !IOService_start(s, provider))
        return 0;
    cs.spin = IOLockAlloc();
    cs.lock = IOLockAlloc();
    cs.half = IOMallocContiguous(HALF_BYTES, 4096, &cs.half_phys);      /* now: later there may be no such piece */
    if (cs.half) {
        bzero(cs.half, HALF_BYTES);
        flush_dcache((uint32_t)(uintptr_t)cs.half, HALF_BYTES, 0);
    }
    cam_start();
    IOService_registerService(s, 0);
    return 1;
}

static IOReturn svc_newUserClient(void *s, task_t task, void *security, uint32_t type, void **handler)
{
    void *u = uc_alloc(0);
    if (!u)
        return kIOReturnNoMemory;
    if (!VCALL(u, VT_INITWITHTASK3, int (*)(void *, task_t, void *, uint32_t))(u, task, security, type) ||
        !IOService_attach(u, s)) {
        os_release(u);
        return kIOReturnError;
    }
    if (!VCALL(u, VT_START, int (*)(void *, void *))(u, s)) {
        IOService_detach(u, s);
        os_release(u);
        return kIOReturnError;
    }
    *handler = u;
    return kIOReturnSuccess;
}

static void meta(void *m, vfn *vt, const char *name, const void *super, uint32_t size, void *alloc)
{
    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        vt[i] = mvt[i];
    vt[VT_META_ALLOC] = (vfn)alloc;
    OSMetaClass_ctor(m, name, super, size);
    *(vfn **)m = vt;
}

void cam_meta_init(void)
{
    vfn *b = VT_SLOTS(IOService_vtable), *c = VT_SLOTS(IOUserClient_vtable);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        svc_vt[i] = b[i];
    svc_vt[VT_D1] = (vfn)svc_d1;
    svc_vt[VT_D0] = (vfn)svc_d0;
    svc_vt[VT_GETMETACLASS] = (vfn)svc_getMetaClass;
    svc_vt[VT_START] = (vfn)svc_start;
    svc_vt[VT_NEWUSERCLIENT4] = (vfn)svc_newUserClient;
    for (int i = 0; i < VT_IOUSERCLIENT_SLOTS; i++)
        uc_vt[i] = c[i];
    uc_vt[VT_D1] = (vfn)uc_d1;
    uc_vt[VT_D0] = (vfn)uc_d0;
    uc_vt[VT_GETMETACLASS] = (vfn)uc_getMetaClass;
    uc_vt[VT_FREE] = (vfn)uc_free;
    uc_vt[VT_START] = (vfn)uc_start;
    uc_vt[VT_EXTERNALMETHOD] = (vfn)uc_method;
    uc_vt[VT_CLIENTCLOSE] = (vfn)uc_close;
    uc_vt[VT_CLIENTMEMORYFORTYPE] = (vfn)uc_memory;
    meta(&svc_meta, svc_meta_vt, CAM_CLASS, IOService_gMetaClass, sizeof(struct camsvc), svc_alloc);
    meta(&uc_meta, uc_meta_vt, "AppleH2CamInUserClient", IOUserClient_gMetaClass, sizeof(struct camuc), uc_alloc);
}

void cam_meta_fini(void)
{
    OSMetaClass_dtor(&uc_meta);
    OSMetaClass_dtor(&svc_meta);
}
