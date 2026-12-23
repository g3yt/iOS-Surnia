/*
 * Framebuffer drawing for the continuous-splash buffer LK leaves scanning
 * out. Stores are naturally aligned (32-bit for 4 bytes per pixel when
 * the address allows it, otherwise bytes) because with the MMU off every
 * data access is Device memory and unaligned accesses fault.
 */
#include "fb.h"
#include "lib.h"

int fb_setup(struct fb *fb, void *base, uint32_t width, uint32_t height,
             uint32_t stride, uint32_t cpp, uint32_t unpack)
{
    k_memset(fb, 0, sizeof(*fb));
    if (!base || !width || !height || cpp < 2 || cpp > 4 || stride < width * cpp)
        return -1;

    fb->base = (uint8_t *)base;
    fb->width = width;
    fb->height = height;
    fb->stride = stride;
    fb->cpp = cpp;
    for (int i = 0; i < 4; i++)
        fb->byte_of[i] = -1;

    if (cpp == 2) {
        /* RGB565: ELEM0 names the component in the low bits. */
        uint32_t e0 = unpack & 0xFF;
        if (e0 != MDP_ELEM_B && e0 != MDP_ELEM_R)
            return -2;
        fb->rgb565_r_low = e0 == MDP_ELEM_R;
        return 0;
    }

    int seen = 0;
    for (uint32_t n = 0; n < cpp; n++) {
        uint32_t e = (unpack >> (8 * n)) & 0xFF;
        if (e > MDP_ELEM_A || (seen & (1 << e)))
            return -3;
        seen |= 1 << e;
        if (e == MDP_ELEM_R)
            fb->byte_of[0] = (int8_t)n;
        else if (e == MDP_ELEM_G)
            fb->byte_of[1] = (int8_t)n;
        else if (e == MDP_ELEM_B)
            fb->byte_of[2] = (int8_t)n;
        else
            fb->byte_of[3] = (int8_t)n;
    }
    if (fb->byte_of[0] < 0 || fb->byte_of[1] < 0 || fb->byte_of[2] < 0)
        return -4;
    return 0;
}

/* Packs an RGB value into the pixel's memory bytes. */
static void pack(const struct fb *fb, uint32_t rgb, uint8_t out[4])
{
    uint8_t r = (uint8_t)(rgb >> 16), g = (uint8_t)(rgb >> 8), b = (uint8_t)rgb;

    out[0] = out[1] = out[2] = out[3] = 0xFF;
    if (fb->cpp == 2) {
        uint16_t hi = fb->rgb565_r_low ? b : r;
        uint16_t lo = fb->rgb565_r_low ? r : b;
        uint16_t v = (uint16_t)(((hi >> 3) << 11) | ((g >> 2) << 5) | (lo >> 3));
        out[0] = (uint8_t)v;
        out[1] = (uint8_t)(v >> 8);
        return;
    }
    out[fb->byte_of[0]] = r;
    out[fb->byte_of[1]] = g;
    out[fb->byte_of[2]] = b;
}

static void put_row(const struct fb *fb, uint8_t *p, uint32_t n, const uint8_t px[4])
{
    if (fb->cpp == 4 && !((uintptr_t)p & 3)) {
        uint32_t w = (uint32_t)px[0] | ((uint32_t)px[1] << 8) | ((uint32_t)px[2] << 16) | ((uint32_t)px[3] << 24);
        volatile uint32_t *q = (volatile uint32_t *)p;
        while (n--)
            *q++ = w;
        return;
    }
    if (fb->cpp == 2 && !((uintptr_t)p & 1)) {
        uint16_t h = (uint16_t)(px[0] | (px[1] << 8));
        volatile uint16_t *q = (volatile uint16_t *)p;
        while (n--)
            *q++ = h;
        return;
    }
    volatile uint8_t *q = p;
    while (n--)
        for (uint32_t k = 0; k < fb->cpp; k++)
            *q++ = px[k];
}

void fb_fill(const struct fb *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb)
{
    if (x >= fb->width || y >= fb->height)
        return;
    if (w > fb->width - x)
        w = fb->width - x;
    if (h > fb->height - y)
        h = fb->height - y;

    uint8_t px[4];
    pack(fb, rgb, px);
    for (uint32_t row = 0; row < h; row++)
        put_row(fb, fb->base + (y + row) * fb->stride + x * fb->cpp, w, px);
}

uint32_t fb_get(const struct fb *fb, uint32_t x, uint32_t y)
{
    if (x >= fb->width || y >= fb->height)
        return 0;
    const volatile uint8_t *p = fb->base + y * fb->stride + x * fb->cpp;
    if (fb->cpp == 2) {
        uint16_t v = (uint16_t)(p[0] | (p[1] << 8));
        uint32_t hi = (v >> 11) << 3, g = ((v >> 5) & 0x3F) << 2, lo = (v & 0x1F) << 3;
        return fb->rgb565_r_low ? RGB(lo, g, hi) : RGB(hi, g, lo);
    }
    return RGB(p[fb->byte_of[0]], p[fb->byte_of[1]], p[fb->byte_of[2]]);
}

void fb_glyph(const struct fb *fb, uint32_t x, uint32_t y, char c, uint32_t scale,
              uint32_t fg, uint32_t bg)
{
    if ((uint8_t)c < 0x20 || (uint8_t)c > 0x7E)
        c = '?';
    const uint8_t *g = font8x8[(uint8_t)c - 0x20];
    uint8_t pf[4], pb[4];
    pack(fb, fg, pf);
    pack(fb, bg, pb);

    for (uint32_t gy = 0; gy < 8 * scale; gy++) {
        uint32_t py = y + gy;
        if (py >= fb->height)
            break;
        uint8_t bits = g[gy / scale];
        for (uint32_t gx = 0; gx < 8; gx++) {
            uint32_t px = x + gx * scale;
            if (px >= fb->width)
                break;
            uint32_t n = scale;
            if (n > fb->width - px)
                n = fb->width - px;
            put_row(fb, fb->base + py * fb->stride + px * fb->cpp, n, (bits >> gx) & 1 ? pf : pb);
        }
    }
}

void fb_text(const struct fb *fb, uint32_t x, uint32_t y, const char *s, uint32_t scale,
             uint32_t fg, uint32_t bg)
{
    for (; *s; s++, x += 8 * scale)
        fb_glyph(fb, x, y, *s, scale, fg, bg);
}

/* "LOGO", width, height (16 bits each), a byte a pixel: how bright on black. */
int fb_logo(const struct fb *fb, const uint8_t *p, uint32_t size)
{
    if (!p || size < 8 || p[0] != 'L' || p[1] != 'O' || p[2] != 'G' || p[3] != 'O')
        return -1;
    uint32_t w = p[4] | (uint32_t)p[5] << 8, h = p[6] | (uint32_t)p[7] << 8;
    if (!w || !h || w > fb->width || h > fb->height || size - 8 != w * h)
        return -1;
    uint32_t x0 = (fb->width - w) / 2, y0 = (fb->height - h) / 2;
    p += 8;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++, p++)
            if (*p)
                fb_fill(fb, x0 + x, y0 + y, 1, 1, RGB(*p, *p, *p));
    return 0;
}

uint32_t fb_draw_calibration(const struct fb *fb)
{
    static const uint32_t bars[8] = { C_WHITE, C_RED, C_GREEN, C_BLUE,
                                      C_CYAN, C_MAGENTA, C_YELLOW, C_BLACK };
    static const char *const names[8] = { "W", "R", "G", "B", "C", "M", "Y", "K" };
    uint32_t bar_h = fb->height / 12;           /* 80 px on 960 */
    uint32_t ramp_h = fb->height / 40;          /* 24 px on 960 */

    for (uint32_t i = 0; i < 8; i++) {
        uint32_t x0 = fb->width * i / 8, x1 = fb->width * (i + 1) / 8;
        fb_fill(fb, x0, 0, x1 - x0, bar_h, bars[i]);
        /* Letter in the opposite colour, so a swapped R/B shows as a mislabelled bar. */
        uint32_t ink = (i == 0 || i == 6 || i == 4) ? C_BLACK : C_WHITE;
        fb_text(fb, x0 + (x1 - x0) / 2 - 8, bar_h / 2 - 8, names[i], 2, ink, bars[i]);
    }

    for (uint32_t x = 0; x < fb->width; x++) {
        uint32_t v = x * 255 / (fb->width - 1);
        fb_fill(fb, x, bar_h, 1, ramp_h, RGB(v, v, v));
    }

    /* Frame: every edge pixel of the panel must be visible. */
    fb_fill(fb, 0, 0, fb->width, 2, C_ORANGE);
    fb_fill(fb, 0, fb->height - 2, fb->width, 2, C_ORANGE);
    fb_fill(fb, 0, 0, 2, fb->height, C_ORANGE);
    fb_fill(fb, fb->width - 2, 0, 2, fb->height, C_ORANGE);

    return bar_h + ramp_h + 4;
}
