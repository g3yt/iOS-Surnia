/*
 * Bluetooth for iOS. BTServer and BlueTool look for /dev/uart.bluetooth but
 * talk through a kernel control socket, "com.apple.uart.bluetooth"; that is
 * this end of it. What they send is queued (the socket is locked then) and one
 * thread moves everything. The device tree says plain H4 (shim/src/xnu_prep.c)
 * and /etc/bluetool keeps BlueTool from loading Broadcom's firmware
 * (tools/sd_update.sh). #included by wcnss.c.
 */
#include "btcore.h"

struct ctl_reg {
    char name[96];
    uint32_t id, unit, flags, sendsize, recvsize;
    int (*connect)(void *ref, void *addr, void **info);
    int (*disconnect)(void *ref, uint32_t unit, void *info);
    int (*send)(void *ref, uint32_t unit, void *info, mbuf_t m, int flags);
    int (*setopt)(void *ref, uint32_t unit, void *info, int opt, void *data, uint32_t len);
    int (*getopt)(void *ref, uint32_t unit, void *info, int opt, void *data, uint32_t *len);
};
int ctl_register(struct ctl_reg *, void **ref);
int ctl_enqueuedata(void *ref, uint32_t unit, void *data, uint32_t len, uint32_t flags);
void *devfs_make_node(int dev, int chrblk, uint32_t uid, uint32_t gid, int perms, const char *fmt, ...);
mbuf_t mbuf_next(mbuf_t);
uint32_t mbuf_len(mbuf_t);

#define BT_QUEUE 32768u         /* a power of two */
static struct {
    const struct rpm_bus *bus;
    struct smd_chan cmd, acl;
    void *ref;
    uint8_t *q;
    volatile uint32_t in, out;  /* bytes queued and taken, ever */
    volatile uint32_t unit;     /* 0: nobody is connected */
    volatile uint32_t runs;     /* connections so far */
    uint32_t lost, logged, cmds, events, acl_out, acl_in;
    uint8_t termios[44];
    struct bt_in pkt;
    uint8_t up[BT_MAX];
} *bt;

static void bt_log(const char *way, const uint8_t *p, uint32_t n)
{
    char l[96];
    if (bt->logged >= 80u)
        return;
    bt->logged++;
    int at = snprintf(l, sizeof l, "BT: %s %u:", way, n);
    for (uint32_t i = 0; i < n && i < 16; i++)
        at += snprintf(l + at, sizeof l - (uint32_t)at, " %02x", p[i]);
    snprintf(l + at, sizeof l - (uint32_t)at, "\n");
    gpu_ramlog(l);
}

/* A new program takes the line over from the one before. */
static int bt_connect(void *ref, void *addr, void **info)
{
    (void)ref;
    *info = bt;
    bt->unit = ((uint32_t *)addr)[2];
    bt->runs++;
    bt->logged = 0;
    wc_log("Bluetooth: connected, unit", (int)bt->unit);
    return 0;
}

static int bt_disconnect(void *ref, uint32_t unit, void *info)
{
    (void)ref;
    (void)info;
    if (bt->unit == unit)
        bt->unit = 0;
    char l[128];
    snprintf(l, sizeof l, "BT: closed; %u commands, %u events, data %u out %u in, lost %u, bad %u\n", bt->cmds, bt->events,
             bt->acl_out, bt->acl_in, bt->lost, bt->pkt.bad);
    gpu_ramlog(l);
    return 0;
}

static int bt_send(void *ref, uint32_t unit, void *info, mbuf_t m, int flags)
{
    (void)ref;
    (void)info;
    (void)flags;
    uint32_t n = 0, in = bt->in;
    for (mbuf_t k = m; k; k = mbuf_next(k))
        n += mbuf_len(k);
    if (unit != bt->unit || n > BT_QUEUE - (in - bt->out)) {
        bt->lost += n;          /* the whole write, or the framing would be lost with it */
        n = 0;
    }
    for (uint32_t done = 0; done < n;) {
        uint32_t at = (in + done) % BT_QUEUE, part = n - done;
        if (part > BT_QUEUE - at)
            part = BT_QUEUE - at;
        mbuf_copydata(m, done, part, bt->q + at);
        done += part;
    }
    __asm__ volatile("dmb ish" ::: "memory");
    bt->in = in + n;
    mbuf_freem(m);
    return 0;
}

/* The serial line's settings: kept, and nothing else. */
static int bt_setopt(void *ref, uint32_t unit, void *info, int opt, void *data, uint32_t len)
{
    (void)ref;
    (void)unit;
    (void)info;
    if (data && len == sizeof bt->termios && (opt & 0xff) >= 20 && (opt & 0xff) <= 22)  /* TIOCSETA, SETAW, SETAF */
        memcpy(bt->termios, data, len);
    return 0;
}

static int bt_getopt(void *ref, uint32_t unit, void *info, int opt, void *data, uint32_t *len)
{
    (void)ref;
    (void)unit;
    (void)info;
    (void)opt;
    if (data) {
        bzero(data, *len);
        memcpy(data, bt->termios, *len < sizeof bt->termios ? *len : sizeof bt->termios);
    }
    return 0;
}

static void bt_up(uint8_t *p, uint32_t n)
{
    uint32_t unit = bt->unit;
    bt_log(p[0] == BT_EVENT ? "event" : "data in", p + 1, n - 1);
    for (int t = 0; unit && unit == bt->unit; t++) {
        if (!ctl_enqueuedata(bt->ref, unit, p, n, 0))
            return;
        if (t == 200)           /* nobody reads: 0.4 s */
            break;
        IOSleep(2);
    }
    bt->lost += n;
}

static void bt_down(uint32_t n)
{
    uint8_t *p = bt->pkt.b, ev[8];
    uint32_t k;
    int rc = 0;
    if (p[0] == BT_CMD) {
        bt->cmds++;
        bt_log("command", p + 1, n - 1);
        if ((k = bt_answer(p + 1, n - 1, ev)))
            bt_up(ev, k);
        else
            rc = wcn_send(bt->bus, &bt->cmd, p + 1, n - 1, 500);
    } else if (p[0] == BT_ACL) {
        bt->acl_out++;
        rc = wcn_send(bt->bus, &bt->acl, p + 1, n - 1, 500);
    }
    if (rc) {
        bt->lost += n;
        wc_log("Bluetooth: a packet was not taken", rc);
    }
}

static void bt_thread(void *arg, int wr)
{
    uint32_t run = 0, idle = 0;
    (void)arg;
    (void)wr;
    for (;;) {
        int busy = 0, n;
        if (run != bt->runs) {
            run = bt->runs;
            bt->pkt.have = 0;
        }
        for (uint32_t out = bt->out; out != bt->in;) {
            __asm__ volatile("dmb ish" ::: "memory");
            uint32_t len = bt_byte(&bt->pkt, bt->q[out % BT_QUEUE]);
            bt->out = ++out;
            busy = 1;
            if (len) {
                bt_down(len);
                break;          /* answers in between */
            }
        }
        if ((n = wcn_recv(bt->bus, &bt->cmd, bt->up + 1, BT_MAX - 1, 0)) > 0) {
            bt->up[0] = BT_EVENT;
            bt->events++;
            bt_up(bt->up, (uint32_t)n + 1);
            busy = 1;
        }
        if ((n = wcn_recv(bt->bus, &bt->acl, bt->up + 1, BT_MAX - 1, 0)) > 0) {
            bt->up[0] = BT_ACL;
            bt->acl_in++;
            bt_up(bt->up, (uint32_t)n + 1);
            busy = 1;
        }
        idle = busy ? 0 : idle + 1;
        if (!busy)
            IOSleep(!bt->unit ? 50 : idle < 100 ? 2 : 10);
    }
}

int IORegistryEntry_init(void *self, void *properties) KSYM("_ZN15IORegistryEntry4initEP12OSDictionary");
int IORegistryEntry_setPropertyData(void *self, const char *key, const void *bytes, uint32_t len)
    KSYM("_ZN15IORegistryEntry11setPropertyEPKcPvj");
void IORegistryEntry_setName(void *self, const char *name, const void *plane)
    KSYM("_ZN15IORegistryEntry7setNameEPKcPK15IORegistryPlane");
void *IOService_getResourceService(void) KSYM("_ZN9IOService18getResourceServiceEv");

/* BTServer and BlueTool look for a service named "bluetooth" and read these from
 * it; without one BTServer says "No bluetooth on this device" and ends (2026-12-22).
 * The 4S's own entry stays hidden (shim, xnu_disable_iphone_devices): Apple's
 * BTReset would take it and drive pins this phone does not have. */
static int bt_publish(void)
{
    static const uint8_t addr[6] = { 0x02, 0x53, 0x55, 0x52, 0x4e, 0x02 };     /* as wcnss.c gives the radio */
    static const uint32_t speed = 2400000, h4 = 1;
    void **o = (void **)OSObject_new(SIZEOF_IOSERVICE);
    if (!o)
        return -1;
    bzero(o, SIZEOF_IOSERVICE);
    IOService_ctor(o, IOService_gMetaClass);
    *o = (void *)VT_SLOTS(IOService_vtable);
    if (!IORegistryEntry_init(o, 0))
        return -2;
    IORegistryEntry_setName(o, "bluetooth", 0);
    IORegistryEntry_setPropertyData(o, "local-mac-address", addr, 6);
    IORegistryEntry_setPropertyData(o, "transport-speed", &speed, 4);
    IORegistryEntry_setPropertyData(o, "transport-encoding", &h4, 4);
    if (!IOService_attach(o, IOService_getResourceService()))
        return -3;
    IOService_registerService(o, 0);
    return 0;
}

/* cmd is open already; the data channel, the socket and the name in /dev. */
static int bt_start(const struct rpm_bus *b, const struct smd_chan *cmd)
{
    static struct ctl_reg reg = { "com.apple.uart.bluetooth", 0, 0, 4 /* a stream */, 65536, 65536,
                                  bt_connect, bt_disconnect, bt_send, bt_setopt, bt_getopt };
    void *th = 0;
    int rc = -1;
    bt = IOMalloc(sizeof *bt);
    if (!bt)
        return -1;
    bzero(bt, sizeof *bt);
    bt->bus = b;
    bt->cmd = *cmd;
    bt->q = (uint8_t *)IOMalloc(BT_QUEUE);
    if (!bt->q || (rc = wcn_find(b, "APPS_RIVA_BT_ACL", &bt->acl)) || (rc = smd_open(b, &bt->acl, 3000)) ||
        (rc = ctl_register(&reg, &bt->ref)) || (rc = kernel_thread_start(bt_thread, 0, &th)))
        return rc;
    /* Only has to be there; opened, it is /dev/null. */
    if (!devfs_make_node(3 << 24 | 2, 0, 0, 0, 0666, "uart.bluetooth"))
        return -2;
    return bt_publish();
}

#ifdef BT_TEST
int sock_socket(int domain, int type, int proto, void *upcall, void *cookie, void **so);
int sock_ioctl(void *so, uint32_t cmd, void *arg);
int sock_connect(void *so, const void *to, int flags);
int sock_setsockopt(void *so, int level, int name, const void *val, int len);
int sock_send(void *so, const void *msg, int flags, uint32_t *sent);
int sock_receive(void *so, void *msg, int flags, uint32_t *got);
void sock_close(void *so);

/* BTServer's part, from the kernel: the same socket, a few commands, and a search
 * for devices nearby (6 s). */
static void bt_test(void)
{
    static const uint8_t say[] = { 1, 3, 0x0c, 0,  1, 1, 0x10, 0,  1, 9, 0x10, 0,  1, 5, 0x10, 0,  1, 0x18, 0xfc, 2, 0, 0,
                                   /* event mask with low energy, listen all the time, start */
                                   1, 1, 0x0c, 8, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f,
                                   1, 0x0b, 0x20, 7, 0, 0x10, 0, 0x10, 0, 0, 0,  1, 0x0c, 0x20, 2, 1, 0,
                                   1, 1, 4, 5, 0x33, 0x8b, 0x9e, 5, 0 };
    static uint32_t info[25], to[8];
    static uint8_t got[1024], tio[44];
    static struct bt_in in;
    const uint32_t tv[2] = { 9, 0 };
    void *so = 0;
    struct mach_timespec wait = { 5, 0 };
    void *me = IOService_waitForService(IOService_nameMatching("bluetooth", 0), &wait);
    wc_log(me && IORegistryEntry_getProperty(me, "transport-encoding") ? "BT TEST: found by name" : "BT TEST: NOT found by name", 0);
    uint32_t iov[2], msg[7] = { 0, 0, (uint32_t)(uintptr_t)iov, 1, 0, 0, 0 }, n, events = 0, found = 0, le = 0, done = 0;
    const char *name = "com.apple.uart.bluetooth";
    for (int i = 0; name[i]; i++)
        ((char *)&info[1])[i] = name[i];
    int rc = sock_socket(32, 1, 2, 0, 0, &so);
    if (rc || (rc = sock_ioctl(so, 0xc0644e03u, info))) {
        wc_log("BT TEST: no socket", rc);
        return;
    }
    to[0] = 32 | 32 << 8 | 2 << 16;
    to[1] = info[0];
    if ((rc = sock_connect(so, to, 0)) || (rc = sock_setsockopt(so, 2, (int)0x802c7414u, tio, 44))) {
        wc_log("BT TEST: no connection", rc);
        sock_close(so);
        return;
    }
    sock_setsockopt(so, 0xffff, 0x1006, tv, 8);
    /* one command at a time, as its answer comes; in two pieces, to try the framing */
    for (uint32_t at = 0; !done;) {
        if (at < sizeof say) {
            uint32_t len = 4u + say[at + 3], half[2] = { 2, len - 2 };
            for (int k = 0; k < 2 && !rc; k++) {
                iov[0] = (uint32_t)(uintptr_t)(say + at + 2 * k);
                iov[1] = half[k];
                rc = sock_send(so, msg, 0, &n);
            }
            at += len;
        }
        for (int answered = 0; !rc && !answered && !done;) {
            iov[0] = (uint32_t)(uintptr_t)got;
            iov[1] = sizeof got;
            n = 0;
            if ((rc = sock_receive(so, msg, 0, &n)) || !n)
                break;
            for (uint32_t i = 0; i < n; i++)
                if (bt_byte(&in, got[i])) {
                    events++;
                    answered |= in.b[1] == 0x0e || (in.b[1] == 0x0f && at < sizeof say);
                    found += in.b[1] == 0x02 || in.b[1] == 0x22 || in.b[1] == 0x2f;
                    le += in.b[1] == 0x3e;
                    done = in.b[1] == 0x01;
                }
        }
        if (rc || !n)
            break;
    }
    sock_close(so);
    char l[128];
    snprintf(l, sizeof l, "BT TEST: %s: %u events, %u devices answered, %u low-energy reports, bad %u, error %d\n", done ? "DONE" : "STOPPED", events,
             found, le, in.bad, rc);
    gpu_ramlog(l);
}
#endif
