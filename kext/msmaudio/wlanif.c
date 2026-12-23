/*
 * en0, iOS's side of the Wi-Fi link (docs/WIFI-PLAN.md): an Ethernet interface
 * made with the kernel's own ifnet calls. Address, routes and names are iOS's
 * business (configd, asked by the service tools/netprefs.py puts in its
 * settings). The Wi-Fi thread polls the rings, renews keys, and joins again when
 * the network is lost. #included by wlan.c.
 */
typedef void *ifnet_t;
typedef void *mbuf_t;
struct ifnet_init {
    const void *uniqueid;
    uint32_t uniqueid_len;
    const char *name;
    uint32_t unit, family, type;
    int (*output)(ifnet_t, mbuf_t);
    void *demux, *add_proto, *del_proto, *check_multi, *framer, *softc;
    int (*ioctl)(ifnet_t, uint32_t, void *);
    void *set_bpf_tap, *detach, *event;
    const void *broadcast;
    uint32_t broadcast_len;
};
_Static_assert(sizeof(struct ifnet_init) == 76, "ifnet_init_params");
struct link_event { uint32_t len, vendor, class, subclass, id, code, family, unit; char name[16]; };
struct ifstat { uint32_t in, in_bytes, in_err, out, out_bytes, out_err, coll, dropped; };
int ifnet_allocate(const struct ifnet_init *, ifnet_t *);
int ifnet_attach(ifnet_t, const void *sockaddr_dl);
int ifnet_set_mtu(ifnet_t, uint32_t);
int ifnet_set_hdrlen(ifnet_t, uint8_t);
int ifnet_set_baudrate(ifnet_t, uint64_t);
int ifnet_set_flags(ifnet_t, uint16_t flags, uint16_t mask);
uint16_t ifnet_flags(ifnet_t);
int ifnet_event(ifnet_t, struct link_event *);
int ifnet_input(ifnet_t, mbuf_t, const struct ifstat *);
int ifnet_stat_increment_out(ifnet_t, uint32_t packets, uint32_t bytes, uint32_t errors);
int ether_demux(void), ether_add_proto(void), ether_del_proto(void), ether_check_multi(void), ether_frameout(void);
int mbuf_allocpacket(int how, uint32_t len, unsigned *chunks, mbuf_t *);
void *mbuf_data(mbuf_t);
int mbuf_setdata(mbuf_t, void *, uint32_t);
void mbuf_pkthdr_setheader(mbuf_t, void *);
void mbuf_pkthdr_setlen(mbuf_t, uint32_t);
int mbuf_pkthdr_setrcvif(mbuf_t, ifnet_t);
uint32_t mbuf_pkthdr_len(mbuf_t);
int mbuf_copydata(mbuf_t, uint32_t off, uint32_t len, void *);
void mbuf_freem(mbuf_t);

#define IFF_BASE    0x8802u              /* broadcast, simplex, multicast */
#define IFF_RUNNING 0x0040u
#define WL_MTU      1500u
#define WL_LOST_MS  10000u

static ifnet_t wl_if;
static volatile int wl_up;               /* keys in place: frames may pass */
static unsigned wl_if_in, wl_if_out, wl_if_drop, wl_plain;
static uint32_t wl_busy_ms;              /* the last frame either way */

/* From iOS: an Ethernet frame. */
static int wl_output(ifnet_t ifp, mbuf_t m)
{
    static uint8_t e[14 + WL_MTU], f[32 + WL_MTU];
    static uint8_t ip[4];
    uint32_t n = mbuf_pkthdr_len(m);
    int rc = -1;
    lck_mtx_lock(wl_tx_lock);
    if (wl_up && n > 14 && n <= sizeof e && !mbuf_copydata(m, 0, n, e)) {
        uint16_t type = (uint16_t)(e[12] << 8 | e[13]);
        rc = wl_send_locked(f, wlan_data(f, &wl_link, e, type, e + 14, n - 14));
        if (type == 0x0800 && n >= 34 && e[26] && (e[26] != ip[0] || e[27] != ip[1] || e[28] != ip[2] || e[29] != ip[3])) {
            char l[80];
            for (int i = 0; i < 4; i++)
                ip[i] = e[26 + i];
            snprintf(l, sizeof l, "WCNSS: en0 now sends as %u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
            gpu_ramlog(l);
        }
    }
    if (rc)
        wl_if_drop++;
    else
        wl_if_out++;
    wl_busy_ms = wd_ms();
    lck_mtx_unlock(wl_tx_lock);
    mbuf_freem(m);
    ifnet_stat_increment_out(ifp, !rc, rc ? 0 : n, !!rc);
    return rc ? 55 : 0;                         /* ENOBUFS */
}

/* From the network; 1: taken (or not for us), 0: for the Wi-Fi thread. */
static int wl_deliver(const uint8_t *f, uint32_t len)
{
    static uint8_t last[2];
    static int seen;
    uint32_t at;
    uint16_t type;
    mbuf_t m;
    if (!wl_up || (f[0] & 0x0cu) != 0x08u)
        return 0;
    if (wlan_payload(f, len, &type, &at))
        return 1;
    if (!wl_same(f + 4, wl_link.self) && !(f[4] & 1u))
        return 1;
    if (seen < 3) {
        char l[96];
        snprintf(l, sizeof l, "WCNSS: data frame, control %02x%02x, type %04x, %u bytes\n", f[1], f[0], type, len - at);
        gpu_ramlog(l);
        seen++;
    }
    if (type == 0x888e)                         /* key messages carry their own proof */
        return 0;
    if (!(f[1] & 0x40u)) {                      /* the engine leaves the mark on what it decrypted (run wif1) */
        wl_plain++;
        return 1;
    }
    if (!(f[4] & 1u)) {                         /* sent again though we had it */
        int again = (f[1] & 8u) && f[22] == last[0] && f[23] == last[1];
        last[0] = f[22];
        last[1] = f[23];
        if (again)
            return 1;
    }
    uint32_t n = len - at;
    if (wl_same(f + 16, wl_link.self) || (f[1] & 4u) || (f[22] & 15u) || n > WL_MTU + 8u)
        return 1;                               /* our own, sent on; fragments */
    if (mbuf_allocpacket(1, 16 + n, 0, &m)) {
        wl_if_drop++;
        return 1;
    }
    uint8_t *p = (uint8_t *)mbuf_data(m);
    if (mbuf_setdata(m, p + 16, n)) {           /* the IP header on a word */
        mbuf_freem(m);
        wl_if_drop++;
        return 1;
    }
    for (int i = 0; i < 6; i++) {
        p[2 + i] = f[4 + i];
        p[8 + i] = f[16 + i];
    }
    p[14] = (uint8_t)(type >> 8);
    p[15] = (uint8_t)type;
    for (uint32_t i = 0; i < n; i++)
        p[16 + i] = f[at + i];
    mbuf_pkthdr_setlen(m, n);
    mbuf_pkthdr_setheader(m, p + 2);
    mbuf_pkthdr_setrcvif(m, wl_if);
    struct ifstat st = { 1, n + 14, 0, 0, 0, 0, 0, 0 };
    wl_if_in++;
    wl_busy_ms = wd_ms();
    ifnet_input(wl_if, m, &st);
    return 1;
}

static int wl_ioctl(ifnet_t ifp, uint32_t cmd, void *data)
{
    static uint32_t known[16];
    static unsigned n;
    uint32_t *w = (uint32_t *)data;
    int rc = 0;
    switch (cmd) {
    case 0x80206910u:                           /* SIOCSIFFLAGS */
        ifnet_set_flags(ifp, ifnet_flags(ifp) & 1u ? IFF_RUNNING : 0, IFF_RUNNING);
        break;
    case 0x80206931u:                           /* SIOCADDMULTI, SIOCDELMULTI: all of them come */
    case 0x80206932u:
        break;
    case 0x80206934u:                           /* SIOCSIFMTU */
        rc = w[4] >= 576u && w[4] <= WL_MTU ? ifnet_set_mtu(ifp, w[4]) : 22;
        break;
    case 0xc0286938u:                           /* SIOCGIFMEDIA: Ethernet, full duplex */
        w[4] = w[7] = 0x100020u;
        w[5] = 0;
        w[6] = wl_up ? 3 : 1;
        w[8] = 0;
        break;
    default:
        rc = 102;                               /* EOPNOTSUPP */
    }
    unsigned i = 0;
    while (i < n && known[i] != cmd)
        i++;
    if (i == n && n < 16) {
        char l[80];
        known[n++] = cmd;
        snprintf(l, sizeof l, "WCNSS: en0 asked %08x: %d\n", cmd, rc);
        gpu_ramlog(l);
    }
    return rc;
}

static int wl_attach(void)
{
    static const uint8_t all[6] = { 255, 255, 255, 255, 255, 255 };
    struct ifnet_init p = {
        .name = "en", .unit = 0, .family = 2, .type = 6, .output = wl_output, .demux = (void *)ether_demux,
        .add_proto = (void *)ether_add_proto, .del_proto = (void *)ether_del_proto,
        .check_multi = (void *)ether_check_multi, .framer = (void *)ether_frameout, .ioctl = wl_ioctl,
        .broadcast = all, .broadcast_len = 6,
    };
    uint8_t dl[20] = { 20, 18, 0, 0, 6, 0, 6, 0 };
    for (int i = 0; i < 6; i++)
        dl[8 + i] = wl_link.self[i];
    int rc = ifnet_allocate(&p, &wl_if);
    if (!rc) {
        ifnet_set_mtu(wl_if, WL_MTU);
        ifnet_set_hdrlen(wl_if, 14);
        ifnet_set_baudrate(wl_if, 54000000);
        ifnet_set_flags(wl_if, IFF_BASE, 0xffff);
        rc = ifnet_attach(wl_if, dl);
    }
    wc_log("en0 made, status", rc);
    return rc;
}

static void wl_link_event(int up)
{
    struct link_event e = { sizeof e, 1, 1, 2, 0, up ? 13 : 12, 2, 0, "en" };
    lck_mtx_lock(wl_tx_lock);
    wl_up = up;
    lck_mtx_unlock(wl_tx_lock);
    ifnet_event(wl_if, &e);
}

#ifndef WIFI
#include "wlantest.c"
#endif

/* The time on the network, until it is lost (or a test has seen enough). */
static void wl_serve(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    char l[144];
    uint32_t at, now, told = wd_ms(), look = told;
    uint16_t type;
    wl_ap_ms = told;
    for (;;) {
        const struct wl_got *g = wl_wait(0);
        now = wd_ms();
        if (g && wl_same(g->f + 10, wl_link.ap.bssid)) {
            if (g->f[0] == 0xc0 || g->f[0] == 0xa0) {
                wc_log("the network ended it, reason", g->f[24] | g->f[25] << 8);
                return;
            }
            if (!wlan_payload(g->f, g->len, &type, &at) && type == 0x888e &&
                wl_eapol(b, c, m, &wl_wpa, g->f + at, g->len - at) < 0)
                return;
        }
        if (now - look >= 200) {
            look = now;
            for (int n; (n = wcn_recv(b, c, m, WLAN_MSG_MAX, 0)) > 0;)
                wc_log("Wi-Fi message", m[0] | m[1] << 8);
            if (now - wl_ap_ms > WL_LOST_MS) {
                gpu_ramlog("WCNSS: nothing more heard from the network\n");
                return;
            }
            if (wl_tx_full > 100) {
                gpu_ramlog("WCNSS: the engine sends no more\n");
                return;
            }
        }
        if (now - told >= 60000u) {
            told = now;
            snprintf(l, sizeof l, "WCNSS: en0: %u in, %u out, %u dropped, %u lost, %u beacons, %u unprotected\n", wl_if_in,
                     wl_if_out, wl_if_drop, wl_q_lost, wl_ap_beacons, wl_plain);
            gpu_ramlog(l);
        }
#ifndef WIFI
        if (wl_test_done)
            return;
#endif
        if (!g)
            IOSleep(now - wl_busy_ms < 300u ? 1 : 5);
    }
}

/* On the network for good. */
static int wl_stay(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    static uint8_t f[32];
    unsigned nap = 5;
    int rc;
#ifndef WIFI
    unsigned round = 0, good = 0;
#endif
    for (;;) {
        if (!(rc = wl_scan(b, c, m)) && !(rc = wl_join(b, c, m))) {
#ifndef WIFI
            good++;
            if (!round && (rc = wl_dhcp()))
                return rc;
#endif
            if (!wl_if && (rc = wl_attach()))
                return rc;
            wl_link_event(1);
            gpu_ramlog("WCNSS: ONLINE\n");
            nap = 5;
#ifndef WIFI
            wl_test_start();
#endif
            wl_serve(b, c, m);
            wl_link_event(0);
        }
        if (wl_link.joined) {
            wl_send(f, wlan_deauth(f, &wl_link));
            IOSleep(20);
        }
        wl_leave(b, c, m);
#ifndef WIFI
        char l[96];
        snprintf(l, sizeof l, "WCNSS: ROUND %u, way %d: %d\n", round, wl_way, rc);
        gpu_ramlog(l);
        if (rc) {
            good = 0;
            wl_way++;
        }
        if (good == 3 || ++round == 7 || wl_way == 4)
            return rc ? rc : wl_test_result;
        nap = 2;
#endif
        IOSleep(nap * 1000u);
        nap = nap < 60 ? nap * 2 : 60;
    }
}
