/* Wi-Fi messages and frames: see wlancore.h. */
#include "wlancore.h"

static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }
static uint32_t g16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }

static uint32_t msg(uint8_t *out, uint32_t type, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
        out[i] = 0;
    p16(out, type);
    p32(out + 4, len);
    return len;
}

uint32_t wlan_start_req(uint8_t *out)
{
    static const struct { uint16_t id; uint32_t value; } cfg[] = {      /* wcn36xx_cfg_vals */
        { 1, 1 }, { 2, 1 }, { 3, 0 }, { 4, 785 }, { 5, 5 }, { 6, 1 }, { 7, 0 }, { 8, 3 }, { 9, 6000 }, { 10, 64 },
        { 11, 2347 }, { 12, 15 }, { 13, 15 }, { 14, 8000 }, { 15, 5 }, { 16, 10 }, { 17, 15 }, { 18, 0 }, { 19, 4 },
        { 20, 0 }, { 21, 0 }, { 22, 5 }, { 23, 1 }, { 24, 5 }, { 26, 5 }, { 27, 40 }, { 28, 200 }, { 29, 1 }, { 30, 1 },
        { 31, 20 }, { 32, 10 }, { 33, 30000 }, { 34, 0 }, { 40, 128 }, { 41, 2560 }, { 57, 0 }, { 64, 1 }, { 75, 1 },
        { 99, 0 }, { 87, 120000 }, { 91, 30000 }, { 98, 10 }, { 100, 0 }, { 210, 133 }, { 215, 1000 },
    };
    const uint32_t n = sizeof cfg / sizeof cfg[0];
    msg(out, WLAN_START, 16 + 12 * n);                  /* type 0: production */
    p32(out + 12, 12 * n);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *e = out + 16 + 12 * i;
        p16(e, cfg[i].id);
        p16(e + 2, 4);
        p32(e + 8, cfg[i].value);
    }
    return 16 + 12 * n;
}

uint32_t wlan_nv_req(uint8_t *out, const uint8_t *nv, uint32_t len, uint32_t seq)
{
    uint32_t at = seq * WLAN_NV_FRAG;
    if (at >= len)
        return 0;
    uint32_t n = len - at > WLAN_NV_FRAG ? WLAN_NV_FRAG : len - at;
    msg(out, WLAN_NV, 16 + n);
    p16(out + 8, seq);
    p16(out + 10, at + n == len);
    p32(out + 12, n);
    for (uint32_t i = 0; i < n; i++)
        out[16 + i] = nv[at + i];
    return 16 + n;
}

uint32_t wlan_add_self_req(uint8_t *out, const uint8_t mac[6])
{
    msg(out, WLAN_ADD_SELF, 18);
    for (int i = 0; i < 6; i++)
        out[8 + i] = mac[i];
    return 18;
}

#define MODE_SCAN 2u

uint32_t wlan_init_scan_req(uint8_t *out)
{
    msg(out, WLAN_INIT_SCAN, 48);
    p32(out + 8, MODE_SCAN);
    return 48;
}

uint32_t wlan_channel_req(uint8_t *out, uint32_t type, uint8_t channel)
{
    msg(out, type, 9);
    out[8] = channel;
    return 9;
}

uint32_t wlan_finish_scan_req(uint8_t *out, uint8_t channel)
{
    msg(out, WLAN_FINISH_SCAN, 53);
    p32(out + 8, MODE_SCAN);
    out[12] = channel;
    return 53;
}

const struct dxe_rx dxe_rx_low = { DXE_RX_LOW, 0xb, 0x0012ad2f, 0x847ead2f, 1u << 1 };
const struct dxe_rx dxe_rx_high = { DXE_RX_HIGH, 0x4, 0x0012d12f, 0x84fed12f, 1u << 3 };

void dxe_ring(volatile struct dxe_desc *d, uint32_t dphys, uint32_t bufs, uint32_t n, const struct dxe_rx *ch)
{
    for (uint32_t i = 0; i < n; i++) {
        d[i].len = 0;
        d[i].src = ch->queue;
        d[i].dst = bufs + 4096u * i;
        d[i].next = dphys + (uint32_t)sizeof *d * ((i + 1) % n);
        d[i].src_h = d[i].dst_h = d[i].next_h = 0;
        d[i].ctrl = ch->ctrl;
    }
}

static uint32_t swap(uint32_t v) { return v << 24 | (v & 0xff00u) << 8 | (v >> 8 & 0xff00u) | v >> 24; }

int wlan_rx(const uint32_t bd[WLAN_BD_WORDS], struct wlan_frame *f)
{
    uint32_t w0 = swap(bd[0]), w3 = swap(bd[3]), w4 = swap(bd[4]);
    uint32_t data = w3 >> 7 & 0x1ffu, off = w3 >> 16 & 0xffu, hlen = w3 >> 24, len = w4 >> 16;
    if (data <= off || len < hlen || off < 4u * WLAN_BD_WORDS || off + len > DXE_PKT_SIZE)
        return -1;
    f->off = off;
    f->len = len;
    f->rssi = (int)(swap(bd[7]) >> 24) - 100;
    f->channel = w0 >> 12 & 1u ? (uint8_t)((w0 >> 13 & 15u) + (w0 >> 11 & 1u) * 16u) : 0;
    return 0;
}

static uint8_t rsn(const uint8_t *e, uint32_t n, uint8_t plain)
{
    /* version 2, group cipher 4, count 2 + 4 each, count 2 + 4 each: key managements */
    uint32_t at = 6;
    if (at + 2 > n)
        return plain;
    at += 2 + 4 * g16(e + at);
    if (at + 2 > n)
        return plain;
    uint32_t k = g16(e + at);
    uint8_t r = plain;
    int psk = 0, sae = 0, eap = 0;
    for (at += 2; k && at + 4 <= n; k--, at += 4) {
        uint8_t t = e[at + 3];
        psk |= t == 2 || t == 4 || t == 6;
        sae |= t == 8 || t == 9;
        eap |= t == 1 || t == 3 || t == 5;
    }
    if (!psk && sae)
        r = WLAN_WPA3;
    else if (!psk && eap)
        r = WLAN_ENTERPRISE;
    return r;
}

int wlan_beacon(const uint8_t *fr, uint32_t len, struct wlan_bss *b)
{
    if (len < 36 || (fr[0] != 0x80 && fr[0] != 0x50))
        return -1;
    for (int i = 0; i < 6; i++)
        b->bssid[i] = fr[16 + i];
    b->channel = b->ssid_len = 0;
    b->ssid[0] = 0;
    b->interval = (uint16_t)g16(fr + 32);
    b->caps = (uint16_t)g16(fr + 34);
    b->dtim = 1;
    b->group_cipher = 0;
    b->security = g16(fr + 34) & 0x10u ? WLAN_WEP : WLAN_OPEN;
    int wpa = -1, wpa2 = -1;
    for (uint32_t at = 36; at + 2 <= len && at + 2 + fr[at + 1] <= len; at += 2u + fr[at + 1]) {
        const uint8_t *e = fr + at + 2;
        uint32_t n = fr[at + 1];
        if (fr[at] == 0 && n <= 32) {
            for (uint32_t i = 0; i < n; i++)
                b->ssid[i] = e[i] >= 32 && e[i] < 127 ? (char)e[i] : '?';
            b->ssid[n] = 0;
            b->ssid_len = (uint8_t)n;
        } else if (fr[at] == 3 && n == 1) {
            b->channel = e[0];
        } else if (fr[at] == 5 && n >= 2) {
            b->dtim = e[1];
        } else if (fr[at] == 48) {
            if (n >= 6)
                b->group_cipher = e[5];
            wpa2 = rsn(e, n, WLAN_WPA2);
        } else if (fr[at] == 221 && n >= 4 && e[0] == 0 && e[1] == 0x50 && e[2] == 0xf2 && e[3] == 1) {
            wpa = rsn(e + 4, n - 4, WLAN_WPA);
        }
    }
    if (wpa2 >= 0 || wpa >= 0)
        b->security = (uint8_t)(wpa2 >= 0 ? wpa2 : wpa);
    return 0;
}

/* ---- joining: the messages, field by field as in Linux's hal.h (packed) ---- */

struct put { uint8_t *p; };
static void b1(struct put *w, uint32_t v) { *w->p++ = (uint8_t)v; }
static void b2(struct put *w, uint32_t v) { p16(w->p, v); w->p += 2; }
static void b4(struct put *w, uint32_t v) { p32(w->p, v); w->p += 4; }
static void bn(struct put *w, const uint8_t *d, uint32_t n) { while (n--) *w->p++ = *d++; }

#define TX_POWER 0xbfu

uint32_t wlan_delete_req(uint8_t *out, uint16_t what, uint8_t index)
{
    msg(out, what, 9);
    out[8] = index;
    return 9;
}

uint32_t wlan_switch_req(uint8_t *out, const struct wlan_link *l)
{
    struct put w = { out + 8 };
    msg(out, WLAN_CH_SWITCH, 28);
    b1(&w, l->ap.channel);
    b1(&w, 0);
    b4(&w, 0);
    b1(&w, TX_POWER);
    b1(&w, TX_POWER);
    bn(&w, l->self, 6);
    return 28;
}

uint32_t wlan_link_req(uint8_t *out, const struct wlan_link *l, uint32_t state)
{
    struct put w = { out + 8 };
    msg(out, WLAN_SET_LINK, 24);
    bn(&w, l->ap.bssid, 6);
    b4(&w, state);
    bn(&w, l->self, 6);
    return 24;
}

uint32_t wlan_join_req(uint8_t *out, const struct wlan_link *l)
{
    struct put w = { out + 8 };
    msg(out, WLAN_JOIN, 31);
    bn(&w, l->ap.bssid, 6);
    b1(&w, l->ap.channel);
    bn(&w, l->self, 6);
    b1(&w, 0);
    b4(&w, 0);
    b4(&w, WLAN_LINK_PREASSOC);
    b1(&w, TX_POWER);
    return 31;
}

uint32_t wlan_del_self_req(uint8_t *out, const uint8_t self[6])
{
    struct put w = { out + 8 };
    msg(out, WLAN_DEL_SELF, 14);
    bn(&w, self, 6);
    return 14;
}

uint32_t wlan_rmv_key_req(uint8_t *out, const struct wlan_link *l, int group, uint8_t id)
{
    struct put w = { out + 8 };
    uint32_t len = group ? 18 : 16;
    msg(out, group ? WLAN_RMV_BSSKEY : WLAN_RMV_STAKEY, len);
    if (group)
        b1(&w, l->bss);
    else
        b2(&w, l->bss_sta);
    b4(&w, 4);
    b1(&w, id);
    return len;
}

#define STA_LEN 106u            /* config_sta_params_v1 without its 802.11ac end */

/* Before the association Linux describes the network with defaults (802.11n
 * and all); after it, as what it is. */
static void sta(struct put *w, const struct wlan_link *l)
{
    static const uint16_t rates[12] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 0x30, 0x48, 0x60, 0x6c };
    uint32_t dflt = !l->joined;
    static const uint8_t none[6];
    bn(w, dflt ? none : l->ap.bssid, 6);
    b2(w, l->aid);
    b1(w, 0);                   /* the network's own entry */
    b1(w, 1);                   /* short preamble */
    bn(w, l->self, 6);
    b2(w, 10);                  /* listen interval */
    b1(w, 0);                   /* no QoS */
    b1(w, dflt);                /* 802.11n */
    b1(w, dflt);
    b1(w, 0);
    b1(w, dflt);
    b1(w, dflt ? 3 : 0);
    b1(w, dflt ? 5 : 0);
    b1(w, 0);
    b1(w, dflt);
    b1(w, dflt);
    b1(w, 0);
    b4(w, l->encrypted ? 4 : 0);    /* CCMP */
    b1(w, 0);
    b1(w, 0);
    b1(w, 0);
    b1(w, dflt);
    b4(w, 0);
    b1(w, 0);
    b1(w, 0);
    b1(w, dflt);
    b1(w, l->self_sta);
    b1(w, l->bss);
    b1(w, 0);
    b1(w, 0);
    b4(w, dflt ? 7 : 6);        /* STA_11ac, as Linux's defaults say; STA_11n */
    for (int i = 0; i < 12; i++)
        b2(w, rates[i]);
    w->p += 3 * 2 + 2 + 4;
    b1(w, dflt ? 0xff : 0);
    w->p += 15 + 2;
}

uint32_t wlan_config_sta_req(uint8_t *out, const struct wlan_link *l)
{
    struct put w = { out + 8 };
    msg(out, WLAN_CONFIG_STA, 8 + STA_LEN);
    sta(&w, l);
    return 8 + STA_LEN;
}

#define BSS_STA_AT 0x164u       /* the station's part in config_bss_params_v1 */

uint32_t wlan_config_bss_req(uint8_t *out, const struct wlan_link *l)
{
    struct put w = { out + 8 };
    msg(out, WLAN_CONFIG_BSS, 8 + BSS_STA_AT + STA_LEN);
    bn(&w, l->ap.bssid, 6);
    bn(&w, l->self, 6);
    b4(&w, 0);                          /* infrastructure */
    b1(&w, 1);                          /* as a station */
    b4(&w, l->joined ? 2 : 1);          /* 802.11g, b before */
    b1(&w, l->ap.caps >> 10 & 1);       /* short slots */
    w.p += 7;
    b2(&w, l->ap.interval);
    b1(&w, l->ap.dtim);
    b1(&w, 0);
    b1(&w, l->ap.channel);
    b1(&w, 0);
    b1(&w, 0);
    b1(&w, l->ap.ssid_len);
    bn(&w, (const uint8_t *)l->ap.ssid, l->ap.ssid_len);
    w.p += 32 - l->ap.ssid_len;
    b1(&w, l->joined);                  /* update */
    out[8 + 0x163] = 20;                /* dBm at most */
    w.p = out + 8 + BSS_STA_AT;
    sta(&w, l);
    return 8 + BSS_STA_AT + STA_LEN;
}

static void key1(struct put *w, uint8_t id, uint32_t unicast, uint32_t direction, const uint8_t key[16])
{
    b1(w, id);
    b1(w, unicast);
    b4(w, direction);
    w->p += 16 + 1;
    b2(w, 16);
    bn(w, key, 16);
}

uint32_t wlan_sta_key_req(uint8_t *out, const struct wlan_link *l, const uint8_t key[16])
{
    struct put w = { out + 8 };
    msg(out, WLAN_SET_STAKEY, 248);
    b2(&w, l->bss_sta);
    b4(&w, 4);
    b4(&w, 0);
    b1(&w, 0);
    key1(&w, 0, 1, 2, key);             /* both ways */
    out[247] = 1;
    return 248;
}

uint32_t wlan_bss_key_req(uint8_t *out, const struct wlan_link *l, uint8_t id, const uint8_t key[16])
{
    struct put w = { out + 8 };
    msg(out, WLAN_SET_BSSKEY, 243);
    b1(&w, l->bss);
    b4(&w, 4);
    b1(&w, 1);
    key1(&w, id, 0, 1, key);            /* receive */
    return 243;
}

/* ---- frames ---- */

static struct put frame(uint8_t *f, uint32_t fc, const struct wlan_link *l, const uint8_t to[6])
{
    struct put w = { f };
    b2(&w, fc);
    b2(&w, 0);
    bn(&w, l->ap.bssid, 6);
    bn(&w, l->self, 6);
    bn(&w, to, 6);
    b2(&w, 0);                          /* the engine numbers them */
    return w;
}

uint32_t wlan_auth(uint8_t *f, const struct wlan_link *l)
{
    struct put w = frame(f, 0x00b0, l, l->ap.bssid);
    b2(&w, 0);                          /* open system */
    b2(&w, 1);
    b2(&w, 0);
    return 30;
}

uint32_t wlan_assoc(uint8_t *f, const struct wlan_link *l, const uint8_t *rsn_ie, uint32_t rsn_len)
{
    static const uint8_t rates[] = { 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 50, 4, 0x30, 0x48, 0x60, 0x6c };
    struct put w = frame(f, 0x0000, l, l->ap.bssid);
    b2(&w, 0x0021u | (l->ap.caps & 0x0410u));   /* ESS, short preamble; privacy and short slots as the network */
    b2(&w, 10);
    b1(&w, 0);
    b1(&w, l->ap.ssid_len);
    bn(&w, (const uint8_t *)l->ap.ssid, l->ap.ssid_len);
    bn(&w, rates, sizeof rates);
    bn(&w, rsn_ie, rsn_len);
    return (uint32_t)(w.p - f);
}

uint32_t wlan_deauth(uint8_t *f, const struct wlan_link *l)
{
    struct put w = frame(f, 0x00c0, l, l->ap.bssid);
    b2(&w, 3);                          /* leaving */
    return 26;
}

uint32_t wlan_data(uint8_t *f, const struct wlan_link *l, const uint8_t to[6], uint16_t ethertype, const uint8_t *d,
                   uint32_t n)
{
    static const uint8_t snap[6] = { 0xaa, 0xaa, 3, 0, 0, 0 };
    struct put w = frame(f, l->encrypted ? 0x4108u : 0x0108u, l, to);
    bn(&w, snap, 6);
    b1(&w, ethertype >> 8);
    b1(&w, ethertype);
    bn(&w, d, n);
    return 32 + n;
}

int wlan_payload(const uint8_t *f, uint32_t len, uint16_t *ethertype, uint32_t *at)
{
    if (len < 32 || (f[0] & 0x4fu) != 0x08u || (f[1] & 3u) != 2u)   /* data with a body, from the network */
        return -1;
    uint32_t h = f[0] & 0x80u ? 26 : 24;
    if (len < h + 8 || f[h] != 0xaa || f[h + 1] != 0xaa || f[h + 2] != 3)
        return -1;
    *ethertype = (uint16_t)(f[h + 6] << 8 | f[h + 7]);
    *at = h + 8;
    return 0;
}

const struct dxe_tx dxe_tx_data = { 0x400, 0x00328a44, 0x00308a45, 0x00328a4d, 0x843e8b4d };
const struct dxe_tx dxe_tx_mgmt = { 0x500, 0x0032ce44, 0x0030ce45, 0x0032ce4d, 0x853ecf4d };

void wlan_txbd(uint32_t bd[WLAN_TXBD_WORDS], const struct wlan_link *l, const uint8_t *f, uint32_t len)
{
    uint32_t data = (f[0] & 0x0cu) == 0x08u, clear = !data || !l->encrypted;
    for (uint32_t i = 0; i < WLAN_TXBD_WORDS; i++)
        bd[i] = 0;
    bd[0] = 25u << 24 | (data ? (l->sign & 7u) << 21 : 0) | clear << 3;
    bd[3] = 24u << 24 | 40u << 16 | 64u << 7;
    bd[4] = len << 16 | 1u << 12 | (data ? 0 : 7u << 8);
    bd[5] = data ? (uint32_t)l->bss_dpu << 24 | (uint32_t)l->bss_sta << 16
                 : (uint32_t)l->self_dpu << 24 | (uint32_t)l->self_sta << 16 | 2u << 12 | 9u << 7;
    for (uint32_t i = 0; i < WLAN_TXBD_WORDS; i++)
        bd[i] = swap(bd[i]);
    bd[6] = 0xbdbdbdbdu;
}

/* ---- DHCP, just enough to see that data flows both ways ---- */

uint32_t wlan_dhcp_discover(uint8_t *p, const uint8_t self[6], uint32_t xid, int bcast)
{
    static const uint8_t opt[] = { 0x63, 0x82, 0x53, 0x63, 53, 1, 1, 55, 3, 1, 3, 6, 255 };
    for (uint32_t i = 0; i < WLAN_DHCP_LEN; i++)
        p[i] = 0;
    p[0] = 0x45;
    p[2] = (uint8_t)(WLAN_DHCP_LEN >> 8);
    p[3] = (uint8_t)WLAN_DHCP_LEN;
    p[8] = 64;
    p[9] = 17;
    p[16] = p[17] = p[18] = p[19] = 255;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 20; i += 2)
        sum += (uint32_t)p[i] << 8 | p[i + 1];
    sum = (sum & 0xffffu) + (sum >> 16);
    sum = ~(sum + (sum >> 16));
    p[10] = (uint8_t)(sum >> 8);
    p[11] = (uint8_t)sum;
    p[21] = 68;
    p[23] = 67;
    p[24] = (uint8_t)((WLAN_DHCP_LEN - 20u) >> 8);
    p[25] = (uint8_t)(WLAN_DHCP_LEN - 20u);
    uint8_t *b = p + 28;
    b[0] = b[1] = 1;
    b[2] = 6;
    p32(b + 4, xid);
    b[10] = bcast ? 0x80 : 0;
    for (int i = 0; i < 6; i++)
        b[28 + i] = self[i];
    for (uint32_t i = 0; i < sizeof opt; i++)
        b[236 + i] = opt[i];
    return WLAN_DHCP_LEN;
}

int wlan_dhcp_offer(const uint8_t *p, uint32_t len, const uint8_t self[6], uint32_t xid, uint8_t ip[4], uint8_t router[4])
{
    if (len < 28 + 240 || (p[0] & 0xf0u) != 0x40u || p[9] != 17)
        return -1;
    uint32_t h = (p[0] & 15u) * 4u, offer = 0;
    if (h < 20 || len < h + 8 + 240 || p[h] || p[h + 1] != 67 || p[h + 2] || p[h + 3] != 68)
        return -1;
    const uint8_t *b = p + h + 8;
    uint32_t n = len - h - 8;
    if (b[0] != 2 || (g16(b + 4) | g16(b + 6) << 16) != xid)
        return -1;
    for (int i = 0; i < 6; i++)
        if (b[28 + i] != self[i])
            return -1;
    for (int i = 0; i < 4; i++) {
        ip[i] = b[16 + i];
        router[i] = 0;
    }
    for (uint32_t at = 240; at + 1 < n && b[at] != 255;) {
        if (!b[at]) {
            at++;
            continue;
        }
        uint32_t k = b[at + 1];
        if (at + 2 + k > n)
            break;
        if (b[at] == 53 && k == 1)
            offer = b[at + 2] == 2;
        if (b[at] == 3 && k >= 4)
            for (int i = 0; i < 4; i++)
                router[i] = b[at + 2 + i];
        at += 2 + k;
    }
    return offer ? 0 : -1;
}
