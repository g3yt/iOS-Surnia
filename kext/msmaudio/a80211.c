/* Apple80211 requests; see a80211.h. */
#include "a80211.h"

static void put(uint8_t *o, uint32_t v) { for (int i = 0; i < 4; i++) o[i] = (uint8_t)(v >> 8 * i); }
static uint32_t get(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void copy(uint8_t *o, const uint8_t *p, uint32_t n) { while (n--) *o++ = *p++; }
static int same(const uint8_t *a, const uint8_t *b, uint32_t n) { while (n && *a == *b) a++, b++, n--; return !n; }

/* 20 MHz, 2.4 GHz; channels 12 and 13 are only listened to, as everywhere here. */
static void channel(uint8_t *o, uint8_t ch)
{
    put(o, 1);
    put(o + 4, ch);
    put(o + 8, 0x2u | 0x8u | (ch < 12 ? 0x80u : 0));
}

static const uint8_t *element(const struct a8_net *n, uint8_t id, uint8_t *len)
{
    for (uint32_t i = 0; i + 2u <= n->ie_len; i += 2u + n->ie[i + 1])
        if (n->ie[i] == id) {
            *len = n->ie[i + 1];
            return &n->ie[i + 2];
        }
    *len = 0;
    return n->ie;
}

void a8_heard(struct a8 *s, const struct wlan_bss *b, const uint8_t *ie, uint32_t len, uint32_t now_ms)
{
    struct a8_net *n = 0;
    uint32_t end = 0;
    for (unsigned i = 0; i < s->nets && !n; i++)
        if (same(s->net[i].b.bssid, b->bssid, 6))
            n = &s->net[i];
    if (!n) {
        if (s->nets == A8_NETS)
            return;
        n = &s->net[s->nets++];
    }
    n->b = *b;
    n->ms = now_ms;
    while (end + 2u <= len && end + 2u + ie[end + 1] <= len && end + 2u + ie[end + 1] <= A8_IE_MAX)
        end += 2u + ie[end + 1];
    copy(n->ie, ie, end);
    n->ie_len = (uint16_t)end;
}

void a8_forget(struct a8 *s, uint32_t before_ms)
{
    unsigned k = 0;
    for (unsigned i = 0; i < s->nets; i++)
        if ((int32_t)(s->net[i].ms - before_ms) >= 0) {
            if (k != i)
                s->net[k] = s->net[i];
            k++;
        }
    s->nets = k;
    s->next = 0;
}

int a8_find(const struct a8 *s, const struct a8_join *j)
{
    static const uint8_t any[6];
    int best = -1;
    for (unsigned i = 0; i < s->nets; i++) {
        uint8_t n;
        const uint8_t *name = element(&s->net[i], 0, &n);
        if (n == j->ssid_len && same(name, j->ssid, n) && (same(j->bssid, any, 6) || same(j->bssid, s->net[i].b.bssid, 6)) &&
            (best < 0 || s->net[i].b.rssi > s->net[best].b.rssi))
            best = (int)i;
    }
    return best;
}

static void record(const struct a8 *s, const struct a8_net *n, uint8_t out[A8_SCAN_LEN], int rssi, uint32_t age_ms)
{
    uint8_t len, rates = 0;
    const uint8_t *e;
    for (uint32_t i = 0; i < 134u; i++)
        out[i] = 0;
    put(out, 1);
    channel(out + 4, n->b.channel);
    out[16] = (uint8_t)s->noise;
    out[17] = (uint8_t)(s->noise >> 8);
    out[18] = (uint8_t)rssi;
    out[19] = (uint8_t)(rssi >> 8);
    out[20] = (uint8_t)n->b.interval;
    out[21] = (uint8_t)(n->b.interval >> 8);
    out[22] = (uint8_t)n->b.caps;
    out[23] = (uint8_t)(n->b.caps >> 8);
    copy(out + 24, n->b.bssid, 6);
    for (int k = 0; k < 2; k++) {               /* the rates in Mbit/s */
        e = element(n, k ? 50 : 1, &len);
        for (uint8_t i = 0; i < len && rates < 15; i++)
            put(out + 32 + 4 * rates++, (e[i] & 0x7fu) / 2u);
    }
    out[30] = rates;
    e = element(n, 0, &len);
    if (len <= 32) {
        out[92] = len;
        copy(out + 93, e, len);
    }
    put(out + 128, age_ms);
}

int a8_scan_next(struct a8 *s, uint8_t out[A8_SCAN_LEN], const struct a8_net **np, uint32_t now_ms)
{
    if (s->want_scan)
        return 16;                              /* EBUSY: still listening */
    if (s->next >= s->nets) {
        s->next = 0;
        return 5;                               /* EIO: that was all */
    }
    const struct a8_net *n = &s->net[s->next++];
    record(s, n, out, n->b.rssi, now_ms - n->ms);
    *np = n;
    return 0;
}

int a8_current(const struct a8 *s, uint8_t out[A8_SCAN_LEN], const struct a8_net **np)
{
    if (!s->up)
        return 6;                               /* ENXIO: on no network */
    record(s, &s->on, out, s->ap.rssi, 0);
    *np = &s->on;
    return 0;
}

void a8_online(struct a8 *s, const struct wlan_bss *ap)
{
    s->ap = *ap;
    s->on.b = *ap;
    s->on.ie[0] = 0;                            /* not in the list any more: its name at least */
    s->on.ie[1] = s->join.ssid_len;
    copy(s->on.ie + 2, s->join.ssid, s->join.ssid_len);
    s->on.ie_len = 2u + s->join.ssid_len;
    for (unsigned i = 0; i < s->nets; i++)
        if (same(s->net[i].b.bssid, ap->bssid, 6))
            s->on = s->net[i];
    s->up = 1;
}

static int answer(uint8_t *out, uint32_t *len, uint32_t n)
{
    if (*len < n)
        return 22;                              /* EINVAL */
    *len = n;
    for (uint32_t i = 0; i < n; i++)
        out[i] = 0;
    return 0;
}

int a8_get(struct a8 *s, uint32_t type, int32_t *val, uint8_t *out, uint32_t *len)
{
    int rc = 0;
    switch (type) {
    case A8_CAPS:                               /* bits: AES-CCM 3, WPA2 14 */
        if (!(rc = answer(out, len, 5))) {
            out[0] = 0x08;
            out[1] = 0x40;
        }
        return rc;
    case A8_POWER:
        if (!(rc = answer(out, len, 24))) {
            put(out, 1);
            put(out + 4, 1);
            put(out + 8, !s->off);
        }
        return rc;
    case A8_CHANNELS:
        if (!(rc = answer(out, len, A8_ANSWER_MAX))) {
            put(out, 1);
            put(out + 4, 13);
            for (uint8_t i = 0; i < 13; i++)
                channel(out + 8 + 12 * i, (uint8_t)(i + 1));
        }
        return rc;
    case A8_STATE:                              /* associated, scanning, idle */
        *val = s->up ? 4 : s->want_scan ? 1 : 0;
        return 0;
    case A8_ASSOC_RESULT:
        *val = s->result;
        return 0;
    case A8_DEAUTH:
        if (!(rc = answer(out, len, 16))) {
            put(out, 1);
            put(out + 4, s->reason);
            copy(out + 8, s->ap.bssid, 6);
        }
        return rc;
    case A8_RSSI_BOUNDS:
        if ((rc = answer(out, len, 16)))
            return rc;
        put(out, 1);
        put(out + 4, (uint32_t)A8_WEAKEST);
        put(out + 8, (uint32_t)A8_STRONGEST);
        put(out + 12, (uint32_t)A8_THRESHOLD);
        return 0;
    case A8_NOISE:
    case A8_RSSI:
        if (type == A8_RSSI && !s->up)
            return 6;
        if (!(rc = answer(out, len, 52))) {
            uint32_t v = (uint32_t)(type == A8_RSSI ? s->ap.rssi : s->noise);
            put(out, 1);
            put(out + 4, 1);
            put(out + 12, v);
            put(out + 28, v);
        }
        return rc;
    }
    if (type != A8_SSID && type != A8_BSSID && type != A8_CHANNEL && type != A8_RATE && type != A8_AUTH_TYPE)
        return 102;                             /* EOPNOTSUPP */
    if (!s->up)
        return 6;                               /* ENXIO: on no network */
    switch (type) {
    case A8_SSID:
        if (!(rc = answer(out, len, s->ap.ssid_len)))
            copy(out, (const uint8_t *)s->ap.ssid, s->ap.ssid_len);
        break;
    case A8_BSSID:
        if (!(rc = answer(out, len, 6)))
            copy(out, s->ap.bssid, 6);
        break;
    case A8_CHANNEL:
        if (!(rc = answer(out, len, 16))) {
            put(out, 1);
            channel(out + 4, s->ap.channel);
        }
        break;
    case A8_RATE:
        *val = 54;
        break;
    case A8_AUTH_TYPE:                          /* open; WPA2 with a password, or nothing */
        if (!(rc = answer(out, len, 12))) {
            put(out, 1);
            put(out + 4, 1);
            put(out + 8, s->join.wpa2 ? 8 : 0);
        }
        break;
    }
    return rc;
}

int a8_set(struct a8 *s, uint32_t type, int32_t val, const uint8_t *in, uint32_t len)
{
    (void)val;
    switch (type) {
    case A8_POWER:
        if (len < 12)
            return 22;
        s->off = !get(in + 8);
        if (s->off) {
            s->want_scan = s->want_join = 0;
            s->want_leave = 1;
        }
        return 0;
    case A8_SCAN_REQ:
        if (s->off)
            return 6;
        s->want_scan = 1;
        return 0;
    case A8_DISASSOCIATE:
        s->want_join = 0;
        s->want_leave = 1;
        return 0;
    case A8_ASSOCIATE: {
        struct a8_join *j = &s->join;
        uint32_t upper, n;
        if (len < 104)
            return 22;
        if (s->off)
            return 6;
        upper = in[8] | (uint32_t)in[9] << 8;
        n = get(in + 12);
        if (!n || n > 32)
            return 22;
        s->result = A8_PENDING;
        s->want_leave = 0;
        j->ssid_len = (uint8_t)n;
        copy(j->ssid, in + 16, 32);
        copy(j->bssid, in + 48, 6);
        j->wpa2 = upper == 8;
        if (upper && upper != 8)
            s->result = upper & 7u ? A8_BAD_AKM : A8_BAD_CIPHER;
        else if (j->wpa2 && (get(in + 60) != 32 || get(in + 64) != 6))  /* the key, made from the password */
            s->result = A8_BAD_KEY;
        else if (!j->wpa2 && get(in + 60))
            s->result = A8_BAD_CIPHER;          /* WEP */
        if (j->wpa2)
            copy(j->pmk, in + 72, 32);
        s->want_join = 1;                       /* the thread reports a result found here too */
        return 0;
    }
    }
    return 102;
}

void a8_link_data(const struct a8 *s, uint8_t out[A8_LINK_LEN])
{
    for (uint32_t i = 0; i < A8_LINK_LEN; i++)
        out[i] = 0;
    put(out, !s->up);
    put(out + 4, (uint32_t)s->ap.rssi);
    put(out + 8, !s->up && !s->want_leave);     /* not our doing */
    put(out + 12, s->up ? 0 : s->reason);
}
