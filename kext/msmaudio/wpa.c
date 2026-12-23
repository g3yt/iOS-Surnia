/* WPA2-Personal, the station's side: see wpa.h. */
#include "wpa.h"

static void copy(uint8_t *d, const uint8_t *s, uint32_t n)
{
    while (n--)
        *d++ = *s++;
}

static int cmp(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    for (; n; n--, a++, b++)
        if (*a != *b)
            return *a < *b ? -1 : 1;
    return 0;
}

/* ---- SHA-1 ---- */

struct sha1 { uint32_t h[5], n; uint8_t b[64]; };

static void block(struct sha1 *s)
{
    uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)s->b[4 * i] << 24 | (uint32_t)s->b[4 * i + 1] << 16 | (uint32_t)s->b[4 * i + 2] << 8 | s->b[4 * i + 3];
    for (int i = 16; i < 80; i++) {
        uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
        w[i] = v << 1 | v >> 31;
    }
    for (int i = 0; i < 80; i++) {
        uint32_t f = i < 20 ? ((b & c) | (~b & d)) + 0x5a827999u : i < 40 ? (b ^ c ^ d) + 0x6ed9eba1u
                   : i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdcu : (b ^ c ^ d) + 0xca62c1d6u;
        uint32_t t = (a << 5 | a >> 27) + f + e + w[i];
        e = d;
        d = c;
        c = b << 30 | b >> 2;
        b = a;
        a = t;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
}

static void start(struct sha1 *s)
{
    static const uint32_t h[5] = { 0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u };
    for (int i = 0; i < 5; i++)
        s->h[i] = h[i];
    s->n = 0;
}

static void add(struct sha1 *s, const uint8_t *d, uint32_t len)
{
    while (len--) {
        s->b[s->n++ & 63u] = *d++;
        if (!(s->n & 63u))
            block(s);
    }
}

static void end(struct sha1 *s, uint8_t out[20])
{
    static const uint8_t one = 0x80, nil = 0;
    uint32_t bits = s->n * 8u;
    add(s, &one, 1);
    while ((s->n & 63u) != 56u)
        add(s, &nil, 1);
    uint8_t l[8] = { 0, 0, 0, 0, (uint8_t)(bits >> 24), (uint8_t)(bits >> 16), (uint8_t)(bits >> 8), (uint8_t)bits };
    add(s, l, 8);
    for (int i = 0; i < 20; i++)
        out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i & 3)));
}

struct part { const uint8_t *d; uint32_t n; };

static void hmac(const uint8_t *key, uint32_t klen, const struct part *p, int parts, uint8_t out[20])
{
    struct sha1 s;
    uint8_t k[64] = { 0 };
    if (klen > 64) {
        start(&s);
        add(&s, key, klen);
        end(&s, k);
    } else {
        copy(k, key, klen);
    }
    for (int i = 0; i < 64; i++)
        k[i] ^= 0x36;
    start(&s);
    add(&s, k, 64);
    for (int i = 0; i < parts; i++)
        add(&s, p[i].d, p[i].n);
    end(&s, out);
    for (int i = 0; i < 64; i++)
        k[i] ^= 0x36 ^ 0x5c;
    start(&s);
    add(&s, k, 64);
    add(&s, out, 20);
    end(&s, out);
}

void wpa_hmac_sha1(const uint8_t *key, uint32_t klen, const uint8_t *d, uint32_t len, uint8_t out[20])
{
    struct part p = { d, len };
    hmac(key, klen, &p, 1, out);
}

void wpa_prf(const uint8_t *key, uint32_t klen, const char *label, const uint8_t *d, uint32_t len, uint8_t *out,
             uint32_t n)
{
    uint32_t l = 0;
    while (label[l])
        l++;
    for (uint8_t i = 0; n; i++) {
        uint8_t h[20];
        struct part p[3] = { { (const uint8_t *)label, l + 1 }, { d, len }, { &i, 1 } };
        hmac(key, klen, p, 3, h);
        uint32_t k = n < 20 ? n : 20;
        copy(out, h, k);
        out += k;
        n -= k;
    }
}

/* ---- AES-128, decryption only; small rather than fast ---- */

static uint8_t mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (; b; b >>= 1, a = (uint8_t)(a << 1 ^ (a >> 7) * 0x1b))
        if (b & 1)
            r ^= a;
    return r;
}

static void sboxes(uint8_t s[256], uint8_t inv[256])
{
    uint8_t p = 1, q = 1;
    do {
        p = (uint8_t)(p ^ p << 1 ^ (p >> 7) * 0x1b);            /* times 3 */
        q ^= (uint8_t)(q << 1);                                 /* divided by 3 */
        q ^= (uint8_t)(q << 2);
        q ^= (uint8_t)(q << 4);
        q ^= (uint8_t)((q >> 7) * 0x09);
        uint8_t x = (uint8_t)(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4));
        s[p] = x ^ 0x63;
    } while (p != 1);
    s[0] = 0x63;
    for (int i = 0; i < 256; i++)
        inv[s[i]] = (uint8_t)i;
}

struct aes { uint8_t rk[176], inv[256]; };

static void aes_key(struct aes *a, const uint8_t key[16])
{
    uint8_t s[256], rc = 1;
    sboxes(s, a->inv);
    copy(a->rk, key, 16);
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4] = { a->rk[i - 4], a->rk[i - 3], a->rk[i - 2], a->rk[i - 1] };
        if (!(i & 15)) {
            uint8_t f = t[0];
            t[0] = s[t[1]] ^ rc;
            t[1] = s[t[2]];
            t[2] = s[t[3]];
            t[3] = s[f];
            rc = mul(rc, 2);
        }
        for (int k = 0; k < 4; k++)
            a->rk[i + k] = a->rk[i - 16 + k] ^ t[k];
    }
}

static void aes_dec(const struct aes *a, uint8_t b[16])
{
    for (int i = 0; i < 16; i++)
        b[i] ^= a->rk[160 + i];
    for (int r = 9; r >= 0; r--) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++)                            /* rows shifted right, inverse box, round key */
            t[(i + 4 * (i & 3)) & 15] = a->inv[b[i]];
        for (int i = 0; i < 16; i++)
            t[i] ^= a->rk[16 * r + i];
        for (int c = 0; c < 16; c += 4)
            for (int k = 0; k < 4; k++)
                b[c + k] = r ? mul(t[c + k], 14) ^ mul(t[c + ((k + 1) & 3)], 11) ^ mul(t[c + ((k + 2) & 3)], 13) ^
                                   mul(t[c + ((k + 3) & 3)], 9)
                             : t[c + k];
    }
}

int wpa_unwrap(const uint8_t kek[16], const uint8_t *in, uint32_t n, uint8_t *out)
{
    struct aes a;
    uint8_t b[16];
    if (n < 24 || (n & 7u))
        return -1;
    uint32_t r = n / 8 - 1;
    aes_key(&a, kek);
    copy(b, in, 8);
    copy(out, in + 8, n - 8);
    for (int j = 5; j >= 0; j--)
        for (uint32_t i = r; i; i--) {
            uint32_t t = r * (uint32_t)j + i;
            b[7] ^= (uint8_t)t;
            b[6] ^= (uint8_t)(t >> 8);
            copy(b + 8, out + 8 * (i - 1), 8);
            aes_dec(&a, b);
            copy(out + 8 * (i - 1), b + 8, 8);
        }
    uint8_t bad = 0;
    for (int i = 0; i < 8; i++)
        bad |= b[i] ^ 0xa6;
    return bad ? -1 : 0;
}

/* ---- the exchange ---- */

const uint8_t wpa_rsn[WPA_RSN_LEN] = { 48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0 };

#define PAIRWISE  0x0008u
#define INSTALL   0x0040u
#define ACK       0x0080u
#define MIC       0x0100u
#define SECURE    0x0200u
#define ENCRYPTED 0x1000u

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }

static uint32_t reply(const struct wpa *w, uint8_t *o, uint32_t info, const uint8_t *nonce, const uint8_t *data, uint32_t n)
{
    uint8_t mac[20];
    uint32_t len = 99 + n;
    for (uint32_t i = 0; i < len; i++)
        o[i] = 0;
    o[0] = 1;                                                   /* 802.1X-2001, EAPOL-Key */
    o[1] = 3;
    o[2] = (uint8_t)((len - 4) >> 8);
    o[3] = (uint8_t)(len - 4);
    o[4] = 2;                                                   /* RSN */
    o[5] = (uint8_t)(info >> 8);
    o[6] = (uint8_t)info;
    copy(o + 9, w->replay, 8);
    if (nonce)
        copy(o + 17, nonce, 32);
    o[98] = (uint8_t)n;
    copy(o + 99, data, n);
    wpa_hmac_sha1(w->ptk, 16, o, len, mac);
    copy(o + 81, mac, 16);
    return len;
}

static int mic_ok(const struct wpa *w, const uint8_t *p, uint32_t len)
{
    static const uint8_t nil[16];
    uint8_t mac[20], bad = 0;
    const struct part part[3] = { { p, 81 }, { nil, 16 }, { p + 97, len - 97 } };
    hmac(w->ptk, 16, part, 3, mac);
    for (int i = 0; i < 16; i++)
        bad |= mac[i] ^ p[81 + i];
    return !bad;
}

static int group_key(struct wpa *w, const uint8_t *data, uint32_t n)
{
    uint8_t d[256];
    if (n > sizeof d + 8 || wpa_unwrap(w->ptk + 16, data, n, d))
        return -1;
    n -= 8;
    for (uint32_t at = 0; at + 2 <= n && at + 2 + d[at + 1] <= n && !(d[at] == 0xdd && !d[at + 1]); at += 2u + d[at + 1])
        if (d[at] == 0xdd && d[at + 1] == 22 && !d[at + 2] && d[at + 3] == 0x0f && d[at + 4] == 0xac && d[at + 5] == 1) {
            w->gtk_id = d[at + 6] & 3;
            copy(w->gtk, d + at + 8, 16);
            return 0;
        }
    return -1;
}

int wpa_input(struct wpa *w, const uint8_t *p, uint32_t len, uint8_t out[WPA_REPLY_MAX], uint32_t *n)
{
    *n = 0;
    if (len < 99 || p[1] != 3 || p[4] != 2)
        return WPA_IGNORED;
    uint32_t total = 4 + be16(p + 2), info = be16(p + 5), dlen = be16(p + 97);
    if (total > len || total < 99 || dlen > total - 99 || !(info & ACK))
        return WPA_IGNORED;
    if ((info & 7u) != 2)
        return WPA_UNSUPPORTED;                                 /* TKIP, or SHA-256 key management */
    if (!(info & MIC)) {                                        /* message 1 */
        if (!(info & PAIRWISE) || w->done)
            return WPA_IGNORED;
        uint8_t d[76];
        int first = cmp(w->ap, w->self, 6) < 0;
        copy(d, first ? w->ap : w->self, 6);
        copy(d + 6, first ? w->self : w->ap, 6);
        copy(w->anonce, p + 17, 32);
        first = cmp(w->anonce, w->snonce, 32) < 0;
        copy(d + 12, first ? w->anonce : w->snonce, 32);
        copy(d + 44, first ? w->snonce : w->anonce, 32);
        wpa_prf(w->pmk, 32, "Pairwise key expansion", d, 76, w->ptk, 48);
        copy(w->replay, p + 9, 8);
        w->have_ptk = 1;
        *n = reply(w, out, 2 | PAIRWISE | MIC, w->snonce, wpa_rsn, WPA_RSN_LEN);
        return WPA_REPLY;
    }
    if (!w->have_ptk || cmp(p + 9, w->replay, 8) <= 0)
        return WPA_IGNORED;
    if (!mic_ok(w, p, total))
        return WPA_BAD_MIC;
    if (info & PAIRWISE) {                                      /* message 3 */
        if (!(info & INSTALL) || !(info & ENCRYPTED) || cmp(p + 17, w->anonce, 32))
            return WPA_IGNORED;
        if (!w->done && group_key(w, p + 99, dlen))
            return WPA_UNSUPPORTED;
        copy(w->replay, p + 9, 8);
        *n = reply(w, out, 2 | PAIRWISE | MIC | SECURE, 0, 0, 0);
        int again = w->done;
        w->done = 1;
        return again ? WPA_REPLY : WPA_KEYS;
    }
    if (!w->done || !(info & ENCRYPTED) || group_key(w, p + 99, dlen))
        return WPA_IGNORED;
    copy(w->replay, p + 9, 8);
    *n = reply(w, out, 2 | MIC | SECURE, 0, 0, 0);
    return WPA_GROUP;
}
