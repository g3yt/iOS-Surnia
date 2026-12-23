/* Host tests for kext/msmaudio/wlancore.c. */
#include <stdio.h>
#include <string.h>

#include "wlancore.h"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static uint32_t be(uint32_t v) { return v << 24 | (v & 0xff00u) << 8 | (v >> 8 & 0xff00u) | v >> 24; }
static uint32_t rd(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static uint32_t beacon(uint8_t *f, const char *ssid, int privacy, const void *ie, uint32_t n)
{
    memset(f, 0, 512);
    f[0] = 0x80;
    memcpy(f + 16, "\x02\x11\x22\x33\x44\x55", 6);
    f[34] = privacy ? 0x11 : 1;
    uint32_t at = 36, l = (uint32_t)strlen(ssid);
    f[at] = 0; f[at + 1] = (uint8_t)l; memcpy(f + at + 2, ssid, l); at += 2 + l;
    f[at] = 3; f[at + 1] = 1; f[at + 2] = 11; at += 3;
    if (n)
        memcpy(f + at, ie, n);
    return at + n;
}

int main(void)
{
    uint8_t m[WLAN_MSG_MAX], f[512], nv[7000];
    struct wlan_bss b;
    /* messages: lengths and offsets as the compiler gives them for Linux's hal.h */
    CHECK(wlan_start_req(m) == 16 + 45 * 12 && rd(m) == 0 && rd(m + 4) == 556 && rd(m + 12) == 540);
    CHECK(rd(m + 16) == (4u << 16 | 1) && rd(m + 20) == 0 && rd(m + 24) == 1 && rd(m + 16 + 44 * 12 + 8) == 1000);
    CHECK(wlan_init_scan_req(m) == 0x30 && rd(m) == 4 && rd(m + 4) == 0x30 && rd(m + 8) == 2);
    CHECK(wlan_finish_scan_req(m, 6) == 0x35 && rd(m) == 10 && rd(m + 8) == 2 && m[12] == 6);
    CHECK(wlan_channel_req(m, WLAN_START_SCAN, 9) == 9 && rd(m) == 6 && rd(m + 4) == 9 && m[8] == 9);
    CHECK(wlan_add_self_req(m, (const uint8_t *)"abcdef") == 0x12 && rd(m) == 0x7d && !memcmp(m + 8, "abcdef\0\0\0\0", 10));
    for (int i = 0; i < 7000; i++) nv[i] = (uint8_t)(i * 7);
    CHECK(wlan_nv_req(m, nv, 7000, 0) == 16 + 3072 && m[8] == 0 && m[10] == 0 && !memcmp(m + 16, nv, 3072));
    CHECK(wlan_nv_req(m, nv, 7000, 2) == 16 + 856 && m[8] == 2 && m[10] == 1 && rd(m + 12) == 856 && !memcmp(m + 16, nv + 6144, 856));
    CHECK(wlan_nv_req(m, nv, 7000, 3) == 0 && wlan_nv_req(m, nv, 6144, 1) && m[10] == 1 && wlan_nv_req(m, nv, 6144, 2) == 0);
    /* rings */
    struct dxe_desc d[4];
    dxe_ring(d, 0x1000, 0x8000, 4, &dxe_rx_high);
    CHECK(d[0].next == 0x1020 && d[3].next == 0x1000 && d[3].dst == 0xb000 && d[1].src == 4 && (d[2].ctrl & DXE_VALID));
    /* receive descriptor: header at 76, 24 long, data at 100, 200 bytes, rssi byte 45, scan channel 11 */
    uint32_t w[WLAN_BD_WORDS] = { 0 };
    struct wlan_frame r;
    w[0] = be(1u << 12 | 11u << 13); w[3] = be(100u << 7 | 76u << 16 | 24u << 24); w[4] = be(200u << 16); w[7] = be(45u << 24);
    CHECK(!wlan_rx(w, &r) && r.off == 76 && r.len == 200 && r.rssi == -55 && r.channel == 11);
    w[4] = be(3900u << 16); CHECK(wlan_rx(w, &r));
    w[4] = be(10u << 16); CHECK(wlan_rx(w, &r));
    w[4] = be(200u << 16); w[3] = be(100u << 7 | 40u << 16 | 24u << 24); CHECK(wlan_rx(w, &r));
    memset(w, 0, sizeof w); CHECK(wlan_rx(w, &r)); memset(w, 0xff, sizeof w); CHECK(wlan_rx(w, &r));
    /* beacons */
    uint32_t n = beacon(f, "Net \x01", 0, 0, 0);
    CHECK(!wlan_beacon(f, n, &b) && !strcmp(b.ssid, "Net ?") && b.channel == 11 && b.security == WLAN_OPEN && b.bssid[5] == 0x55);
    n = beacon(f, "", 1, 0, 0); CHECK(!wlan_beacon(f, n, &b) && !b.ssid_len && b.security == WLAN_WEP);
    static const uint8_t wpa2[] = { 48, 20, 1, 0, 0, 0xf, 0xac, 4, 1, 0, 0, 0xf, 0xac, 4, 1, 0, 0, 0xf, 0xac, 2, 0, 0 };
    static const uint8_t wpa[] = { 221, 22, 0, 0x50, 0xf2, 1, 1, 0, 0, 0x50, 0xf2, 2, 1, 0, 0, 0x50, 0xf2, 2, 1, 0, 0, 0x50, 0xf2, 2 };
    uint8_t v[22];
    n = beacon(f, "a", 1, wpa2, sizeof wpa2); CHECK(!wlan_beacon(f, n, &b) && b.security == WLAN_WPA2);
    memcpy(v, wpa2, 22); v[19] = 8; n = beacon(f, "a", 1, v, 22); CHECK(!wlan_beacon(f, n, &b) && b.security == WLAN_WPA3);
    v[19] = 1; n = beacon(f, "a", 1, v, 22); CHECK(!wlan_beacon(f, n, &b) && b.security == WLAN_ENTERPRISE);
    v[8] = 0xff; v[9] = 0xff; n = beacon(f, "a", 1, v, 22); CHECK(!wlan_beacon(f, n, &b) && b.security == WLAN_WPA2);
    n = beacon(f, "a", 1, wpa, sizeof wpa); CHECK(!wlan_beacon(f, n, &b) && b.security == WLAN_WPA);
    f[0] = 0x40; CHECK(wlan_beacon(f, n, &b));
    /* a DHCP request out, and an offer made from it back in */
    struct wlan_link k;
    uint8_t p[600], q[700], ip[4], gw[4];
    uint32_t at, sum = 0;
    uint16_t et;
    memset(&k, 0, sizeof k);
    memcpy(k.self, "\x02SURN\x01", 6);
    CHECK(wlan_dhcp_discover(p, k.self, 0x12345678, 1) == 328 && p[2] * 256 + p[3] == 328 && p[24] * 256 + p[25] == 308);
    for (int i = 0; i < 20; i += 2) sum += p[i] * 256u + p[i + 1];
    CHECK((sum & 0xffff) + (sum >> 16) == 0xffff);
    CHECK(wlan_dhcp_offer(p, 328, k.self, 0x12345678, ip, gw));
    p[21] = 67; p[23] = 68; p[28] = 2; memcpy(p + 44, "\xc0\xa8\1\x32", 4);
    memcpy(p + 28 + 240, "\x35\1\2\3\4\xc0\xa8\1\1\xff", 10);
    CHECK(!wlan_dhcp_offer(p, 328, k.self, 0x12345678, ip, gw) && ip[3] == 50 && gw[3] == 1);
    CHECK(wlan_dhcp_offer(p, 328, k.self, 0x12345679, ip, gw));
    for (uint32_t l = 0; l < 328; l++) { memcpy(q + sizeof q - l, p, l); wlan_dhcp_offer(q + sizeof q - l, l, k.self, 0x12345678, ip, gw); }
    n = wlan_data(q, &k, k.self, 0x0800, p, 328);
    CHECK(n == 360 && q[0] == 8 && q[1] == 1 && wlan_payload(q, n, &et, &at));      /* ours: not from the network */
    q[1] = 2; CHECK(!wlan_payload(q, n, &et, &at) && et == 0x0800 && at == 32);
    /* junk of every length: no reading past the end (address sanitizer) */
    uint32_t x = 1;
    for (int k = 0; k < 200000; k++) {
        uint8_t g[160];
        uint32_t l = (x = x * 1103515245u + 12345u) >> 16 & 127;
        uint8_t *p = g + sizeof g - l;
        for (uint32_t i = 0; i < l; i++) p[i] = (uint8_t)((x = x * 1103515245u + 12345u) >> 16 & (i > 35 && i % 3 ? 0x37 : 0xff));
        if (l) p[0] = 0x80;
        wlan_beacon(p, l, &b);
    }
    checks++;
    printf("wlancore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
