#include "convert.h"

#include <arm_neon.h>
#include <math.h>
#include <string.h>

#define BLACK 64u
/* The 2 x 2 pattern: green, red / blue, green. */
enum { P_GR, P_R, P_B, P_GB };

static inline uint8x16_t back8(uint8x16_t v)
{
    v = vrev64q_u8(v);
    return vextq_u8(v, v, 8);
}

static inline uint8x16_t back16(uint8x16_t v)           /* pairs of Cb Cr stay pairs */
{
    v = vreinterpretq_u8_u16(vrev64q_u16(vreinterpretq_u16_u8(v)));
    return vextq_u8(v, v, 8);
}

void front_picture(const uint8_t *raw, uint8_t *y, unsigned ystep, uint8_t *uv, unsigned uvstep, int turned)
{
    for (unsigned j = 0; j < 480; j += 2, raw += 2 * 1280) {
        unsigned r = turned ? 479 - j : j;
        uint8_t *y0 = y + r * ystep, *y1 = turned ? y0 - ystep : y0 + ystep, *c = uv + r / 2 * uvstep;
        for (unsigned i = 0; i < 640; i += 16) {
            uint8x16x2_t a = vld2q_u8(raw + 2 * i), b = vld2q_u8(raw + 1280 + 2 * i);
            unsigned x = 624 - i;
            vst1q_u8(y0 + x, back8(a.val[1]));
            vst1q_u8(y1 + x, back8(b.val[1]));
            vst1q_u8(c + x, back16(vrhaddq_u8(a.val[0], b.val[0])));
        }
    }
}

unsigned brightness(const uint8_t *y, unsigned ystep, unsigned w, unsigned h)
{
    unsigned s = 0, n = 0;
    for (unsigned j = 8; j < h; j += 32)
        for (unsigned i = 8; i < w; i += 32, n++)
            s += y[j * ystep + i];
    return n ? s / n : 0;
}

/* Linear light in 1/4096 to picture values: sRGB's curve with a little more contrast. */
static uint8_t curve[4096];

static void lut_make(struct tone *t)
{
    if (!curve[4095])
        for (int i = 0; i < 4096; i++) {
            float x = (float)i / 4095.0f, g = x <= 0.0031308f ? 12.92f * x : 1.055f * powf(x, 1 / 2.4f) - 0.055f;
            g = 0.75f * g + 0.25f * g * g * (3 - 2 * g);
            curve[i] = (uint8_t)(g * 255.0f + 0.5f);
        }
    const uint32_t gain[4] = { 256, t->wr, t->wb, 256 };
    for (int p = 0; p < 4; p++)
        for (uint32_t v = 0; v < 1024; v++) {
            uint32_t x = v <= BLACK ? 0 : (v - BLACK) * gain[p] / 60u;     /* 256 * 959 / 60 = 4092 */
            t->lut[p][v] = curve[x > 4095 ? 4095 : x];
        }
}

void tone_start(struct tone *t, int full)
{
    memset(t, 0, sizeof *t);
    t->wr = 400;
    t->wb = 440;
    t->now = (struct expo){ 1010, 64, 2025 };
    t->slow = full ? 4050 : 4050;
    lut_make(t);
}

/* One row out of five bytes for four pixels, through the tables; one pixel more at
 * each end, of the same colour as two further in. */
static void unpack(const struct tone *t, const uint8_t *raw, unsigned w, unsigned odd, uint8_t *o)
{
    const uint8_t *a = t->lut[odd ? P_B : P_GR], *b = t->lut[odd ? P_GB : P_R];
    for (unsigned i = 0; i < w; i += 4, raw += 5) {
        uint32_t l = raw[4];
        o[i] = a[(uint32_t)raw[0] << 2 | (l & 3)];
        o[i + 1] = b[(uint32_t)raw[1] << 2 | (l >> 2 & 3)];
        o[i + 2] = a[(uint32_t)raw[2] << 2 | (l >> 4 & 3)];
        o[i + 3] = b[(uint32_t)raw[3] << 2 | l >> 6];
    }
    o[-1] = o[1];
    o[w] = o[w - 2];
}

static void sample(struct tone *t, const uint8_t *raw, unsigned line, unsigned w, unsigned h)
{
    memset(t->sum, 0, sizeof t->sum);
    t->n = 0;
    for (unsigned j = 8; j + 8 < h; j += 32) {
        const uint8_t *p = raw + j * line, *q = p + line;
        for (unsigned g = 4; g + 4 < w / 4; g += 7, t->n++) {
            const uint8_t *a = p + g * 5, *b = q + g * 5;
            uint32_t v[4] = { a[0], a[1], b[0], b[1] };
            for (int k = 0; k < 4; k++)
                t->sum[k] += v[k] << 2;
        }
    }
}

#define SAT_U ((int16_t)(0.564 * 1.30 * 128))
#define SAT_V ((int16_t)(0.713 * 1.30 * 128))

/* Row c with the detail given back that the Bayer pattern's averaging takes: of bars 4 pixels
 * apart 56 % of the contrast was left (tests/host/test_convert.c measures it). Added is the
 * difference from a 3 x 3 average, less `less` so that noise is not raised, at most MOST, times
 * 15/8, 9/8 or 5/8 (`k` 2, 1, 0). Bytes only: 9 ms a picture went into it with 16 bits. */
#define MOST 48
static inline uint8x16_t times(uint8x16_t m, int k)
{
    uint8x16_t e = vshrq_n_u8(m, 3);
    return k == 2 ? vsubq_u8(vaddq_u8(m, m), e) : vaddq_u8(e, k ? m : vshrq_n_u8(m, 1));
}

static void sharpen(const uint8_t *p, const uint8_t *c, const uint8_t *n, unsigned w, int k, unsigned less, uint8_t *o)
{
    static uint8_t avg[2560 + 32] __attribute__((aligned(16)));
    uint8_t *v = avg + 16;
    for (unsigned i = 0; i < w; i += 16)
        vst1q_u8(v + i, vrhaddq_u8(vhaddq_u8(vld1q_u8(p + i), vld1q_u8(n + i)), vld1q_u8(c + i)));
    v[-1] = v[0];
    v[w] = v[w - 1];
    const uint8x16_t core = vdupq_n_u8((uint8_t)less), most = vdupq_n_u8(MOST);
    for (unsigned i = 0; i < w; i += 16) {
        uint8x16_t x = vld1q_u8(c + i), b = vrhaddq_u8(vhaddq_u8(vld1q_u8(v + i - 1), vld1q_u8(v + i + 1)), vld1q_u8(v + i)),
                   up = vminq_u8(vqsubq_u8(vqsubq_u8(x, b), core), most), down = vminq_u8(vqsubq_u8(vqsubq_u8(b, x), core), most);
        vst1q_u8(o + i, vqsubq_u8(vqaddq_u8(x, times(up, k)), times(down, k)));
    }
}

void rear_picture(struct tone *t, const uint8_t *raw, unsigned line, unsigned w, unsigned h, uint8_t *y, unsigned ystep,
                  uint8_t *uv, unsigned uvstep)
{
    static uint8_t rows[3][2560 + 64] __attribute__((aligned(16)));
    static uint8_t lum[3][2560] __attribute__((aligned(16)));       /* Y before sharpening, the last three rows */
    uint8_t *r[3] = { rows[0] + 16, rows[1] + 16, rows[2] + 16 };
    const int k = t->now.gain <= 64 ? 2 : t->now.gain <= 256 ? 1 : 0;   /* dark: more noise than detail */
    const unsigned less = t->now.gain <= 64 ? 1 : t->now.gain <= 128 ? 2 : 4;
    const uint8x16_t even = vreinterpretq_u8_u16(vdupq_n_u16(0x00ff));
    sample(t, raw, line, w, h);
    unpack(t, raw, w, 0, r[1]);
    unpack(t, raw + line, w, 1, r[2]);
    memcpy(r[0] - 1, r[2] - 1, w + 2);          /* above the first row: like the one below it */
    for (unsigned j = 0; j < h; j++) {
        const uint8_t *p = r[0], *c = r[1], *n = r[2];
        uint8_t *yo = lum[j % 3], *co = uv + j / 2 * uvstep;
        for (unsigned i = 0; i < w; i += 16) {
            uint8x16_t m = vld1q_u8(c + i), H = vrhaddq_u8(vld1q_u8(c + i - 1), vld1q_u8(c + i + 1)),
                       V = vrhaddq_u8(vld1q_u8(p + i), vld1q_u8(n + i)),
                       D = vrhaddq_u8(vhaddq_u8(vld1q_u8(p + i - 1), vld1q_u8(p + i + 1)),
                                      vhaddq_u8(vld1q_u8(n + i - 1), vld1q_u8(n + i + 1))),
                       X = vhaddq_u8(H, V), R, G, B;
            if (!(j & 1)) {             /* green red green red */
                R = vbslq_u8(even, H, m);
                G = vbslq_u8(even, m, X);
                B = vbslq_u8(even, V, D);
            } else {                    /* blue green blue green */
                R = vbslq_u8(even, D, V);
                G = vbslq_u8(even, X, m);
                B = vbslq_u8(even, m, H);
            }
            uint16x8_t lo = vmull_u8(vget_low_u8(R), vdup_n_u8(77)), hi = vmull_u8(vget_high_u8(R), vdup_n_u8(77));
            lo = vmlal_u8(lo, vget_low_u8(G), vdup_n_u8(150));
            hi = vmlal_u8(hi, vget_high_u8(G), vdup_n_u8(150));
            lo = vmlal_u8(lo, vget_low_u8(B), vdup_n_u8(29));
            hi = vmlal_u8(hi, vget_high_u8(B), vdup_n_u8(29));
            uint8x16_t Y = vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8));
            vst1q_u8(yo + i, Y);
            if (!(j & 1)) {
                int16x8_t y2 = vreinterpretq_s16_u16(vpaddlq_u8(Y)), r2 = vreinterpretq_s16_u16(vpaddlq_u8(R)),
                          b2 = vreinterpretq_s16_u16(vpaddlq_u8(B));
                /* differences of sums of two, halved to keep 16 bits */
                int16x8_t u = vshrq_n_s16(vmulq_n_s16(vshrq_n_s16(vsubq_s16(b2, y2), 1), SAT_U), 7),
                          v = vshrq_n_s16(vmulq_n_s16(vshrq_n_s16(vsubq_s16(r2, y2), 1), SAT_V), 7);
                uint8x8x2_t o = { { vqmovun_s16(vaddq_s16(u, vdupq_n_s16(128))), vqmovun_s16(vaddq_s16(v, vdupq_n_s16(128))) } };
                vst2_u8(co + i, o);
            }
        }
        if (j)
            sharpen(lum[(j < 2 ? 0 : j - 2) % 3], lum[(j - 1) % 3], lum[j % 3], w, k, less, y + (j - 1) * ystep);
        if (j + 1 == h)
            sharpen(lum[(j - 1) % 3], lum[j % 3], lum[j % 3], w, k, less, y + j * ystep);
        uint8_t *old = r[0];
        r[0] = r[1];
        r[1] = r[2];
        r[2] = old;
        if (j + 2 < h)
            unpack(t, raw + (j + 2) * line, w, j & 1, old);
        else
            memcpy(old - 1, r[0] - 1, w + 2);
    }
}

#define FLICKER 505u            /* lines in 1/120 s: lamps on 60 Hz do not flicker over whole numbers of it */
#define TARGET  180u            /* green above black, of 959; 135 was darker than Android's picture of the same room */

int tone_next(struct tone *t, struct expo *e)
{
    if (t->skip) {              /* the last change takes two pictures to arrive */
        t->skip--;
        return 0;
    }
    if (!t->n)
        return 0;
    uint32_t m[4];
    for (int k = 0; k < 4; k++) {
        uint32_t v = (uint32_t)(t->sum[k] / t->n) + 1;
        m[k] = v > BLACK ? v - BLACK : 1;
    }
    uint32_t g = (m[P_GR] + m[P_GB]) / 2;
    g = g ? g : 1;
    t->mean = g;

    /* white: on average the world is grey; slowly, within what daylight and lamps need */
    if (g > 12 && g < 700) {
        uint32_t wr = 256 * g / m[P_R], wb = 256 * g / m[P_B];
        wr = wr < 280 ? 280 : wr > 700 ? 700 : wr;
        wb = wb < 280 ? 280 : wb > 760 ? 760 : wb;
        uint32_t f = t->steady < 6 ? 2 : 8, nr = (t->wr * (f - 1) + wr) / f, nb = (t->wb * (f - 1) + wb) / f;
        if (nr != t->wr || nb != t->wb) {
            t->wr = nr;
            t->wb = nb;
            lut_make(t);
        }
    }

    /* exposure: lines first, then gain to 10 (Android too stays at 1/30 s in a lit room), then slower frames, then gain to 16 */
    if (g * 100 > TARGET * 88 && g * 100 < TARGET * 114) {
        t->steady++;
        return 0;
    }
    uint64_t want = (uint64_t)t->now.lines * t->now.gain * TARGET / g;
    uint64_t have = (uint64_t)t->now.lines * t->now.gain;
    want = want > have * 3 ? have * 3 : want * 3 < have ? have / 3 : want;
    want = want < 4 * 32 ? 4 * 32 : want;
    uint32_t lines, gain, frame = 2025;
    if (want <= 2010u * 32) {
        lines = (uint32_t)(want / 32);
    } else if (want <= 2010u * 320 || t->slow <= 2025) {
        lines = 2010;
    } else {
        frame = t->slow;
        lines = frame - 15;
    }
    if (lines >= FLICKER)
        lines -= lines % FLICKER;
    gain = (uint32_t)(want / lines);
    gain = gain < 32 ? 32 : gain > 512 ? 512 : gain;
    if (lines == t->now.lines && gain == t->now.gain && frame == t->now.frame) {
        t->steady++;            /* as far as it goes */
        return 0;
    }
    t->now = *e = (struct expo){ lines, gain, frame };
    t->skip = 2;
    t->steady = 0;
    return 1;
}

uint32_t rear_sharpness(const uint8_t *raw, unsigned line, unsigned w, unsigned h, uint32_t mean)
{
    /* Squares: edges count, noise hardly. With plain differences of the upper 8 bits the search
     * ended 59 of 1023 steps off on average with everyday contrast (2026-12-23, simulated). */
    uint64_t s = 0;
    uint32_t n = 0;
    for (unsigned j = h / 3 & ~1u; j < h * 2 / 3; j++) {
        const uint8_t *p = raw + j * line + w / 12 * 5;
        for (unsigned g = 0; g < w / 12; g++, p += 5, n += 2) {
            uint32_t l = p[4];
            int d = (int)((uint32_t)p[0] << 2 | (l & 3)) - (int)((uint32_t)p[2] << 2 | (l >> 4 & 3)),
                e = (int)((uint32_t)p[1] << 2 | (l >> 2 & 3)) - (int)((uint32_t)p[3] << 2 | l >> 6);
            s += (uint32_t)(d * d) + (uint32_t)(e * e);
        }
    }
    uint64_t m = mean + 8;
    s = n ? s * 65536 / (n * m * m) : 0;
    return s > 0x3fffffff ? 0x3fffffff : (uint32_t)s;
}

/* Measured on the phone, 2026-12-27: below 125 the lens lies on its stop; a scene 2 m away is
 * sharpest at 200, half as sharp 40 steps beside it. Android's driver goes up to about 405. */
#define F_FIRST 120
#define F_LAST  440
#define F_STEP  40
#define F_FSTEP 14
#define F_WAIT  2               /* pictures until the lens has moved and is seen */

static int focus_go(struct focus *f, int pos, uint32_t *out)
{
    f->pos = pos < 0 ? 0 : pos > 1023 ? 1023 : pos;
    f->wait = F_WAIT;
    *out = (uint32_t)f->pos;
    return 1;
}

int focus_next(struct focus *f, uint32_t sharp, int steady, uint32_t *pos)
{
    if (f->wait) {
        f->wait--;
        return 0;
    }
    switch (f->state) {
    case F_START:
        if (!steady)
            return 0;           /* brightness first */
        f->state = F_COARSE;
        f->step = F_STEP;
        f->to = F_LAST;
        f->top = 0;
        f->low = ~0u;
        f->best = F_FIRST;
        f->scans++;
        return focus_go(f, F_FIRST, pos);
    case F_COARSE:
    case F_FINE:
        if (sharp > f->top) {
            f->top = sharp;
            f->best = f->pos;
        }
        f->low = sharp < f->low ? sharp : f->low;
        if (f->pos + f->step <= f->to)
            return focus_go(f, f->pos + f->step, pos);
        if (f->state == F_COARSE) {
            f->state = F_FINE;
            f->step = F_FSTEP;
            f->to = f->best + 2 * F_FSTEP;
            f->top = 0;
            return focus_go(f, f->best - 2 * F_FSTEP, pos);
        }
        f->state = F_HOLD;
        f->ref = 0;
        f->off = 0;
        return focus_go(f, f->best, pos);
    default:
        if (!f->ref) {
            f->ref = sharp + 1;
            return 0;
        }
        /* a third more or less detail for half a second: something else is in view */
        if (steady && (sharp * 3 < f->ref * 2 || sharp * 2 > f->ref * 3)) {
            if (++f->off > 15)
                f->state = F_START;
        } else {
            f->off = 0;
        }
        return 0;
    }
}

/* ---- pictures of iOS's into others ---- */

static uint32_t box(const uint8_t *p, unsigned step, unsigned gap, unsigned x0, unsigned x1, unsigned y0, unsigned y1)
{
    uint32_t s = 0;
    for (unsigned j = y0; j < y1; j++)
        for (unsigned i = x0; i < x1; i++)
            s += p[j * step + i * gap];
    uint32_t n = (x1 - x0) * (y1 - y0);
    static const uint32_t part[16] = { 0, 65537, 32769, 21846, 16385, 13108, 10923, 9363, 8193, 7282, 6554, 5958, 5462, 5042, 4682, 4370 };
    return n < 16 ? (s + n / 2) * part[n] >> 16 : (s + n / 2) / n;      /* the same, without a division */
}

static uint8_t clip(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

/* Same size, to BGRA (a whole photo): two pixels share a colour. */
static void whole_bgra(const struct pic *s, unsigned x, unsigned y, unsigned w, unsigned h, const struct pic *d)
{
    const int sv = s->format == PIC_420V;
    uint8_t line[8192 + 2], uv[8192 + 2];                               /* the camera's memory may be slow to read by the byte */
    for (unsigned j = 0; j < h; j++) {
        memcpy(line, s->p[0] + (y + j) * s->step[0] + x, w);
        if (!(j & 1))
            memcpy(uv, s->p[1] + (y + j) / 2 * s->step[1] + x, (w + 1) & ~1u);
        uint8_t *o = d->p[0] + j * d->step[0];
        for (unsigned i = 0; i < w; i += 2) {
            int u = uv[i] - 128, v = uv[i + 1] - 128;
            if (sv)
                u = u * 255 / 224, v = v * 255 / 224;
            const int r = (v * 359 + 128) >> 8, g = (u * 88 + v * 183 + 128) >> 8, b = (u * 454 + 128) >> 8;
            for (unsigned k = i; k < i + 2 && k < w; k++, o += 4) {
                const int l = sv ? clip(((line[k] - 16) * 298 + 128) >> 8) : line[k];
                o[0] = clip(l + b);
                o[1] = clip(l - g);
                o[2] = clip(l + r);
                o[3] = 255;
            }
        }
    }
}


int pic_transfer(const struct pic *s, unsigned x, unsigned y, unsigned w, unsigned h, const struct pic *d)
{
    const int planar = d->format == PIC_420F || d->format == PIC_420V;
    if ((s->format != PIC_420F && s->format != PIC_420V) || (!planar && d->format != PIC_BGRA && d->format != PIC_L565))
        return -1;
    if (!w || !h || !d->w || !d->h || x + w > s->w || y + h > s->h || w > 8192 || h > 8192 || d->w > 8192 || d->h > 8192)
        return -1;
    const int sv = s->format == PIC_420V, dv = d->format == PIC_420V;
    const unsigned cw = (s->w + 1) / 2, ch = (s->h + 1) / 2;
    if (d->format == PIC_BGRA && w == d->w && h == d->h && !((x | y) & 1)) {
        whole_bgra(s, x, y, w, h, d);
        return 0;
    }
    uint16_t at[8192 + 2];                                              /* where each column starts */
    for (unsigned i = 0; i < d->w + 2; i++)
        at[i] = (uint16_t)(x + i * w / d->w);
    for (unsigned j = 0; j < d->h; j++) {
        unsigned y0 = y + j * h / d->h, y1 = y + (j + 1) * h / d->h;
        y1 = y1 > y0 ? y1 : y0 + 1;
        unsigned c0 = y0 / 2, c1 = (y1 + 1) / 2;
        c1 = c1 > ch ? ch : c1;
        uint8_t *o = d->p[0] + j * d->step[0];
        for (unsigned i = 0; i < d->w; i++) {
            unsigned x0 = at[i], x1 = at[i + 1];
            x1 = x1 > x0 ? x1 : x0 + 1;
            int l = (int)box(s->p[0], s->step[0], 1, x0, x1, y0, y1);
            l = sv ? clip(((l - 16) * 298 + 128) >> 8) : l;             /* full range from here */
            if (planar && (j | i) & 1) {
                o[i] = dv ? (uint8_t)(16 + (l * 219 + 127) / 255) : (uint8_t)l;
                continue;
            }
            unsigned a0 = x0 / 2, a1 = (x1 + 1) / 2;
            unsigned b1 = c1;
            if (planar) {                                               /* one for 2 x 2 */
                a1 = (at[i + 2] + 1) / 2;
                b1 = (y + (j + 2) * h / d->h + 1) / 2;
                b1 = b1 > ch ? ch : b1;
            }
            a1 = a1 > cw ? cw : a1;
            a1 = a1 > a0 ? a1 : a0 + 1;
            b1 = b1 > c0 ? b1 : c0 + 1;
            int u = (int)box(s->p[1], s->step[1], 2, a0, a1, c0, b1), v = (int)box(s->p[1] + 1, s->step[1], 2, a0, a1, c0, b1);
            if (planar) {
                uint8_t *q = d->p[1] + j / 2 * d->step[1] + i;
                o[i] = dv ? (uint8_t)(16 + (l * 219 + 127) / 255) : (uint8_t)l;
                q[0] = sv == dv ? (uint8_t)u : dv ? clip(128 + (u - 128) * 224 / 255) : clip(128 + (u - 128) * 255 / 224);
                q[1] = sv == dv ? (uint8_t)v : dv ? clip(128 + (v - 128) * 224 / 255) : clip(128 + (v - 128) * 255 / 224);
                continue;
            }
            u -= 128;
            v -= 128;
            if (sv)
                u = u * 255 / 224, v = v * 255 / 224;
            uint8_t r = clip(l + ((v * 359 + 128) >> 8)), g = clip(l - ((u * 88 + v * 183 + 128) >> 8)), b = clip(l + ((u * 454 + 128) >> 8));
            if (d->format == PIC_BGRA) {
                o[4 * i] = b;
                o[4 * i + 1] = g;
                o[4 * i + 2] = r;
                o[4 * i + 3] = 255;
            } else {
                uint16_t t = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
                o[2 * i] = (uint8_t)t;
                o[2 * i + 1] = (uint8_t)(t >> 8);
            }
        }
    }
    return 0;
}
