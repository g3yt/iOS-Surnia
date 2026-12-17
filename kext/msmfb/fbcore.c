/* MSM8916 framebuffer driver, portable part (see fbcore.h). */
#include "fbcore.h"
#include "fbmem.h"

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void rd_rect(const uint8_t *p, struct fb_rect *r)
{
    r->x = (int32_t)rd32(p);
    r->y = (int32_t)rd32(p + 4);
    r->w = (int32_t)rd32(p + 8);
    r->h = (int32_t)rd32(p + 12);
}

int fb_parse_swap(const void *rec, uint32_t len, struct fb_swap *out)
{
    const uint8_t *p = rec;
    if (!p || len != FB_SWAP_RECORD_SIZE)
        return -1;
    out->swap_id = rd32(p);
    out->set_mask = rd32(p + 0xb8) & ((1u << FB_LAYERS) - 1u);
    for (int i = 0; i < FB_LAYERS; i++) {
        out->surface[i] = rd32(p + 0x04 + 4 * i);
        rd_rect(p + 0x10 + 16 * i, &out->src[i]);
        rd_rect(p + 0x88 + 16 * i, &out->dst[i]);
        out->transform[i] = rd32(p + 0xc8 + 4 * i) & 7u;
    }
    out->bg_r = p[0xd4];
    out->bg_g = p[0xd5];
    out->bg_b = p[0xd6];
    return 0;
}

int fb_base_layer(const struct fb_swap *s)
{
    for (int i = 0; i < FB_LAYERS; i++)
        if ((s->set_mask & (1u << i)) && s->surface[i])
            return i;
    return -1;
}

uint32_t fb_extra_layers(const struct fb_swap *s, int base)
{
    uint32_t m = 0;
    for (int i = base + 1; base >= 0 && i < FB_LAYERS; i++)
        if ((s->set_mask & (1u << i)) && s->surface[i])
            m |= 1u << i;
    return m;
}

/* Whether w x h is 9:16 to within 1%: |16 w - 9 h| <= 9 h / 100. */
static int is_9_16(uint32_t w, uint32_t h)
{
    uint64_t a = 16ull * w, b = 9ull * h;
    uint64_t d = a > b ? a - b : b - a;
    return d * 100u <= b;
}

int fb_geom_init(struct fb_geom *g, uint32_t panel_w, uint32_t panel_h, int tall)
{
    if (!panel_w || !panel_h || panel_h > FB_MAX_H)
        return -1;
    if (panel_w > FB_MAX_W)
        return -1;
    g->panel_w = panel_w;
    g->panel_h = panel_h;
    /* Downscale only: the VIG scaler is set up for a smaller panel. */
    if (tall && is_9_16(panel_w, panel_h) && panel_w <= FB_TALL_W && panel_h <= FB_TALL_H &&
        FB_TALL_W <= FB_MAX_W && FB_TALL_H <= FB_MAX_H) {
        g->disp_w = FB_TALL_W;
        g->disp_h = FB_TALL_H;
        g->crop_x = 0;
        g->shown_w = FB_TALL_W;
        g->stride = FB_TALL_W * 4u;
        g->scaled = panel_w != FB_TALL_W || panel_h != FB_TALL_H;
        return 0;
    }
    uint32_t w = (panel_h * 2u / 3u) & ~1u;
    if (w < panel_w || w > FB_MAX_W)
        w = panel_w;
    g->disp_w = w;
    g->disp_h = panel_h;
    /* Rounded down to 16 pixels: the pipe's fetch address stays 64-byte aligned. */
    g->crop_x = ((w - panel_w) / 2u) & ~15u;
    g->shown_w = panel_w;
    g->stride = w * 4u;
    g->scaled = 0;
    return 0;
}

uint32_t fb_phase_step(uint32_t src, uint32_t dst)
{
    if (!dst)
        return 0;
    return (uint32_t)(((uint64_t)src << FB_PHASE_SHIFT) / dst);
}

uint32_t fb_unpack_for(uint32_t pixel_format)
{
    /* MDP SRC_UNPACK: element n (byte n of a pixel) -> component; the
     * component codes are G/Y 0, B/Cb 1, R/Cr 2, A 3 (mdp5 unpack). */
    switch (pixel_format) {
    case FB_FMT_BGRA:
        return 0x03020001u;     /* B, G, R, A: the shim's console format */
    case FB_FMT_ARGB:
        return 0x01000203u;     /* A, R, G, B */
    default:
        return 0;
    }
}

int fb_plan_copy(const struct fb_geom *g, const struct fb_surface *sf,
                 const struct fb_rect *src, const struct fb_rect *dst, struct fb_copy *c)
{
    /* The pixel format alone says 4 bytes a pixel. bytes_per_elem is not
     * checked: the surfaces backboardd swaps (run 61) are 'BGRA' with
     * IOSurfaceBytesPerElement 1, which IOSurface keeps as given (its own
     * default for 'BGRA' is 4, IOSurface::init 0x808bc29c). The row length
     * is what the copy depends on, checked here. */
    uint32_t unpack = fb_unpack_for(sf->pixel_format);
    if (!unpack)
        return FB_PLAN_FORMAT;
    if ((uint64_t)sf->bytes_per_row < (uint64_t)sf->width * 4u)
        return FB_PLAN_PITCH;
    if (src->x < 0 || src->y < 0 || src->w <= 0 || src->h <= 0 ||
        (int64_t)src->x + src->w > (int64_t)sf->width ||
        (int64_t)src->y + src->h > (int64_t)sf->height)
        return FB_PLAN_RECT;
    if (src->w != dst->w || src->h != dst->h)
        return FB_PLAN_SCALE;

    /* Clipped to what the panel shows, columns crop_x .. crop_x + shown_w
     * of the frame: the columns either side are never scanned out, so they
     * are neither read nor written (16% of a 640-wide frame when cropped). */
    int64_t vx0 = g->crop_x, vx1 = (int64_t)g->crop_x + g->shown_w;
    if (vx1 > (int64_t)g->disp_w)
        vx1 = g->disp_w;
    int64_t x0 = dst->x, y0 = dst->y;
    int64_t x1 = x0 + dst->w, y1 = y0 + dst->h;
    if (x0 < vx0) x0 = vx0;
    if (y0 < 0) y0 = 0;
    if (x1 > vx1) x1 = vx1;
    if (y1 > (int64_t)g->disp_h) y1 = g->disp_h;
    if (x1 <= x0 || y1 <= y0)
        return FB_PLAN_EMPTY;

    uint64_t sx = (uint64_t)(src->x + (x0 - dst->x));
    uint64_t sy = (uint64_t)(src->y + (y0 - dst->y));
    uint64_t row_bytes = (uint64_t)(x1 - x0) * 4u, rows = (uint64_t)(y1 - y0);
    uint64_t first = (uint64_t)sf->offset + sy * sf->bytes_per_row + sx * 4u;
    if (sf->bytes_per_row < row_bytes ||
        first + (rows - 1u) * sf->bytes_per_row + row_bytes > sf->length)
        return FB_PLAN_BOUNDS;

    c->src_off = (uint32_t)first;
    c->src_pitch = sf->bytes_per_row;
    c->dst_off = (uint32_t)y0 * g->stride + (uint32_t)x0 * 4u;
    c->dst_pitch = g->stride;
    c->row_bytes = (uint32_t)row_bytes;
    c->rows = (uint32_t)rows;
    c->unpack = unpack;
    c->covers_display = x0 == vx0 && y0 == 0 && x1 == vx1 && y1 == g->disp_h;
    return FB_PLAN_OK;
}

void fb_blend_row(uint8_t *dst, const uint8_t *src, uint32_t pixels, uint32_t src_fmt, uint32_t dst_fmt)
{
    int reverse = src_fmt != dst_fmt;
    uint32_t ai = dst_fmt == FB_FMT_ARGB ? 0u : 3u;   /* alpha byte, in the frame's order */
    for (uint32_t i = 0; i < pixels; i++, src += 4, dst += 4) {
        uint8_t p[4];
        for (int k = 0; k < 4; k++)
            p[k] = reverse ? src[3 - k] : src[k];
        uint32_t a = p[ai];
        if (a == 255u) {
            for (int k = 0; k < 4; k++)
                dst[k] = p[k];
        } else if (a || p[0] | p[1] | p[2] | p[3]) {
            /* a == 0 with colour: additive light (valid premultiplied). */
            for (int k = 0; k < 4; k++) {
                uint32_t v = p[k] + (dst[k] * (255u - a) + 127u) / 255u;
                dst[k] = (uint8_t)(v > 255u ? 255u : v);
            }
        }
    }
}

uint32_t fb_count_lit(const uint8_t *row, uint32_t pixels, uint32_t step)
{
    uint32_t n = 0;
    if (!step)
        step = 1;
    for (uint32_t i = 0; i < pixels; i += step)
        n += (row[4 * i] | row[4 * i + 1] | row[4 * i + 2]) != 0;
    return n;
}

uint32_t fb_bg_pixel(const struct fb_swap *s)
{
    return (uint32_t)s->bg_r << 16 | (uint32_t)s->bg_g << 8 | s->bg_b;
}

uint32_t fb_scanout_addr(const struct fb_geom *g, uint32_t buf)
{
    return buf + g->crop_x * 4u;
}

uint32_t fb_async_msg(uint8_t *buf, uint32_t port, const uint32_t ref[FB_ASYNC_REF_WORDS],
                      uint32_t result, const uint32_t *args, uint32_t nargs)
{
    if (nargs > 16)
        nargs = 16;
    uint32_t size = 68u + 4u * nargs;
    wr32(buf + 0, 0x13);              /* MACH_MSGH_BITS(COPY_SEND, 0) */
    wr32(buf + 4, size);
    wr32(buf + 8, port);              /* remote: the client's notification port */
    wr32(buf + 12, 0);                /* local */
    wr32(buf + 16, 0);                /* reserved */
    wr32(buf + 20, 53);               /* kOSNotificationMessageID */
    wr32(buf + 24, 4u + 4u * nargs);  /* OSNotificationHeader.size: result + args */
    wr32(buf + 28, 150);              /* kIOAsyncCompletionNotificationType */
    for (int i = 0; i < FB_ASYNC_REF_WORDS; i++)
        wr32(buf + 32 + 4 * i, ref[i]);
    wr32(buf + 64, result);
    for (uint32_t i = 0; i < nargs; i++)
        wr32(buf + 68 + 4 * i, args[i]);
    return size;
}

void fb_vsync_args(uint32_t args[6], uint64_t count, uint64_t when, uint64_t period)
{
    args[0] = (uint32_t)count;
    args[1] = (uint32_t)(count >> 32);
    args[2] = (uint32_t)when;
    args[3] = (uint32_t)(when >> 32);
    args[4] = (uint32_t)period;
    args[5] = (uint32_t)(period >> 32);
}
