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
        } else if (fr[at] == 48) {
            wpa2 = rsn(e, n, WLAN_WPA2);
        } else if (fr[at] == 221 && n >= 4 && e[0] == 0 && e[1] == 0x50 && e[2] == 0xf2 && e[3] == 1) {
            wpa = rsn(e + 4, n - 4, WLAN_WPA);
        }
    }
    if (wpa2 >= 0 || wpa >= 0)
        b->security = (uint8_t)(wpa2 >= 0 ? wpa2 : wpa);
    return 0;
}
