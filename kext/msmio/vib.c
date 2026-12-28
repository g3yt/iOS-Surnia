/*
 * The vibrator: PM8916's motor driver, as the device iOS looks for. Its
 * media library (CoreMedia, FigVibrator) finds the service by the name
 * "vibrator" and writes its properties:
 *
 *   { "hertz_millisecs": [how, ms, how, ms, ...], "repeat": bool }
 *
 * where "how" is { "intensity": 0..1 in 16.16 fixed point }, a number or a boolean; and the
 * bare number 0 to stop.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "vibcore.h"

int IORegistryEntry_setName(void *self, const char *name, const void *plane)
    KSYM("_ZN15IORegistryEntry7setNameEPKcPK15IORegistryPlane");
extern void *const kOSBooleanTrue;
extern char OSArray_gMetaClass[] KSYM("_ZN7OSArray10gMetaClassE");
int IOLockSleepDeadline(void *lock, void *event, uint64_t deadline, uint32_t interruptible);

struct vib {
    union { vfn *vptr; uint8_t base[SIZEOF_IOSERVICE]; };
};

static void *lock;
static struct vib_plan plan;                /* under lock */
static volatile uint32_t gen;               /* changes with every new plan */
static uint32_t errors, runs;

#define MAX_REPEAT_MS 120000u               /* nobody rings longer */

static void motor(uint32_t strength, uint32_t ms)
{
    int rc = 0;
    if (strength)
        rc = spmi_write(PM8916_SID_1, VIB_DRV, vib_level(strength, ms));
    rc |= spmi_write(PM8916_SID_1, VIB_EN, strength ? 0x80 : 0);
    if (rc && errors++ < 8)
        IOLog("msmvib: PMIC write failed (%d)\n", rc);
}

static void vib_thread(void *arg, int wait_result)
{
    lck_mtx_lock(lock);
    for (uint32_t seen = 0;;) {
        while (seen == gen)
            IOLockSleep(lock, (void *)&gen, THREAD_UNINT);
        seen = gen;
        struct vib_plan p = plan;           /* 260 bytes; the thread's stack is 16 KB */
        int on = 0;
        uint32_t total = 0;
        if (vib_moves(&p) && runs++ < 8)
            IOLog("msmvib: %u steps, first %u%% for %u ms%s\n", p.n, p.step[0].on, p.step[0].ms, p.repeat ? ", repeating" : "");
        do {
            for (unsigned i = 0; i < p.n && seen == gen; i++) {
                uint32_t strength = p.step[i].on, ms = p.step[i].ms;
                lck_mtx_unlock(lock);
                motor(strength, ms);
                lck_mtx_lock(lock);
                on = strength != 0;
                uint64_t len, end = mach_absolute_time();
                nanoseconds_to_absolutetime((uint64_t)ms * 1000000u, &len);
                end += len;
                while (seen == gen && mach_absolute_time() < end)
                    IOLockSleepDeadline(lock, (void *)&gen, end, THREAD_UNINT);
                total += ms;
            }
        } while (seen == gen && p.repeat && vib_moves(&p) && total < MAX_REPEAT_MS);
        if (on || !p.n) {
            lck_mtx_unlock(lock);
            motor(0, 0);
            lck_mtx_lock(lock);
        }
    }
}

static uint32_t number(void *o, uint32_t otherwise)
{
    void *n = o ? OSMetaClassBase_safeMetaCast(o, OSNumber_gMetaClass) : 0;
    return n ? OSNumber_unsigned32BitValue(n) : otherwise;
}

static uint32_t strength(void *how)
{
    if (!how)
        return 0;
    if (how == kOSBooleanTrue)
        return 100;
    void *d = OSMetaClassBase_safeMetaCast(how, OSDictionary_gMetaClass);
    if (d) {
        uint32_t v = number(OSDictionary_getObject(d, "intensity"), 65536u);
        return v >= 65536u ? 100u : v ? 1u + v * 99u / 65536u : 0;
    }
    return number(how, 0) ? 100 : 0;        /* a frequency: any but 0 is on */
}

static IOReturn vib_set_properties(void *self, void *props)
{
    static struct vib_plan p;               /* under lock */
    if (!props)
        return kIOReturnBadArgument;
    void *d = OSMetaClassBase_safeMetaCast(props, OSDictionary_gMetaClass);
    void *a = d ? OSDictionary_getObject(d, "hertz_millisecs") : 0;
    a = a ? OSMetaClassBase_safeMetaCast(a, OSArray_gMetaClass) : 0;
    if (!a && !OSMetaClassBase_safeMetaCast(props, OSNumber_gMetaClass))
        return kIOReturnUnsupported;
    lck_mtx_lock(lock);
    p.n = 0;
    p.repeat = d && OSDictionary_getObject(d, "repeat") == kOSBooleanTrue;
    unsigned n = a ? OSArray_getCount(a) : 0;
    for (unsigned i = 0; i + 1 < n; i += 2)
        vib_add(&p, strength(OSArray_getObject(a, i)), number(OSArray_getObject(a, i + 1), 0));
    plan = p;
    gen++;
    IOLockWakeup(lock, (void *)&gen, 0);
    lck_mtx_unlock(lock);
    return kIOReturnSuccess;
}

/* iOS asks for the Wi-Fi address in a service named "sdio" or "wlan" (libMobileGestalt,
 * 3873929a), which iBoot has filled in on an iPhone. Without it every question for it,
 * or for the device's ID, waits 10 s for a network controller: three times in a start,
 * before the Home Screen comes (2026-12-23). The address is the one msmaudio's wlan.c
 * gives the radio. Off: boot-arg msmwlan=0. */
int IORegistryEntry_init_(void *self, void *dict) KSYM("_ZN15IORegistryEntry4initEP12OSDictionary");
int IORegistryEntry_setPropertyData_(void *self, const char *key, const void *bytes, uint32_t len)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcPvj");

static void wlan_id(void *provider)
{
    static const uint8_t addr[6] = { 0x02, 0x53, 0x55, 0x52, 0x4e, 0x01 };
    int on = 1;
    PE_parse_boot_argn("msmwlan", &on, sizeof on);
    void **o = on ? (void **)OSObject_new(SIZEOF_IOSERVICE) : 0;
    if (!o)
        return;
    bzero(o, SIZEOF_IOSERVICE);
    IOService_ctor(o, IOService_gMetaClass);
    *o = (void *)VT_SLOTS(IOService_vtable);
    if (!IORegistryEntry_init_(o, 0))
        return;
    IORegistryEntry_setName(o, "wlan", 0);
    IORegistryEntry_setPropertyData_(o, "local-mac-address", addr, 6);
    if (IOService_attach(o, provider))
        IOService_registerService(o, 0);
}

static int vib_start(void *self, void *provider)
{
    static int started;
    if (started || !IOService_start(self, provider))
        return 0;
    if (!lock)
        lock = IOLockAlloc();
    void *th;
    if (!lock || kernel_thread_start(vib_thread, 0, &th))
        return 0;
    thread_deallocate(th);
    started = 1;
    wlan_id(provider);
    cpufast_start();
    lvl_start();
#ifdef SNAPTEST
    snaptest_start();
#endif
    rtc_start(provider);                        /* first: the kernel is waiting for it */
    mic_start();
    jack_start();
    modem_go();
    IORegistryEntry_setName(self, "vibrator", 0);
    IOService_registerService(self, 0);
    IOLog("msmvib: vibrator ready\n");
    return 1;
}

/* ---- class plumbing ---- */

static struct { vfn *vptr; uint32_t fields[5]; } vib_meta;
static vfn vib_meta_vt[VT_META_SLOTS];
static vfn vib_vt[VT_IOSERVICE_SLOTS];

static const void *vib_getMetaClass(const void *self) { return &vib_meta; }
static void *vib_d1(void *v) { IOService_dtor(v); return v; }
static void vib_d0(void *v) { IOService_dtor(v); OSObject_delete(v, sizeof(struct vib)); }

static void *vib_alloc(const void *meta)
{
    struct vib *v = OSObject_new(sizeof(*v));
    if (!v)
        return 0;
    bzero(v, sizeof(*v));
    IOService_ctor(v, &vib_meta);
    v->vptr = vib_vt;
    OSMetaClass_instanceConstructed(&vib_meta);
    return v;
}

void vib_meta_init(void)
{
    vfn *base = VT_SLOTS(IOService_vtable);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        vib_vt[i] = base[i];
    vib_vt[VT_D1] = (vfn)vib_d1;
    vib_vt[VT_D0] = (vfn)vib_d0;
    vib_vt[VT_GETMETACLASS] = (vfn)vib_getMetaClass;
    vib_vt[VT_START] = (vfn)vib_start;
    vib_vt[VT_SETPROPERTIES] = (vfn)vib_set_properties;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        vib_meta_vt[i] = mvt[i];
    vib_meta_vt[VT_META_ALLOC] = (vfn)vib_alloc;
    OSMetaClass_ctor(&vib_meta, "MSMVibrator", IOService_gMetaClass, sizeof(struct vib));
    vib_meta.vptr = vib_meta_vt;
}

void vib_meta_fini(void)
{
    OSMetaClass_dtor(&vib_meta);
}
