/*
 * The sensors as iOS's input system knows them: three devices of one class,
 * MSMSensor, a subclass of IOHIDFamily's AppleEmbeddedHIDEventService as
 * Apple's own accelerometer and light sensor drivers are. IOHIDFamily has no
 * symbol table; its addresses (10B329) come from those two drivers' code:
 *
 *   gMetaClass 0x8050ab90, vtable 0x80508660, constructor 0x80501fa4,
 *   instance size 112; slots: 206 handleStart, 231/232 primary usage page and
 *   usage, 233 report interval, 234 copyEvent(type), 235 accelerometer
 *   event, 238 proximity event, 239 ambient light event, 243 placement.
 *
 * backboardd finds the services by usage: 0xff00 with 3 (accelerometer), 4
 * (light), 8 (proximity, of which it takes the one whose Placement is 1, the
 * receiver). It turns them on and off with the property ReportInterval
 * (microseconds, 0 = off), and reads "near" from bit 6 of the detection mask.
 * Its display session turns lux into screen brightness by itself.
 */
#include "kern.h"
#include "msmio.h"

extern char AppleEmbeddedHIDEventService_gMetaClass[];
extern vfn AppleEmbeddedHIDEventService_vtable[];
void *AppleEmbeddedHIDEventService_ctor(void *self, const void *meta);
#define SIZEOF_HIDSERVICE 112u
enum {
    VT_GETWORKLOOP = 114,
    VT_HID_HANDLESTART = 206, VT_HID_USAGEPAGE = 231, VT_HID_USAGE = 232, VT_HID_INTERVAL = 233, VT_HID_COPYEVENT = 234,
    VT_HID_ACCEL = 235, VT_HID_PROX = 238, VT_HID_ALS = 239, VT_HID_PLACEMENT = 243, VT_HID_SLOTS = 244,
};
/* static IOHIDEvent *IOHIDEvent::ambientLightEvent / proximityEvent (time, ...) */
void *IOHIDEvent_light(uint32_t t0, uint32_t t1, uint32_t level, uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3, uint32_t options);
void *IOHIDEvent_prox(uint32_t t0, uint32_t t1, uint32_t mask, uint32_t level, uint32_t options);

#define EVENT_LIGHT 12u
#define EVENT_PROX  14u
#define PROX_RECEIVER (1u << 6)

IOReturn IOWorkLoop_runAction(void *wl, int (*fn)(void *, void *, void *, void *, void *), void *target, void *a0,
                              void *a1, void *a2, void *a3) KSYM("_ZN10IOWorkLoop9runActionEPFiP8OSObjectPvS2_S2_S2_ES1_S2_S2_S2_S2_");

struct sens {
    union { vfn *vptr; uint8_t base[SIZEOF_HIDSERVICE]; };
    void *wl;
    int kind;
    volatile uint32_t interval;
};

static struct sens *dev[4];         /* by SENS_*; set once, never freed while the kernel runs */
static uint32_t last_lux, last_near;

static uint32_t sens_usage_page(void *self) { return 0xff00u; }
static uint32_t sens_usage(struct sens *s) { return s->kind == SENS_ACCEL ? 3u : s->kind == SENS_ALS ? 4u : 8u; }
static uint32_t sens_interval(struct sens *s) { return s->interval; }
static uint32_t sens_placement(struct sens *s) { return s->kind == SENS_PROX; }
static void *sens_workloop(struct sens *s) { return s->wl; }

static int sens_handle_start(struct sens *s, void *provider)
{
    /* First of all: the base class's handleStart publishes Placement by asking us, and
     * without it backboardd finds no proximity sensor (the first two builds). */
    void *n = IORegistryEntry_getProperty(s, "msm-sensor");
    n = n ? OSMetaClassBase_safeMetaCast(n, OSNumber_gMetaClass) : 0;
    s->kind = n ? (int)OSNumber_unsigned32BitValue(n) : 0;
    if (s->kind < SENS_ACCEL || s->kind > SENS_PROX || dev[s->kind])
        return 0;
    if (!((int (*)(void *, void *))VT_SLOTS(AppleEmbeddedHIDEventService_vtable)[VT_HID_HANDLESTART])(s, provider))
        return 0;
    static const char *const name[] = { 0, "accelerometer", "als", "proximity" };
    IORegistryEntry_setPropertyStr(s, "Product", name[s->kind]);
    if (s->kind == SENS_ALS)
        s->interval = 500000;       /* always on (hub.c) */
    s->wl = IOWorkLoop_workLoop();
    return s->wl != 0;
}

static int sens_start(struct sens *s, void *provider)
{
    if (!((int (*)(void *, void *))VT_SLOTS(AppleEmbeddedHIDEventService_vtable)[VT_START])(s, provider))
        return 0;
    /* the base class has registered the service */
    dev[s->kind] = s;
    IOLog("msmsens: sensor %d ready\n", s->kind);
    static volatile uint32_t started;
    if (__atomic_fetch_add(&started, 1, __ATOMIC_ACQ_REL) == 0)
        hub_start();
    return 1;
}

static IOReturn sens_set_properties(struct sens *s, void *props)
{
    void *d = props ? OSMetaClassBase_safeMetaCast(props, OSDictionary_gMetaClass) : 0;
    void *n = d ? OSDictionary_getObject(d, "ReportInterval") : 0;
    n = n ? OSMetaClassBase_safeMetaCast(n, OSNumber_gMetaClass) : 0;
    if (n) {
        uint32_t us = OSNumber_unsigned32BitValue(n);
        if (us != s->interval)
            IOLog("msmsens: sensor %d, report interval %u us\n", s->kind, us);
        s->interval = us;
        hub_set_interval(s->kind, us);
    }
    return ((IOReturn(*)(void *, void *))VT_SLOTS(AppleEmbeddedHIDEventService_vtable)[VT_SETPROPERTIES])(s, props);
}

/* The latest light or proximity reading, for a client that just came. */
static void *sens_copy_event(struct sens *s, uint32_t type, void *matching, uint32_t options)
{
    uint64_t t = mach_absolute_time();
    if (s->kind == SENS_ALS && type == EVENT_LIGHT)
        return IOHIDEvent_light((uint32_t)t, (uint32_t)(t >> 32), last_lux, last_lux, 0, 0, 0, 0);
    if (s->kind == SENS_PROX && type == EVENT_PROX)
        return IOHIDEvent_prox((uint32_t)t, (uint32_t)(t >> 32), last_near ? PROX_RECEIVER : 0, last_near, 0);
    return 0;
}

/* ---- events, sent inside the device's work loop as Apple's drivers do ---- */

static int accel_gated(void *self, void *x, void *y, void *z, void *unused)
{
    uint64_t t = mach_absolute_time();
    /* (time, x, y, z, type 0 = normal, subtype, options) */
    VCALL(self, VT_HID_ACCEL, void (*)(void *, uint32_t, uint32_t, void *, void *, void *, uint32_t, uint32_t, uint32_t))
        (self, (uint32_t)t, (uint32_t)(t >> 32), x, y, z, 0, 0, 0);
    return 0;
}

static int lux_gated(void *self, void *lux, void *b, void *c, void *d)
{
    uint64_t t = mach_absolute_time();
    VCALL(self, VT_HID_ALS, void (*)(void *, uint32_t, uint32_t, void *, void *, uint32_t, uint32_t, uint32_t, uint32_t))
        (self, (uint32_t)t, (uint32_t)(t >> 32), lux, lux, 0, 0, 0, 0);
    return 0;
}

static int prox_gated(void *self, void *mask, void *level, void *c, void *d)
{
    uint64_t t = mach_absolute_time();
    VCALL(self, VT_HID_PROX, void (*)(void *, uint32_t, uint32_t, void *, void *, uint32_t))
        (self, (uint32_t)t, (uint32_t)(t >> 32), mask, level, 0);
    return 0;
}

void sens_accel(const int32_t g[3])
{
    struct sens *s = dev[SENS_ACCEL];
    if (s && s->interval)
        IOWorkLoop_runAction(s->wl, accel_gated, s, (void *)g[0], (void *)g[1], (void *)g[2], 0);
}

void sens_lux(uint32_t lux)
{
    struct sens *s = dev[SENS_ALS];
    last_lux = lux;
    sens_note(SENS_ALS, "msm-lux", lux);       /* for the Sensor Test app */
    if (s)
        IOWorkLoop_runAction(s->wl, lux_gated, s, (void *)lux, 0, 0, 0);
}

void sens_prox(int near)
{
    struct sens *s = dev[SENS_PROX];
    static uint32_t times;
    if (near && !last_near)
        sens_note(SENS_PROX, "msm-near-count", ++times);
    last_near = near != 0;
    sens_note(SENS_PROX, "msm-near", last_near);
    if (s)
        IOWorkLoop_runAction(s->wl, prox_gated, s, (void *)(near ? PROX_RECEIVER : 0u), (void *)(uint32_t)(near != 0), 0, 0);
}

void sens_note(int kind, const char *key, uint32_t v)
{
    if (dev[kind])
        IORegistryEntry_setPropertyNum(dev[kind], key, v, 32);
}

/* ---- class plumbing (as kext/msmaudio/audio.c) ---- */

static struct { vfn *vptr; uint32_t fields[5]; } sens_meta;
static vfn sens_meta_vt[VT_META_SLOTS];
static vfn sens_vt[VT_HID_SLOTS];

static const void *sens_getMetaClass(const void *self) { return &sens_meta; }

static struct sens *sens_d1(struct sens *s)
{
    ((void *(*)(void *))VT_SLOTS(AppleEmbeddedHIDEventService_vtable)[VT_D1])(s);
    return s;
}

static void sens_d0(struct sens *s)
{
    sens_d1(s);
    OSObject_delete(s, sizeof(*s));
}

static void sens_free(struct sens *s)
{
    void *wl = s->wl;
    ((void (*)(void *))VT_SLOTS(AppleEmbeddedHIDEventService_vtable)[VT_FREE])(s);
    if (wl)
        os_release(wl);
}

static void *sens_alloc(const void *meta)
{
    struct sens *s = OSObject_new(sizeof(*s));
    if (!s)
        return 0;
    bzero(s, sizeof(*s));
    AppleEmbeddedHIDEventService_ctor(s, &sens_meta);
    s->vptr = sens_vt;
    OSMetaClass_instanceConstructed(&sens_meta);
    return s;
}

void sens_meta_init(void)
{
    vfn *base = VT_SLOTS(AppleEmbeddedHIDEventService_vtable);
    for (int i = 0; i < VT_HID_SLOTS; i++)
        sens_vt[i] = base[i];
    sens_vt[VT_D1] = (vfn)sens_d1;
    sens_vt[VT_D0] = (vfn)sens_d0;
    sens_vt[VT_GETMETACLASS] = (vfn)sens_getMetaClass;
    sens_vt[VT_FREE] = (vfn)sens_free;
    sens_vt[VT_START] = (vfn)sens_start;
    sens_vt[VT_SETPROPERTIES] = (vfn)sens_set_properties;
    sens_vt[VT_GETWORKLOOP] = (vfn)sens_workloop;
    sens_vt[VT_HID_HANDLESTART] = (vfn)sens_handle_start;
    sens_vt[VT_HID_USAGEPAGE] = (vfn)sens_usage_page;
    sens_vt[VT_HID_USAGE] = (vfn)sens_usage;
    sens_vt[VT_HID_INTERVAL] = (vfn)sens_interval;
    sens_vt[VT_HID_COPYEVENT] = (vfn)sens_copy_event;
    sens_vt[VT_HID_PLACEMENT] = (vfn)sens_placement;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        sens_meta_vt[i] = mvt[i];
    sens_meta_vt[VT_META_ALLOC] = (vfn)sens_alloc;
    OSMetaClass_ctor(&sens_meta, "MSMSensor", AppleEmbeddedHIDEventService_gMetaClass, sizeof(struct sens));
    sens_meta.vptr = sens_meta_vt;
}

void sens_meta_fini(void)
{
    OSMetaClass_dtor(&sens_meta);
}
