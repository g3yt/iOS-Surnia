/*
 * MSMTouchClient: the user client the HID daemon (hid/surnia_hidd.c) opens
 * on MSMTouch (IOServiceOpen type 0). One method:
 *
 *   MTS_SEL_READ  struct out: struct mts_report (tsuser.h), the latest
 *                 touch report and buttons.
 *
 * Root only: the daemon runs as root, and nothing else has a reason to
 * read the touchscreen behind backboardd's back.
 */
#include "kern.h"
#include "msmfb.h"
#include "tsuser.h"

/* IOExternalMethodArguments (version 1, 32-bit kernel), as uc.c. */
struct tsuc_args {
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

struct tsuc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOUSERCLIENT - sizeof(vfn *)];
    void *owner;   /* MSMTouch, while started */
};

static IOReturn tsuc_externalMethod(struct tsuc *u, uint32_t selector, struct tsuc_args *a, void *dispatch,
                                    void *target, void *reference)
{
    if (!u->owner)
        return kIOReturnNotReady;
    if (selector != MTS_SEL_READ)
        return kIOReturnUnsupported;
    if (a->scalar_in_count || a->struct_in_size || !a->struct_out ||
        a->struct_out_size < sizeof(struct mts_report))
        return kIOReturnBadArgument;
    ts_copy_report(u->owner, a->struct_out);
    a->struct_out_size = sizeof(struct mts_report);
    a->scalar_out_count = 0;
    return kIOReturnSuccess;
}

static int tsuc_initWithTask(struct tsuc *u, task_t task, void *security, uint32_t type)
{
    if (IOUserClient_clientHasPrivilege(security, "root") != kIOReturnSuccess)
        return 0;
    return IOUserClient_initWithTask(u, task, security, type);
}

static int tsuc_start(struct tsuc *u, void *provider)
{
    if (!IOService_start(u, provider))
        return 0;
    u->owner = provider;
    return 1;
}

static IOReturn tsuc_clientClose(struct tsuc *u)
{
    u->owner = 0;
    IOService_terminate(u, 0);
    return kIOReturnSuccess;
}

/* ---- class plumbing ---- */

static struct { vfn *vptr; uint32_t fields[5]; } tsuc_meta;
static vfn tsuc_meta_vt[VT_META_SLOTS];
static vfn *tsuc_vt;   /* VT_IOUSERCLIENT_SLOTS slots, kmod_vt_alloc */

static const void *tsuc_getMetaClass(const void *self) { return &tsuc_meta; }

static struct tsuc *tsuc_d1(struct tsuc *u)
{
    IOUserClient_dtor(u);
    return u;
}

static void tsuc_d0(struct tsuc *u)
{
    IOUserClient_dtor(u);
    OSObject_delete(u, sizeof(*u));
}

void *tsuc_alloc(void)
{
    struct tsuc *u = OSObject_new(sizeof(*u));
    if (!u)
        return 0;
    bzero(u, sizeof(*u));
    IOUserClient_ctor(u, &tsuc_meta);
    u->vptr = tsuc_vt;
    OSMetaClass_instanceConstructed(&tsuc_meta);
    return u;
}

static void *tsuc_meta_alloc(const void *meta) { return tsuc_alloc(); }

void tsuc_meta_init(void)
{
    vfn *base = VT_SLOTS(IOUserClient_vtable);
    tsuc_vt = kmod_vt_alloc(VT_IOUSERCLIENT_SLOTS);
    for (int i = 0; i < VT_IOUSERCLIENT_SLOTS; i++)
        tsuc_vt[i] = base[i];
    tsuc_vt[VT_D1] = (vfn)tsuc_d1;
    tsuc_vt[VT_D0] = (vfn)tsuc_d0;
    tsuc_vt[VT_GETMETACLASS] = (vfn)tsuc_getMetaClass;
    tsuc_vt[VT_START] = (vfn)tsuc_start;
    tsuc_vt[VT_EXTERNALMETHOD] = (vfn)tsuc_externalMethod;
    tsuc_vt[VT_INITWITHTASK3] = (vfn)tsuc_initWithTask;
    tsuc_vt[VT_CLIENTCLOSE] = (vfn)tsuc_clientClose;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        tsuc_meta_vt[i] = mvt[i];
    tsuc_meta_vt[VT_META_ALLOC] = (vfn)tsuc_meta_alloc;
    OSMetaClass_ctor(&tsuc_meta, "MSMTouchClient", IOUserClient_gMetaClass, sizeof(struct tsuc));
    tsuc_meta.vptr = tsuc_meta_vt;
}

void tsuc_meta_fini(void)
{
    OSMetaClass_dtor(&tsuc_meta);
}
