/* kext/msmaudio/a80211.c: what tests/wifid does not reach (that one runs
 * Apple's code against it): full lists, odd lengths, junk from the air. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a80211.h"
static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("line %d: %s\n", __LINE__, #c); } } while (0)

int main(void)
{
    struct a8 s = { .noise = -92 };
    const struct a8_net *n;
    struct wlan_bss b = { .bssid = { 2, 0, 0, 0, 0, 0 }, .channel = 6, .rssi = -50, .ssid_len = 4, .ssid = "test" };
    uint8_t ie[600] = { 0, 4, 't', 'e', 's', 't' }, out[A8_ANSWER_MAX], as[A8_ASSOC_LEN] = { 1 };
    uint32_t len;
    int32_t v = 0;
    s.net = malloc(A8_NETS * sizeof *s.net);
    CHECK(a8_scan_next(&s, out, &n, 0) == 5);
    for (int i = 0; i < 60; i++) {
        b.bssid[5] = (uint8_t)i;
        b.rssi = -50 - i % 7;
        a8_heard(&s, &b, ie, 6, 1000u + (uint32_t)i);
    }
    CHECK(s.nets == A8_NETS);
    s.want_scan = 1; CHECK(a8_scan_next(&s, out, &n, 0) == 16); s.want_scan = 0;
    int k = 0;
    while (!a8_scan_next(&s, out, &n, 2000)) { CHECK(out[92] == 4 && !memcmp(out + 93, "test", 4) && out[30] == 0); k++; }
    CHECK(k == A8_NETS && s.next == 0);
    struct a8_join j = { .ssid_len = 4, .ssid = "test" };
    CHECK(s.net[a8_find(&s, &j)].b.rssi == -50);
    j.bssid[0] = 2; j.bssid[5] = 3; CHECK(a8_find(&s, &j) == 3);
    j.bssid[5] = 59; CHECK(a8_find(&s, &j) == -1);
    a8_forget(&s, 1030); CHECK(s.nets == 10 && s.net[0].b.bssid[5] == 30);
    a8_forget(&s, 5000); CHECK(!s.nets);
    /* elements cut short, or more than there is room for: whole ones only */
    memset(ie + 6, 0, sizeof ie - 6);
    ie[6] = 221; ie[7] = 250; ie[258] = 221; ie[259] = 250; ie[510] = 1; ie[511] = 4;
    a8_heard(&s, &b, ie, 520, 0); CHECK(s.net[0].ie_len == 510);
    a8_heard(&s, &b, ie, 400, 0); CHECK(s.net[0].ie_len == 258);
    /* answers: room too small, no network, unknown */
    len = 4; CHECK(a8_get(&s, A8_CAPS, &v, out, &len) == 22);
    len = 32; CHECK(a8_get(&s, A8_SSID, &v, out, &len) == 6);
    CHECK(a8_get(&s, 9999, &v, out, &len) == 102 && a8_set(&s, 9999, 0, as, 4) == 102);
    len = 15; CHECK(a8_get(&s, A8_RSSI_BOUNDS, &v, out, &len) == 22);
    len = 16; CHECK(!a8_get(&s, A8_RSSI_BOUNDS, &v, out, &len) && len == 16 && out[0] == 1);
    CHECK((int8_t)out[4] == A8_WEAKEST && (int8_t)out[8] == A8_STRONGEST && (int8_t)out[12] == A8_THRESHOLD && out[15] == 0xff);
    const struct a8_net *cur;
    CHECK(a8_current(&s, out, &cur) == 6);
    a8_online(&s, &b); CHECK(s.up && !a8_current(&s, out, &cur) && cur == &s.on);
    s.nets = 0; s.join.ssid_len = 4; s.join.ssid[0] = 'h';                  /* gone from the list */
    a8_online(&s, &b); CHECK(!a8_current(&s, out, &cur) && cur->ie_len == 6 && out[92] == 4 && out[93] == 'h');
    len = 32; CHECK(!a8_get(&s, A8_SSID, &v, out, &len) && len == 4);
    len = 3; CHECK(a8_get(&s, A8_SSID, &v, out, &len) == 22);
    s.reason = 15; s.up = 0; a8_link_data(&s, out); CHECK(out[0] == 1 && out[8] == 1 && out[12] == 15);
    /* joins that cannot be; the switch */
    CHECK(a8_set(&s, A8_ASSOCIATE, 0, as, 50) == 22 && a8_set(&s, A8_ASSOCIATE, 0, as, A8_ASSOC_LEN) == 22);
    as[12] = 33; CHECK(a8_set(&s, A8_ASSOCIATE, 0, as, A8_ASSOC_LEN) == 22);
    as[12] = 4; as[8] = 2; CHECK(!a8_set(&s, A8_ASSOCIATE, 0, as, A8_ASSOC_LEN) && s.result && s.want_join);
    as[8] = 8; CHECK(!a8_set(&s, A8_ASSOCIATE, 0, as, A8_ASSOC_LEN) && s.result == A8_BAD_KEY);
    as[60] = 32; as[64] = 6; CHECK(!a8_set(&s, A8_ASSOCIATE, 0, as, A8_ASSOC_LEN) && s.result == A8_PENDING);
    uint8_t off[24] = { 1, 0, 0, 0, 1 };
    CHECK(!a8_set(&s, A8_POWER, 0, off, 24) && s.off && !s.want_join && s.want_leave);
    CHECK(a8_set(&s, A8_SCAN_REQ, 0, 0, 0) == 6 && a8_set(&s, A8_ASSOCIATE, 0, as, A8_ASSOC_LEN) == 6);
    off[8] = 1; CHECK(!a8_set(&s, A8_POWER, 0, off, 24) && !s.off && !a8_set(&s, A8_SCAN_REQ, 0, 0, 0));
    s.want_scan = 0;
    /* junk elements of every length (address sanitizer) */
    uint32_t x = 1;
    for (int i = 0; i < 200000; i++) {
        len = (x = x * 1103515245u + 12345u) >> 16 & 127;
        uint8_t *g = malloc(len ? len : 1);
        for (uint32_t q = 0; q < len; q++) g[q] = (uint8_t)((x = x * 1103515245u + 12345u) >> 16 & (q & 1 ? 63 : 51));
        a8_heard(&s, &b, g, len, 0);
        while (!a8_scan_next(&s, out, &n, 0)) if (out[92] > 32 || out[30] > 15) failures++;
        free(g);
    }
    checks++;
    free(s.net);
    printf("a80211: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
