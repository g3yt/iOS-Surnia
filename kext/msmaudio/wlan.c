/*
 * Wi-Fi (docs/WIFI-PLAN.md): the MAC layer's rings, a scan that only listens
 * (each channel for 120 ms), and joining the network the image names (WCN_NET):
 * authentication, association, WPA2's key exchange. iOS's side of it, en0, is
 * wlanif.c. In a test image a DHCP offer is asked for here, before iOS is up.
 * #included by wcnss.c.
 *
 * The rings are polled; no interrupts yet. The address is a made-up one, not
 * the phone's own.
 */
#include "wlancore.h"
#include "wpa.h"
void read_random(void *buf, uint32_t n);

#define DXE_PHYS     0x0a202000u
#define CCU_PHYS     0x0a204000u
#define CCU_INT_SEL  0x10dcu
#define RX_N         32u                 /* buffers a ring */
#define WL_CHANNELS  13u
#define WL_LISTEN_MS 120u

static volatile uint32_t *dxe;
static volatile uint8_t *rx_mem;         /* uncached: two rings, then their buffers */
static struct wlan_bss wl_net[40];
static unsigned wl_nets, wl_frames, wl_beacons, wl_dropped;

/* Memory: a page with the four rings' descriptors (1 KB each: the two receive
 * rings at 0 and 2 KB, the transmit rings behind them), the receive buffers, then
 * a page a frame to send (its header at 0, the frame at 128). */
#define TX_N         16u                 /* frames a transmit ring */
#define TX_PAGE      (1u + 2u * RX_N)
static uint32_t wl_phys;
static struct wlan_link wl_link;

/* Frames for the one waiting (wl_wait): all but beacons. */
#define WL_FRAME_MAX 1700u
struct wl_got { uint32_t len; uint8_t f[WL_FRAME_MAX]; };
#define WL_QUEUE 8u
static struct wl_got *wl_q;
static unsigned wl_q_in, wl_q_out, wl_q_lost;

/* Send, then the answer of the type one above; its status, or below 0. */
static int wl_ask(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m, uint32_t len, const char *what)
{
    uint32_t want = ((uint32_t)m[0] | (uint32_t)m[1] << 8) + 1u;
    char l[112];
    int rc = wcn_send(b, c, m, len, 1000);
    for (int k = 0; !rc && k < 12; k++) {
        int n = wcn_recv(b, c, m, WLAN_MSG_MAX, 5000);
        if (n < 0) {
            rc = n;
            break;
        }
        uint32_t type = (uint32_t)m[0] | (uint32_t)m[1] << 8;
        if (type == want && n >= 12)
            return (int)((uint32_t)m[8] | (uint32_t)m[9] << 8);
        snprintf(l, sizeof l, "WCNSS: Wi-Fi message %u, %d bytes, during %s\n", type, n, what);
        gpu_ramlog(l);
    }
    snprintf(l, sizeof l, "WCNSS: %s: no answer (%d)\n", what, rc);
    gpu_ramlog(l);
    return rc ? rc : WCN_ETIMEOUT;
}

static int wl_rings(void)
{
    uint32_t bytes = 4096u * (TX_PAGE + 2u * TX_N), phys;
    void *mem = IOMallocContiguous(bytes, 4096, &phys);
    wl_q = (struct wl_got *)IOMalloc(WL_QUEUE * sizeof *wl_q);
    if (!mem || !wl_q)
        return -1;
    wl_phys = phys;
    for (uint32_t i = 0; i < bytes / 4u; i++)
        ((uint32_t *)mem)[i] = 0;
    flush_dcache((uint32_t)(uintptr_t)mem, bytes, 0);           /* from here on through the uncached view only */
    rx_mem = (volatile uint8_t *)ml_io_map(phys, bytes);
    dxe = (volatile uint32_t *)ml_io_map(DXE_PHYS, 0x1000);
    volatile uint32_t *ccu = (volatile uint32_t *)ml_io_map(CCU_PHYS, 0x2000);
    dxe[DXE_RESET / 4] = DXE_RESET_VAL;
    ccu[CCU_INT_SEL / 4] = (1u << 3 | 1u << 1) << 16 | 1u << 0 | 1u << 4;
    static const struct dxe_rx *const ch[2] = { &dxe_rx_low, &dxe_rx_high };
    for (uint32_t r = 0; r < 2; r++) {
        uint32_t at = r * 2048u;
        volatile struct dxe_desc *d = (volatile struct dxe_desc *)(void *)(uintptr_t)(rx_mem + at);
        dxe_ring(d, phys + at, phys + 4096u * (1u + r * RX_N), RX_N, ch[r]);
        __asm__ volatile("dsb sy" ::: "memory");
        volatile uint32_t *reg = dxe + ch[r]->reg / 4;
        reg[DXE_CH_NEXT / 4] = phys + at;
        reg[DXE_CH_SRC / 4] = ch[r]->queue;
        reg[DXE_CH_DEST / 4] = d[0].next;               /* as Linux does */
        reg[DXE_CH_CTL / 4] = ch[r]->ch_ctl;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    static const struct dxe_tx *const tx[2] = { &dxe_tx_data, &dxe_tx_mgmt };
    for (uint32_t r = 0; r < 2; r++) {
        uint32_t at = 1024u + r * 2048u;
        volatile struct dxe_desc *d = (volatile struct dxe_desc *)(void *)(uintptr_t)(rx_mem + at);
        for (uint32_t i = 0; i < 2u * TX_N; i++) {
            d[i].src = phys + 4096u * (TX_PAGE + r * TX_N + i / 2u) + (i & 1u) * 128u;
            d[i].dst = DXE_TX_QUEUE;
            d[i].next = phys + at + 32u * ((i + 1u) % (2u * TX_N));
            d[i].ctrl = tx[r]->idle;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        dxe[(tx[r]->reg + DXE_CH_NEXT) / 4] = phys + at;
        dxe[(tx[r]->reg + DXE_CH_DEST) / 4] = DXE_TX_QUEUE;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    char l[112];
    snprintf(l, sizeof l, "WCNSS: rings at %08x; status low %08x high %08x\n", phys, dxe[(DXE_RX_LOW + 4) / 4],
             dxe[(DXE_RX_HIGH + 4) / 4]);
    gpu_ramlog(l);
    return 0;
}

static int wl_same(const uint8_t *a, const uint8_t *b)
{
    int i = 0;
    while (i < 6 && a[i] == b[i])
        i++;
    return i == 6;
}

static uint32_t wl_ap_ms;                /* the network's last sign of life */
static unsigned wl_ap_beacons;
static int wl_deliver(const uint8_t *f, uint32_t len);

static void wl_heard(const uint8_t *fr, const struct wlan_frame *f, uint8_t tuned)
{
    struct wlan_bss n;
    int ours = f->len >= 24 && wl_link.joined && wl_same(fr + 10, wl_link.ap.bssid);
    if (ours)
        wl_ap_ms = wd_ms();
    if (wlan_beacon(fr, f->len, &n)) {
        if (ours && wl_deliver(fr, f->len))
            return;
        if (wl_q_in - wl_q_out >= WL_QUEUE || f->len > WL_FRAME_MAX) {
            wl_q_lost++;
            return;
        }
        struct wl_got *q = &wl_q[wl_q_in % WL_QUEUE];
        q->len = f->len;
        for (uint32_t i = 0; i < f->len; i++)
            q->f[i] = fr[i];
        wl_q_in++;
        return;
    }
    wl_beacons++;
    wl_ap_beacons += (unsigned)ours;
    n.rssi = f->rssi;
    if (!n.channel)
        n.channel = f->channel ? f->channel : tuned;
    for (unsigned i = 0; i < wl_nets; i++)
        if (wl_same(wl_net[i].bssid, n.bssid)) {
            if (n.rssi > wl_net[i].rssi)
                wl_net[i].rssi = n.rssi;
            return;
        }
    if (wl_nets < sizeof wl_net / sizeof wl_net[0])
        wl_net[wl_nets++] = n;
}

static void wl_poll(uint8_t tuned)
{
    static const struct dxe_rx *const ch[2] = { &dxe_rx_low, &dxe_rx_high };
    static uint32_t head[2];
    static uint32_t copy[1024];
    for (uint32_t r = 0; r < 2; r++) {
        volatile struct dxe_desc *d = (volatile struct dxe_desc *)(void *)(uintptr_t)(rx_mem + r * 2048u);
        unsigned took = 0;
        while (took < RX_N && !(d[head[r]].ctrl & DXE_VALID)) {
            __asm__ volatile("dmb sy" ::: "memory");
            const volatile uint32_t *p =
                (const volatile uint32_t *)(const void *)(uintptr_t)(rx_mem + 4096u * (1u + r * RX_N + head[r]));
            struct wlan_frame f;
            for (uint32_t i = 0; i < WLAN_BD_WORDS; i++)
                copy[i] = p[i];
            if (!wl_frames++) {
                char l[128];
                snprintf(l, sizeof l, "WCNSS: first frame, ring %u: %08x %08x %08x %08x %08x, length %u\n", r, copy[0],
                         copy[1], copy[2], copy[3], copy[4], d[head[r]].len);
                gpu_ramlog(l);
            }
            if (wlan_rx(copy, &f)) {
                wl_dropped++;
            } else {
                for (uint32_t i = WLAN_BD_WORDS; i < (f.off + f.len + 3u) / 4u; i++)
                    copy[i] = p[i];
                wl_heard((const uint8_t *)copy + f.off, &f, tuned);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            d[head[r]].ctrl = ch[r]->ctrl;
            head[r] = (head[r] + 1u) % RX_N;
            took++;
        }
        if (took) {
            __asm__ volatile("dsb sy" ::: "memory");
            dxe[DXE_ENABLE / 4] = ch[r]->mask;
        }
    }
}

/* One frame out; the header's fields follow from its kind (wlan_txbd). */
static void *wl_tx_lock;
static unsigned wl_tx_full;              /* frames in a row that found no room */

static int wl_send_locked(const uint8_t *f, uint32_t len)
{
    static uint32_t head[2];
    uint32_t r = (f[0] & 0x0cu) == 0x08u ? 0 : 1, i = head[r], bd[WLAN_TXBD_WORDS];
    const struct dxe_tx *tx = r ? &dxe_tx_mgmt : &dxe_tx_data;
    volatile struct dxe_desc *d = (volatile struct dxe_desc *)(void *)(uintptr_t)(rx_mem + 1024u + r * 2048u) + 2u * i;
    volatile uint32_t *page = (volatile uint32_t *)(void *)(uintptr_t)(rx_mem + 4096u * (TX_PAGE + r * TX_N + i));
    for (int t = 0; (d[0].ctrl | d[1].ctrl) & DXE_VALID; t++) {
        if (t < 10 && !wl_tx_full) {
            IOSleep(1);
            continue;
        }
        if (!wl_tx_full++) {
            char l[112];
            snprintf(l, sizeof l, "WCNSS: transmit ring full: status %08x, control %08x\n",
                     dxe[(tx->reg + DXE_CH_STATUS) / 4], dxe[tx->reg / 4]);
            gpu_ramlog(l);
        }
        return -1;
    }
    wl_tx_full = 0;
    wlan_txbd(bd, &wl_link, f, len);
    for (uint32_t k = 0; k < WLAN_TXBD_WORDS; k++)
        page[k] = bd[k];
    for (uint32_t k = 0; k < len; k += 4) {
        uint32_t v = 0;
        for (uint32_t m = 0; m < 4 && k + m < len; m++)
            v |= (uint32_t)f[k + m] << 8 * m;
        page[32 + k / 4] = v;
    }
    d[0].len = 4u * WLAN_TXBD_WORDS;
    d[1].len = len;
    __asm__ volatile("dsb sy" ::: "memory");
    d[1].ctrl = tx->ctrl_frame;
    __asm__ volatile("dsb sy" ::: "memory");
    d[0].ctrl = tx->ctrl_bd;
    __asm__ volatile("dsb sy" ::: "memory");
    dxe[tx->reg / 4] = tx->ch_ctl;
    __asm__ volatile("dsb sy" ::: "memory");
    head[r] = (i + 1u) % TX_N;
    return 0;
}

static int wl_send(const uint8_t *f, uint32_t len)
{
    lck_mtx_lock(wl_tx_lock);
    int rc = wl_send_locked(f, len);
    lck_mtx_unlock(wl_tx_lock);
    return rc;
}

/* The next frame addressed to us or to everyone, or 0 after ms. */
static const struct wl_got *wl_wait(unsigned ms)
{
    static struct wl_got g;
    for (unsigned t = 0;; t += 2) {
        wl_poll(wl_link.ap.channel);
        while (wl_q_out != wl_q_in) {
            const struct wl_got *q = &wl_q[wl_q_out % WL_QUEUE];
            g.len = q->len;
            for (uint32_t i = 0; i < q->len; i++)
                g.f[i] = q->f[i];
            wl_q_out++;
            if (g.len >= 24 && ((g.f[4] & 1u) || wl_same(g.f + 4, wl_link.self)))
                return &g;
        }
        if (t >= ms)
            return 0;
        IOSleep(2);
    }
}

/* An answer to a management frame, asked up to four times; the frame's body. */
static const uint8_t *wl_exchange(const uint8_t *f, uint32_t len, uint8_t answer, uint32_t *n, const char *what)
{
    char l[112];
    for (int tries = 0; tries < 4; tries++) {
        if (wl_send(f, len))
            return 0;
        for (int k = 0; k < 20; k++) {
            const struct wl_got *g = wl_wait(400);
            if (!g)
                break;
            if (g->f[0] == answer && g->len >= 30) {
                *n = g->len - 24;
                return g->f + 24;
            }
            if (g->f[0] == 0xc0 || g->f[0] == 0xa0) {
                snprintf(l, sizeof l, "WCNSS: turned away during %s, reason %u\n", what, g->f[24] | g->f[25] << 8);
                gpu_ramlog(l);
            }
        }
    }
    snprintf(l, sizeof l, "WCNSS: %s: no answer from the network\n", what);
    gpu_ramlog(l);
    return 0;
}

#ifndef WIFI
static int wl_way = 1;                          /* the test tries more thorough ones when joining again fails */
#endif

static int wl_config(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m, int with_sta)
{
    struct wlan_link *k = &wl_link;
    int rc = wl_ask(b, c, m, wlan_config_bss_req(m, k), "network settings");
    if (rc)
        return rc;
    k->bss = m[12];
    k->bss_dpu = m[13];
    k->sign = m[14];
    k->bss_sta = m[19];
    if (!with_sta)
        return 0;
    if ((rc = wl_ask(b, c, m, wlan_config_sta_req(m, k), "station settings")))
        return rc;
    k->sta = m[12];
    char l[112];
    snprintf(l, sizeof l, "WCNSS: network %u, stations %u %u, keys %u %u, signs %u %u\n", k->bss, k->bss_sta, m[12],
             k->bss_dpu, m[14], k->sign, m[17]);
    gpu_ramlog(l);
#ifndef WIFI
    if (wl_way == 3)
        k->sign = 0;
#endif
    return 0;
}

/* A key message: answered, and keys it brings put in place. 1: they were, below 0: failed. */
static int wl_eapol(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m, struct wpa *w, const uint8_t *e,
                    uint32_t len)
{
    static uint8_t f[256], out[WPA_REPLY_MAX];
    char l[96];
    uint32_t n;
    int r = wpa_input(w, e, len, out, &n), rc = 0;
    snprintf(l, sizeof l, "WCNSS: key message, %u bytes: %d\n", len, r);
    gpu_ramlog(l);
    if (n && wl_send(f, wlan_data(f, &wl_link, wl_link.ap.bssid, 0x888e, out, n)))
        return -21;
    if (r == WPA_UNSUPPORTED)
        return -22;
    if (r != WPA_KEYS && r != WPA_GROUP)
        return 0;
    IOSleep(20);                                /* our last message leaves under the old key, or none */
    if (r == WPA_KEYS) {
        wl_link.encrypted = 1;
        rc = wl_config(b, c, m, 1);
        if (!rc)
            rc = wl_ask(b, c, m, wlan_sta_key_req(m, &wl_link, WPA_TK(w)), "pairwise key");
    }
    if (!rc)
        rc = wl_ask(b, c, m, wlan_bss_key_req(m, &wl_link, w->gtk_id, w->gtk), "group key");
    wc_log("keys in place, status", rc);
    return rc ? -24 : 1;
}

static int wl_keys(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m, struct wpa *w)
{
    char l[112];
    uint32_t at;
    uint16_t type;
    for (int k = 0; k < 60; k++) {
        const struct wl_got *g = wl_wait(8000);
        if (!g) {
            gpu_ramlog("WCNSS: the key exchange stopped\n");
            return WCN_ETIMEOUT;
        }
        if (g->f[0] == 0xc0 || g->f[0] == 0xa0) {
            snprintf(l, sizeof l, "WCNSS: turned away, reason %u (15 or 2: most likely the password)\n",
                     g->f[24] | g->f[25] << 8);
            gpu_ramlog(l);
            return -20;
        }
        if (wlan_payload(g->f, g->len, &type, &at) || type != 0x888e)
            continue;
        int rc = wl_eapol(b, c, m, w, g->f + at, g->len - at);
        if (rc)
            return rc < 0 ? rc : 0;
    }
    return -23;
}

#ifndef WIFI
static uint8_t wl_test_ip[4], wl_test_gw[4];
static int wl_dhcp(void)
{
    static const uint8_t all[6] = { 255, 255, 255, 255, 255, 255 };
    static uint8_t p[WLAN_DHCP_LEN], f[WLAN_DHCP_LEN + 40];
    char l[128];
    uint32_t xid, at;
    uint16_t type;
    uint8_t ip[4], gw[4];
    unsigned data = 0;
    read_random(&xid, 4);
    for (int k = 0; k < 6; k++) {
        if (wl_send(f, wlan_data(f, &wl_link, all, 0x0800, p, wlan_dhcp_discover(p, wl_link.self, xid, k & 1))))
            return -30;
        const struct wl_got *g;
        for (int i = 0; i < 100 && (g = wl_wait(1500)); i++) {
            if (wlan_payload(g->f, g->len, &type, &at))
                continue;
            data++;
            if (type == 0x0800 && !wlan_dhcp_offer(g->f + at, g->len - at, wl_link.self, xid, ip, gw)) {
                snprintf(l, sizeof l, "WCNSS: ONLINE: offered address %u.%u.%u.%u, router %u.%u.%u.%u (try %d, %s)\n", ip[0],
                         ip[1], ip[2], ip[3], gw[0], gw[1], gw[2], gw[3], k + 1, g->f[4] & 1u ? "to all" : "to us");
                gpu_ramlog(l);
                for (int j = 0; j < 4; j++) {
                    wl_test_ip[j] = ip[j];
                    wl_test_gw[j] = gw[j];
                }
                return 0;
            }
        }
    }
    snprintf(l, sizeof l, "WCNSS: no address offered; %u other data frames came in\n", data);
    gpu_ramlog(l);
    return -31;
}
#endif

/* The network the image names; the copy in memory is wiped. */
static uint32_t wl_want[WCN_NET_LEN / 4];
static int wl_read_net(void)
{
    volatile uint32_t *from = (volatile uint32_t *)ml_io_map(WCN_NET & ~4095u, 0x1000) + (WCN_NET & 4095u) / 4u;
    for (uint32_t i = 0; i < WCN_NET_LEN / 4; i++) {
        wl_want[i] = from[i];
        from[i] = 0;
    }
    return wl_want[0] == WCN_NET_MAGIC && wl_want[1] && wl_want[1] <= 32;
}

static struct wpa wl_wpa;

static int wl_self(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    int rc = wl_ask(b, c, m, wlan_add_self_req(m, wl_link.self), "own address");
    wc_log("own address, status", rc);
    if (!rc) {
        wl_link.self_sta = m[12];
        wl_link.self_dpu = m[13];
    }
    return rc;
}

/* Off the network: the processor forgets it. The link goes idle last: before
 * DELETE_BSS, as Linux has it, this firmware stops answering (run wif2). */
static void wl_leave(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    struct wlan_link *k = &wl_link;
    int rc[6] = { 0 };
    char l[96];
    if (k->encrypted) {
        rc[0] = wl_ask(b, c, m, wlan_rmv_key_req(m, k, 1, wl_wpa.gtk_id), "group key out");
        rc[1] = wl_ask(b, c, m, wlan_rmv_key_req(m, k, 0, 0), "pairwise key out");
    }
    if (k->joined)
        rc[2] = wl_ask(b, c, m, wlan_delete_req(m, WLAN_DELETE_STA, k->sta), "station out");
    if (k->bss != 0xff)
        rc[3] = wl_ask(b, c, m, wlan_delete_req(m, WLAN_DELETE_BSS, k->bss), "network out");
    rc[4] = wl_ask(b, c, m, wlan_link_req(m, k, WLAN_LINK_IDLE), "link state");
#ifndef WIFI
    if (wl_way >= 2) {
        rc[5] = wl_ask(b, c, m, wlan_del_self_req(m, k->self), "own address out");
        wl_self(b, c, m);
    }
#endif
    snprintf(l, sizeof l, "WCNSS: left: %d %d %d %d %d %d\n", rc[0], rc[1], rc[2], rc[3], rc[4], rc[5]);
    gpu_ramlog(l);
    k->bss = 0xff;
    k->bss_sta = k->bss_dpu = k->sign = k->joined = k->encrypted = 0;
    k->aid = 0;
    wl_q_out = wl_q_in;
}

static int wl_join(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    static uint8_t f[256];
    struct wlan_link *k = &wl_link;
    char l[128];
    const uint32_t *net = wl_want;
    uint32_t n;
    int rc, best = -1;
    const char *name = (const char *)&net[2];
    for (unsigned i = 0; i < wl_nets; i++) {
        const struct wlan_bss *x = &wl_net[i];
        uint32_t s = 0;
        while (s < net[1] && s < x->ssid_len && x->ssid[s] == name[s])
            s++;
        if (s == net[1] && s == x->ssid_len && (best < 0 || x->rssi > wl_net[best].rssi))
            best = (int)i;
    }
    if (best < 0) {
        gpu_ramlog("WCNSS: the network to join was not heard\n");
        return -10;
    }
    k->ap = wl_net[best];
    snprintf(l, sizeof l, "WCNSS: joining on channel %u, %d dBm; security %u, group cipher %u, capabilities %04x\n",
             k->ap.channel, k->ap.rssi, k->ap.security, k->ap.group_cipher, k->ap.caps);
    gpu_ramlog(l);
    if (k->ap.security != WLAN_WPA2 || k->ap.group_cipher != 4) {
        gpu_ramlog("WCNSS: only WPA2 with AES for now\n");
        return -11;
    }
    k->bss = 0xff;
    if ((rc = wl_ask(b, c, m, wlan_switch_req(m, k), "channel")) ||
        (rc = wl_ask(b, c, m, wlan_link_req(m, k, WLAN_LINK_PREASSOC), "link state")) ||
        (rc = wl_ask(b, c, m, wlan_join_req(m, k), "join")) || (rc = wl_config(b, c, m, 0))) {
        wc_log("the processor refused the join", rc);
        return rc;
    }
    const uint8_t *a = wl_exchange(f, wlan_auth(f, k), 0xb0, &n, "authentication");
    if (!a)
        return -12;
    wc_log("authentication, status", a[4] | a[5] << 8);
    if (a[4] | a[5])
        return -13;
    if (!(a = wl_exchange(f, wlan_assoc(f, k, wpa_rsn, WPA_RSN_LEN), 0x10, &n, "association")))
        return -14;
    wc_log("association, status", a[2] | a[3] << 8);
    if (a[2] | a[3])
        return -15;
    k->aid = (uint16_t)((a[4] | a[5] << 8) & 0x3fff);
    k->joined = 1;
    if ((rc = wl_ask(b, c, m, wlan_link_req(m, k, WLAN_LINK_POSTASSOC), "link state")) || (rc = wl_config(b, c, m, 1))) {
        wc_log("the processor refused the association", rc);
        return rc;
    }
    struct wpa *w = &wl_wpa;
    for (uint32_t i = 0; i < sizeof *w; i++)
        ((uint8_t *)w)[i] = 0;
    for (int i = 0; i < 32; i++)
        w->pmk[i] = ((const uint8_t *)&net[10])[i];
    for (int i = 0; i < 6; i++) {
        w->ap[i] = k->ap.bssid[i];
        w->self[i] = k->self[i];
    }
    read_random(w->snonce, 32);
    return wl_keys(b, c, m, w);
}

static int wl_scan(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    char l[144];
    int rc;
    wl_nets = wl_frames = wl_beacons = wl_dropped = 0;
    if ((rc = wl_ask(b, c, m, wlan_init_scan_req(m), "scan start"))) {
        wc_log("scan refused", rc);
        return rc;
    }
    for (uint8_t k = 1; k <= WL_CHANNELS; k++) {
        if ((rc = wl_ask(b, c, m, wlan_channel_req(m, WLAN_START_SCAN, k), "channel"))) {
            snprintf(l, sizeof l, "WCNSS: channel %u refused: %d\n", k, rc);
            gpu_ramlog(l);
            continue;
        }
        for (unsigned t = 0; t < WL_LISTEN_MS; t += 4) {
            IOSleep(4);
            wl_poll(k);
        }
        rc = wl_ask(b, c, m, wlan_channel_req(m, WLAN_END_SCAN, k), "channel end");
        wl_poll(k);
    }
    rc = wl_ask(b, c, m, wlan_finish_scan_req(m, 1), "scan end");
    wl_q_out = wl_q_in;
    snprintf(l, sizeof l, "WCNSS: SCAN: %u networks, %u beacons, %u dropped, status %d\n", wl_nets, wl_beacons, wl_dropped,
             rc);
    gpu_ramlog(l);
    return rc;
}

#include "wlanif.c"

static int wl_run(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    static const uint8_t self[6] = { 0x02, 0x53, 0x55, 0x52, 0x4e, 0x01 };
    int rc;
    wl_tx_lock = IOLockAlloc();
    if (!wl_tx_lock || wl_rings()) {
        gpu_ramlog("WCNSS: no memory for the rings\n");
        return -1;
    }
    for (int i = 0; i < 6; i++)
        wl_link.self[i] = self[i];
    wl_link.bss = 0xff;
    if ((rc = wl_self(b, c, m)))
        return rc;
    if (!wl_read_net()) {
        gpu_ramlog("WCNSS: no network to join in this image\n");
        return wl_scan(b, c, m);
    }
    return wl_stay(b, c, m);
}
