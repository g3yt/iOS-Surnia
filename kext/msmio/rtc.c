/*
 * The real-time clock: PM8916's (peripheral 0x60), as the service iOS's
 * platform expert waits for under the name "IORTC". Without it every one of
 * AppleARMPE's clock calls waited 30 s, and the kernel makes three or four
 * of them on the way to the home screen (2026-12-23), and the date began at
 * 1970.
 *
 * The chip counts seconds since it was last without power and is only read
 * here, as stock Android does. Boot-arg msmrtc= is the date its count began
 * (seconds since 1970; docs/MILESTONE-2.md says how to find it); a time that
 * iOS sets holds until the next start.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"

#define RTC_RDATA0 0x6048u
#define FIRST_DATE 1796740046u          /* used when the boot-arg is missing */

int IOService_init(void *self, void *dict) KSYM("_ZN15IORegistryEntry4initEP12OSDictionary");
int strcmp(const char *a, const char *b);
int IOService_publishResource(const char *key, void *value) KSYM("_ZN9IOService15publishResourceEPKcP8OSObject");
enum { VT_CALLPLATFORMFUNCTION_CSTR = 121 };    /* the same with (const char *, ...): AppleARMPE's calls, +0x1e4 */

struct rtc {
    union { vfn *vptr; uint8_t base[SIZEOF_IOSERVICE]; };
};

static volatile uint32_t base_date = FIRST_DATE;

/* The four bytes are read one at a time: again if a second passed between. */
static int rtc_count(uint32_t *v)
{
    uint32_t last = 0;
    for (int t = 0; t < 4; t++) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < 4; i++) {
            uint8_t b;
            if (spmi_read(PM8916_SID_0, (uint16_t)(RTC_RDATA0 + i), &b))
                return -1;
            n |= (uint32_t)b << (8 * i);
        }
        if (t && n - last <= 1u) {
            *v = n;
            return 0;
        }
        last = n;
    }
    return -1;
}

static IOReturn rtc_call(void *self, const char *name, uint32_t wait, void *p1, void *p2, void *p3, void *p4)
{
    int set = !strcmp(name, "setGMTTimeOfDay");
    uint32_t n;
    if (!p1 || (!set && strcmp(name, "getGMTTimeOfDay")))
        return kIOReturnUnsupported;
    if (rtc_count(&n)) {
        IOLog("msmrtc: the clock could not be read\n");
        if (!set)
            *(uint32_t *)p1 = base_date;        /* late, but not 1970 */
        return kIOReturnSuccess;
    }
    if (set) {
        int32_t by = (int32_t)(*(uint32_t *)p1 - n - base_date);
        base_date += (uint32_t)by;
        if (by < -2 || by > 2)
            IOLog("msmrtc: iOS sets the clock by %d s\n", by);
    } else {
        *(uint32_t *)p1 = base_date + n;
    }
    return kIOReturnSuccess;
}

/* ---- class plumbing ---- */

static struct { vfn *vptr; uint32_t fields[5]; } rtc_meta;
static vfn rtc_meta_vt[VT_META_SLOTS];
static vfn rtc_vt[VT_IOSERVICE_SLOTS];

static const void *rtc_getMetaClass(const void *self) { return &rtc_meta; }
static void *rtc_d1(void *v) { IOService_dtor(v); return v; }
static void rtc_d0(void *v) { IOService_dtor(v); OSObject_delete(v, sizeof(struct rtc)); }

static void *rtc_alloc(const void *meta)
{
    struct rtc *v = OSObject_new(sizeof(*v));
    if (!v)
        return 0;
    bzero(v, sizeof(*v));
    IOService_ctor(v, &rtc_meta);
    v->vptr = rtc_vt;
    OSMetaClass_instanceConstructed(&rtc_meta);
    return v;
}

/* From the first of our drivers to start (vib.c). */
void rtc_start(void *provider)
{
    uint32_t n, arg = 0;
    if (PE_parse_boot_argn("msmrtc", &arg, sizeof(arg)) && arg > 1700000000u)
        base_date = arg;
    void *r = rtc_alloc(0);
    if (!r || !IOService_init(r, 0) || !IOService_attach(r, provider) || !IOService_start(r, provider)) {
        IOLog("msmrtc: not started\n");
        return;
    }
    IOService_registerService(r, 0);
    IOService_publishResource("IORTC", r);
    int rc = rtc_count(&n);
    IOLog("msmrtc: clock ready, count %u (%d), date %u\n", rc ? 0 : n, rc, base_date + (rc ? 0 : n));
}

void rtc_meta_init(void)
{
    vfn *base = VT_SLOTS(IOService_vtable);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        rtc_vt[i] = base[i];
    rtc_vt[VT_D1] = (vfn)rtc_d1;
    rtc_vt[VT_D0] = (vfn)rtc_d0;
    rtc_vt[VT_GETMETACLASS] = (vfn)rtc_getMetaClass;
    rtc_vt[VT_CALLPLATFORMFUNCTION_CSTR] = (vfn)rtc_call;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        rtc_meta_vt[i] = mvt[i];
    rtc_meta_vt[VT_META_ALLOC] = (vfn)rtc_alloc;
    OSMetaClass_ctor(&rtc_meta, "MSMRTC", IOService_gMetaClass, sizeof(struct rtc));
    rtc_meta.vptr = rtc_meta_vt;
}

void rtc_meta_fini(void)
{
    OSMetaClass_dtor(&rtc_meta);
}
