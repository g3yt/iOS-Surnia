/*
 * The Wi-Fi side of the WCNSS test (docs/WIFI-PLAN.md): the MAC layer started
 * with its settings, receive rings, and a scan that only listens: each channel
 * for 120 ms, the networks heard to ramoops. #included by wcnss.c.
 *
 * The rings are polled; no interrupts yet. Nothing is sent, and the address is
 * a made-up one: the phone's own is not needed for listening.
 */
#include "wlancore.h"

#define DXE_PHYS     0x0a202000u
#define CCU_PHYS     0x0a204000u
#define CCU_INT_SEL  0x10dcu
#define RX_N         16u                 /* buffers a ring */
#define WL_CHANNELS  13u
#define WL_LISTEN_MS 120u

static volatile uint32_t *dxe;
static volatile uint8_t *rx_mem;         /* uncached: two rings, then their buffers */
static struct wlan_bss wl_net[40];
static unsigned wl_nets, wl_frames, wl_beacons, wl_dropped;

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
    uint32_t bytes = 4096u * (1u + 2u * RX_N), phys;
    void *mem = IOMallocContiguous(bytes, 4096, &phys);
    if (!mem)
        return -1;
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

static void wl_heard(const uint8_t *fr, const struct wlan_frame *f, uint8_t tuned)
{
    struct wlan_bss n;
    if (wlan_beacon(fr, f->len, &n))
        return;
    wl_beacons++;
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

static int wl_scan(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m)
{
    static const uint8_t self[6] = { 0x02, 0x53, 0x55, 0x52, 0x4e, 0x01 };
    static const char *const sec[] = { "open", "WEP", "WPA", "WPA2", "WPA3", "enterprise" };
    char l[144];
    int rc;
    if (wl_rings()) {
        gpu_ramlog("WCNSS: no memory for the rings\n");
        return -1;
    }
    wc_log("own address, status", wl_ask(b, c, m, wlan_add_self_req(m, self), "own address"));
    if ((rc = wl_ask(b, c, m, wlan_init_scan_req(m), "scan start"))) {
        wc_log("scan refused", rc);
        return rc;
    }
    for (uint8_t k = 1; k <= WL_CHANNELS; k++) {
        unsigned before = wl_frames;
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
        snprintf(l, sizeof l, "WCNSS: channel %u: %u frames (%d)\n", k, wl_frames - before, rc);
        gpu_ramlog(l);
    }
    wc_log("scan finished, status", wl_ask(b, c, m, wlan_finish_scan_req(m, 1), "scan end"));
    snprintf(l, sizeof l, "WCNSS: %u frames, %u beacons, %u dropped, interrupts %08x, status low %08x high %08x\n",
             wl_frames, wl_beacons, wl_dropped, dxe[DXE_INT_RAW / 4], dxe[(DXE_RX_LOW + 4) / 4],
             dxe[(DXE_RX_HIGH + 4) / 4]);
    gpu_ramlog(l);
    for (unsigned i = 0; i < wl_nets; i++) {
        const struct wlan_bss *n = &wl_net[i];
        snprintf(l, sizeof l, "WCNSS: network \"%s\" channel %u, %d dBm, %s\n", n->ssid, n->channel, n->rssi,
                 sec[n->security]);
        gpu_ramlog(l);
    }
    snprintf(l, sizeof l, "WCNSS: SCAN: %u networks\n", wl_nets);
    gpu_ramlog(l);
    return 0;
}
