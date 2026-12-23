/* kext/msmaudio/a80211.c as a library for run.py. */
#include <string.h>
#include "a80211.h"
static struct a8_net nets[A8_NETS];
static struct a8 s = { .net = nets, .noise = -92 };
struct a8 *t_state(void) { return &s; }
int t_beacon(const uint8_t *f, uint32_t len, int rssi, uint32_t ms)
{
    struct wlan_bss b;
    if (wlan_beacon(f, len, &b))
        return -1;
    b.rssi = rssi;
    a8_heard(&s, &b, f + 36, len - 36, ms);
    return 0;
}
int t_get(uint32_t t, int32_t *v, uint8_t *o, uint32_t *n) { return a8_get(&s, t, v, o, n); }
int t_set(uint32_t t, int32_t v, const uint8_t *i, uint32_t n) { return a8_set(&s, t, v, i, n); }
int t_scan(uint8_t *o, const uint8_t **ie, uint32_t *n, uint32_t ms)
{
    const struct a8_net *x;
    int rc = a8_scan_next(&s, o, &x, ms);
    if (!rc) *ie = x->ie, *n = x->ie_len;
    return rc;
}
int t_current(uint8_t *o, const uint8_t **ie, uint32_t *n)
{
    const struct a8_net *x;
    int rc = a8_current(&s, o, &x);
    if (!rc) *ie = x->ie, *n = x->ie_len;
    return rc;
}
int t_wants(void) { return s.want_scan | s.want_join << 1 | s.want_leave << 2; }
void t_scanned(void) { s.want_scan = 0; }
int t_joined(int result)
{
    int k = a8_find(&s, &s.join);
    s.want_join = 0;
    s.result = k < 0 ? A8_FAILED : result;
    if (k >= 0 && result == A8_OK) { a8_online(&s, &nets[k].b); }
    return k;
}
void t_left(void) { s.up = 0; s.want_leave = 0; }
const uint8_t *t_pmk(void) { return s.join.pmk; }
int t_wpa2(void) { return s.join.wpa2; }
