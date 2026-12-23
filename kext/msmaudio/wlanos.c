/*
 * The Wi-Fi link as iOS's own service sees it: wifid looks for an IOKit object of
 * class IO80211Interface below an IO80211Controller, reads its "BSD Name", then
 * sends its requests to that interface (a80211.c) and waits for events. Apple's
 * classes of those names live in the IO80211 family, which no driver of this
 * phone ever loads, so plain IOServices may carry the names. #included by wlan.c.
 */
static struct a8 wl_ui;

struct kev_msg { uint32_t vendor, class, subclass, code; struct { uint32_t len; const void *p; } dv[5]; };
int kev_post_msg(struct kev_msg *);
int IORegistryEntry_init(void *self, void *properties) KSYM("_ZN15IORegistryEntry4initEP12OSDictionary");
int IORegistryEntry_setPropertyData(void *self, const char *key, const void *bytes, uint32_t len)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcPvj");
void *IOService_getResourceService(void) KSYM("_ZN9IOService18getResourceServiceEv");

static void wl_event(uint32_t code, const void *data, uint32_t len)
{
    static const char name[16] = "en0";
    struct kev_msg m = { 1, 6, 1, code, { { sizeof name, name }, { len, data } } };
    kev_post_msg(&m);
}

/* The two classes (registered by kmod.c as the kext loads) and their objects. */
static struct { vfn *vptr; uint32_t fields[5]; } wl_meta[2];
static const void *wl_ctl_class(const void *self) { (void)self; return &wl_meta[0]; }
static const void *wl_if_class(const void *self) { (void)self; return &wl_meta[1]; }

void wl_meta_init(void)
{
    OSMetaClass_ctor(&wl_meta[0], "IO80211Controller", IOService_gMetaClass, SIZEOF_IOSERVICE);
    OSMetaClass_ctor(&wl_meta[1], "IO80211Interface", IOService_gMetaClass, SIZEOF_IOSERVICE);
}

static void *wl_object(int which, void *provider)
{
    vfn *vt = (vfn *)IOMalloc(VT_IOSERVICE_SLOTS * sizeof *vt), *base = VT_SLOTS(IOService_vtable);
    vfn **o = (vfn **)OSObject_new(SIZEOF_IOSERVICE);
    if (!vt || !o)
        return 0;
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        vt[i] = base[i];
    vt[VT_GETMETACLASS] = which ? (vfn)wl_if_class : (vfn)wl_ctl_class;
    bzero(o, SIZEOF_IOSERVICE);
    IOService_ctor(o, &wl_meta[which]);
    *o = vt;
    OSMetaClass_instanceConstructed(&wl_meta[which]);
    if (!IORegistryEntry_init(o, 0))
        return 0;
    if (which) {                                /* what SystemConfiguration takes an interface's kind from */
        IORegistryEntry_setPropertyStr(o, "BSD Name", "en0");
        IORegistryEntry_setPropertyStr(o, "IOInterfaceNamePrefix", "en");
        IORegistryEntry_setPropertyNum(o, "IOInterfaceUnit", 0, 32);
        IORegistryEntry_setPropertyNum(o, "IOInterfaceType", 6, 32);    /* IFT_ETHER */
        IORegistryEntry_setPropertyBool(o, "IOBuiltin", 1);
        IORegistryEntry_setPropertyBool(o, "IOPrimaryInterface", 1);
        IORegistryEntry_setPropertyData(o, "IOMACAddress", wl_link.self, 6);
    }
    if (!IOService_attach(o, provider))
        return 0;
    IOService_registerService(o, 0);
    return o;
}

static int wl_publish(void)
{
    void *c = wl_object(0, IOService_getResourceService());
    int rc = c && wl_object(1, c) ? 0 : -1;
    wc_log("shown to iOS as its Wi-Fi interface, status", rc);
    return rc;
}

/* A request from a process, in its context. */
static int wl_request(uint32_t cmd, struct a8_req *r)
{
    uint8_t buf[A8_ANSWER_MAX], ie[A8_IE_MAX];
    uint32_t n = r->len < sizeof buf ? r->len : sizeof buf, to = 0;
    const struct a8_net *net;
    int rc;
    if (cmd == A8_SIOCSET) {
        if (r->len && r->data && copyin(r->data, buf, n))
            return 14;
        lck_mtx_lock(wl_tx_lock);
        rc = a8_set(&wl_ui, r->type, r->val, buf, r->data ? n : 0);
        lck_mtx_unlock(wl_tx_lock);
        bzero(buf, sizeof buf);                 /* a key may have been in it */
    } else if (r->type == A8_SCAN_RESULT || r->type == A8_CURRENT) {
        if (r->len < A8_SCAN_LEN || copyin(r->data, buf, A8_SCAN_LEN))
            return 14;
        uint32_t room = buf[134] | (uint32_t)buf[135] << 8;
        to = *(const uint32_t *)(const void *)(buf + 136);
        lck_mtx_lock(wl_tx_lock);
        rc = r->type == A8_CURRENT ? a8_current(&wl_ui, buf, &net) : a8_scan_next(&wl_ui, buf, &net, wd_ms());
        if (!rc) {
            n = net->ie_len < room ? net->ie_len : room;
            for (uint32_t i = 0; i < n; i++)
                ie[i] = net->ie[i];
        }
        lck_mtx_unlock(wl_tx_lock);
        static uint32_t given, lists;
        if (rc && r->type == A8_CURRENT)
            return rc;
        if (rc) {
            if (lists++ < 40u) {
                char l[80];
                snprintf(l, sizeof l, "WCNSS: iOS read a list: %u networks, then %d\n", given, rc);
                gpu_ramlog(l);
            }
            given = 0;
            return rc;
        }
        given += r->type == A8_SCAN_RESULT;
        buf[134] = (uint8_t)n;
        buf[135] = (uint8_t)(n >> 8);
        if (copyout(ie, to, n) || copyout(buf, r->data, 136))
            rc = 14;
    } else {
        lck_mtx_lock(wl_tx_lock);
        rc = a8_get(&wl_ui, r->type, &r->val, buf, &n);
        lck_mtx_unlock(wl_tx_lock);
        if (!rc && r->data && r->len) {
            r->len = n;
            if (copyout(buf, r->data, n))
                rc = 14;
        }
    }
    static uint32_t seen[8];                    /* each kind once, in the log */
    uint32_t k = (cmd == A8_SIOCSET ? 0 : 128u) + r->type;
    if (r->type < 128u && !(seen[k / 32] & 1u << k % 32)) {
        char l[80];
        seen[k / 32] |= 1u << k % 32;
        snprintf(l, sizeof l, "WCNSS: iOS %s %u: %d\n", cmd == A8_SIOCSET ? "sets" : "asks", r->type, rc);
        gpu_ramlog(l);
    }
    return rc;
}
