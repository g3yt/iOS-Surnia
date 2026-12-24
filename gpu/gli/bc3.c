/*
 * RGBA8 to DXT5 while a texture is loaded, for squeeze.c. A block of 4x4 pixels becomes two
 * alphas with six steps between them, and two 5:6:5 colours with two steps between them.
 *
 * Colours: the end points are the pixels furthest apart along the block's main direction, then
 * moved once by least squares, kept if better. Blocks of one colour (most of a sprite sheet is
 * empty) take a table. Plain C, no libm: also built on the Mac (tests/host/test_bc3.c).
 */
#include <string.h>

#include "bc3.h"

/* For one value: the pair of 5 (or 6) bit ends whose 2/3 : 1/3 step comes closest. */
static uint8_t one5[256][2], one6[256][2];

static inline int up5(int v) { return v << 3 | v >> 2; }
static inline int up6(int v) { return v << 2 | v >> 4; }

static void table(uint8_t (*t)[2], int n, int (*up)(int))
{
    for (int v = 0; v < 256; v++) {
        int best = 1 << 30;
        for (int a = 0; a < n; a++)
            for (int b = 0; b < n; b++) {
                int d = (2 * up(a) + up(b)) / 3 - v, s = a > b ? a - b : b - a;
                int e = (d < 0 ? -d : d) * 256 + s;      /* close ends: decoders round differently */
                if (e < best) {
                    best = e;
                    t[v][0] = (uint8_t)a;
                    t[v][1] = (uint8_t)b;
                }
            }
    }
}

static int up5f(int v) { return up5(v); }
static int up6f(int v) { return up6(v); }

void bc3_init(void)
{
    table(one5, 32, up5f);
    table(one6, 64, up6f);
}

static inline void put16(uint8_t *o, unsigned v)
{
    o[0] = (uint8_t)v;
    o[1] = (uint8_t)(v >> 8);
}

static unsigned alpha(uint8_t *o, const uint8_t (*p)[4])
{
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; i++) {
        if (p[i][3] < lo)
            lo = p[i][3];
        if (p[i][3] > hi)
            hi = p[i][3];
    }
    o[0] = (uint8_t)hi;
    o[1] = (uint8_t)lo;
    memset(o + 2, 0, 6);
    if (hi == lo)
        return 0;
    unsigned err = 0;
    uint64_t bits = 0;
    int span = hi - lo;
    for (int i = 0; i < 16; i++) {
        int k = ((p[i][3] - lo) * 14 + span) / (2 * span);      /* 0 = lo ... 7 = hi */
        int e = (k * hi + (7 - k) * lo) / 7 - p[i][3];
        err += (unsigned)(e * e);
        bits |= (uint64_t)(k == 7 ? 0 : k == 0 ? 1 : 8 - k) << (3 * i);
    }
    for (int i = 0; i < 6; i++)
        o[2 + i] = (uint8_t)(bits >> (8 * i));
    return err;
}

/* The best of the four colours for each pixel. */
static unsigned match(const uint8_t (*p)[4], unsigned a, unsigned b, uint32_t *bits)
{
    int c[4][3] = { { up5((int)(a >> 11)), up6((int)(a >> 5 & 63)), up5((int)(a & 31)) },
                    { up5((int)(b >> 11)), up6((int)(b >> 5 & 63)), up5((int)(b & 31)) } };
    for (int k = 0; k < 3; k++) {
        c[2][k] = (2 * c[0][k] + c[1][k]) / 3;
        c[3][k] = (c[0][k] + 2 * c[1][k]) / 3;
    }
    unsigned err = 0;
    uint32_t w = 0;
    for (int i = 0; i < 16; i++) {
        unsigned best = ~0u, at = 0;
        for (unsigned k = 0; k < 4; k++) {
            int x = c[k][0] - p[i][0], y = c[k][1] - p[i][1], z = c[k][2] - p[i][2];
            unsigned e = (unsigned)(x * x + y * y + z * z);
            if (e < best) {
                best = e;
                at = k;
            }
        }
        err += best;
        w |= at << (2 * i);
    }
    *bits = w;
    return err;
}

static inline int clamp(float v, int most)
{
    int i = (int)(v + 0.5f);
    return v < 0 ? 0 : i > most ? most : i;
}

static inline unsigned pack(float r, float g, float b)
{
    return (unsigned)(clamp(r * (31 / 255.f), 31) << 11 | clamp(g * (63 / 255.f), 63) << 5 | clamp(b * (31 / 255.f), 31));
}

/* Ends that fit the choice of steps best. */
static int refine(const uint8_t (*p)[4], uint32_t bits, unsigned *a, unsigned *b)
{
    static const float part[4] = { 1, 0, 2 / 3.f, 1 / 3.f };
    float aa = 0, bb = 0, ab = 0, x[3] = { 0 }, y[3] = { 0 };
    for (int i = 0; i < 16; i++) {
        float u = part[bits >> (2 * i) & 3], v = 1 - u;
        aa += u * u;
        bb += v * v;
        ab += u * v;
        for (int k = 0; k < 3; k++) {
            x[k] += u * p[i][k];
            y[k] += v * p[i][k];
        }
    }
    float d = aa * bb - ab * ab;
    if (d < 1e-3f)
        return 0;
    d = 1 / d;
    float e[2][3];
    for (int k = 0; k < 3; k++) {
        e[0][k] = (x[k] * bb - y[k] * ab) * d;
        e[1][k] = (y[k] * aa - x[k] * ab) * d;
    }
    *a = pack(e[0][0], e[0][1], e[0][2]);
    *b = pack(e[1][0], e[1][1], e[1][2]);
    return 1;
}

static unsigned colour(uint8_t *o, const uint8_t (*p)[4])
{
    unsigned a, b, err;
    uint32_t bits;
    int same = 1;
    for (int i = 1; i < 16; i++)
        same &= p[i][0] == p[0][0] && p[i][1] == p[0][1] && p[i][2] == p[0][2];
    if (same) {
        a = (unsigned)(one5[p[0][0]][0] << 11 | one6[p[0][1]][0] << 5 | one5[p[0][2]][0]);
        b = (unsigned)(one5[p[0][0]][1] << 11 | one6[p[0][1]][1] << 5 | one5[p[0][2]][1]);
        err = match(p, a, b, &bits);
    } else {
        int mean[3] = { 8, 8, 8 }, cv[6] = { 0 };
        for (int i = 0; i < 16; i++)
            for (int k = 0; k < 3; k++)
                mean[k] += p[i][k];
        for (int k = 0; k < 3; k++)
            mean[k] >>= 4;
        for (int i = 0; i < 16; i++) {
            int r = p[i][0] - mean[0], g = p[i][1] - mean[1], l = p[i][2] - mean[2];
            cv[0] += r * r; cv[1] += r * g; cv[2] += r * l; cv[3] += g * g; cv[4] += g * l; cv[5] += l * l;
        }
        /* the main direction: start at the strongest channel's row, four steps */
        float v[3];
        int s = cv[0] >= cv[3] && cv[0] >= cv[5] ? 0 : cv[3] >= cv[5] ? 1 : 2;
        static const uint8_t row[3][3] = { { 0, 1, 2 }, { 1, 3, 4 }, { 2, 4, 5 } };
        for (int k = 0; k < 3; k++)
            v[k] = (float)cv[row[s][k]];
        for (int n = 0; n < 4; n++) {
            float t[3], m = 0;
            for (int k = 0; k < 3; k++) {
                t[k] = v[0] * (float)cv[row[k][0]] + v[1] * (float)cv[row[k][1]] + v[2] * (float)cv[row[k][2]];
                float q = t[k] < 0 ? -t[k] : t[k];
                m = q > m ? q : m;
            }
            if (m <= 0)
                break;
            for (int k = 0; k < 3; k++)
                v[k] = t[k] / m;
        }
        float lo = 1e30f, hi = -1e30f;
        int il = 0, ih = 0;
        for (int i = 0; i < 16; i++) {
            float d = v[0] * p[i][0] + v[1] * p[i][1] + v[2] * p[i][2];
            if (d < lo) { lo = d; il = i; }
            if (d > hi) { hi = d; ih = i; }
        }
        a = pack(p[ih][0], p[ih][1], p[ih][2]);
        b = pack(p[il][0], p[il][1], p[il][2]);
        err = match(p, a, b, &bits);
        for (int n = 0; n < 2 && err; n++) {
            unsigned a2, b2;
            uint32_t w;
            if (!refine(p, bits, &a2, &b2) || (a2 == a && b2 == b))
                break;
            unsigned e = match(p, a2, b2, &w);
            if (e >= err)
                break;
            err = e; a = a2; b = b2; bits = w;
        }
    }
    if (a < b) {            /* four colours whichever way the reader takes it */
        unsigned t = a;
        a = b;
        b = t;
        bits ^= 0x55555555u;
    } else if (a == b)
        bits = 0;           /* three colours and black, for some readers */
    put16(o, a);
    put16(o + 2, b);
    put16(o + 4, bits & 0xffff);
    put16(o + 6, bits >> 16);
    return err;
}

uint64_t bc3_rows(uint8_t *out, const uint8_t *px, size_t stride, unsigned w, unsigned h, unsigned r0, unsigned r1)
{
    unsigned across = (w + 3) / 4;
    uint64_t err = 0;
    out += (size_t)r0 * across * 16;
    for (unsigned r = r0; r < r1; r++)
        for (unsigned c = 0; c < across; c++, out += 16) {
            uint8_t p[16][4];
            for (unsigned y = 0; y < 4; y++) {
                unsigned sy = r * 4 + y < h ? r * 4 + y : h - 1;
                const uint8_t *s = px + sy * stride;
                if (c * 4 + 4 <= w)
                    memcpy(p[y * 4], s + c * 16, 16);
                else
                    for (unsigned x = 0; x < 4; x++)
                        memcpy(p[y * 4 + x], s + (c * 4 + x < w ? c * 4 + x : w - 1) * 4, 4);
            }
            uint32_t q[16], any = 0;
            memcpy(q, p, 64);
            for (int i = 0; i < 16; i++)
                any |= q[i];
            if (!any) {
                memset(out, 0, 16);
                continue;
            }
            err += alpha(out, (const uint8_t (*)[4])p);
            err += colour(out + 8, (const uint8_t (*)[4])p);
        }
    return err;
}
