/*
 * Host tests for the display driver's portable part (kext/msmfb/fbcore.c)
 * and the display memory layout shared with the shim (fbmem.h).
 * Run: make test
 */
#include <stdio.h>
#include <string.h>

#include "fbcore.h"
#include "fbmem.h"

static int failures, checks;
#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)
#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
        checks++;                                                              \
        if (_a != _b) {                                                        \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s == %#llx, want %#llx\n", __FILE__, __LINE__, #a, _a, _b); \
        }                                                                      \
    } while (0)

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_rect(uint8_t *p, int32_t x, int32_t y, int32_t w, int32_t h)
{
    put32(p, (uint32_t)x);
    put32(p + 4, (uint32_t)y);
    put32(p + 8, (uint32_t)w);
    put32(p + 12, (uint32_t)h);
}

/* A record as IOMobileFramebuffer.framework builds it for QuartzCore's
 * usual frame: layer 0 = a 640x960 surface, full screen. */
static void make_record(uint8_t *r, uint32_t surface)
{
    memset(r, 0, FB_SWAP_RECORD_SIZE);
    put32(r, 7);                                /* swap id */
    put32(r + 0x04, surface);
    put_rect(r + 0x10, 0, 0, 640, 960);         /* src */
    put_rect(r + 0x40, 1, 2, 3, 4);             /* not the destination: must be ignored */
    put_rect(r + 0x88, 0, 0, 640, 960);         /* dst */
    put32(r + 0xb8, 1);                         /* layer 0 set */
    put32(r + 0xc8, 0);
    r[0xd4] = 0x11;                             /* R */
    r[0xd5] = 0x22;                             /* G */
    r[0xd6] = 0x33;                             /* B */
    r[0xd7] = 0xff;
}

static void test_parse(void)
{
    uint8_t r[FB_SWAP_RECORD_SIZE];
    struct fb_swap s;
    make_record(r, 0x1234);
    CHECK_EQ(fb_parse_swap(r, sizeof(r), &s), 0);
    CHECK_EQ(s.swap_id, 7);
    CHECK_EQ(s.set_mask, 1);
    CHECK_EQ(s.surface[0], 0x1234);
    CHECK_EQ(s.src[0].w, 640);
    CHECK_EQ(s.dst[0].x, 0);
    CHECK_EQ(s.dst[0].h, 960);
    CHECK_EQ(fb_base_layer(&s), 0);
    CHECK_EQ(fb_extra_layers(&s, 0), 0);
    CHECK_EQ(fb_bg_pixel(&s), 0x112233);
    CHECK_EQ(fb_parse_swap(r, sizeof(r) - 1, &s), -1);
    CHECK_EQ(fb_parse_swap(NULL, sizeof(r), &s), -1);

    /* set_all_layers_to_null: every layer set, none with a surface. */
    put32(r + 0x04, 0);
    put32(r + 0xb8, 7);
    fb_parse_swap(r, sizeof(r), &s);
    CHECK_EQ(fb_base_layer(&s), -1);

    /* A video overlay on layer 1 above the UI. */
    put32(r + 0x04, 5);
    put32(r + 0x08, 6);
    put32(r + 0xb8, 3);
    put32(r + 0xcc, 0xfffffffb);                /* transform keeps its low 3 bits */
    fb_parse_swap(r, sizeof(r), &s);
    CHECK_EQ(fb_base_layer(&s), 0);
    CHECK_EQ(fb_extra_layers(&s, 0), 2);
    CHECK_EQ(s.transform[1], 3);
    /* Layer 0 not part of the swap: layer 1 is the base. */
    put32(r + 0xb8, 2);
    fb_parse_swap(r, sizeof(r), &s);
    CHECK_EQ(fb_base_layer(&s), 1);
    CHECK_EQ(fb_extra_layers(&s, 1), 0);
}

static void test_geom(void)
{
    struct fb_geom g;
    CHECK_EQ(fb_geom_init(&g, 540, 960, 0), 0);    /* surnia, cropped */
    CHECK_EQ(g.disp_w, 640);
    CHECK_EQ(g.disp_h, 960);
    CHECK_EQ(g.crop_x, 48);
    CHECK_EQ(g.shown_w, 540);
    CHECK_EQ(g.stride, 2560);
    CHECK(!g.scaled);
    CHECK(g.stride * g.disp_h <= FB_FLIP_SLOT);
    CHECK_EQ(fb_scanout_addr(&g, 0x83400000), 0x83400000 + 192);

    CHECK_EQ(fb_geom_init(&g, 640, 960, 0), 0);    /* already 2:3 */
    CHECK_EQ(g.disp_w, 640);
    CHECK_EQ(g.crop_x, 0);
    CHECK_EQ(fb_geom_init(&g, 640, 1136, 0), 0);   /* 2:3 would be 756 wide: as it is */
    CHECK_EQ(g.disp_w, 640);
    CHECK_EQ(g.disp_h, 1136);
    CHECK_EQ(g.crop_x, 0);
    CHECK_EQ(fb_geom_init(&g, 720, 1280, 0), -1);  /* larger than a flip buffer */
    CHECK_EQ(fb_geom_init(&g, 720, 1280, 1), -1);
    CHECK_EQ(fb_geom_init(&g, 0, 960, 1), -1);
    /* The largest display fits a slot. */
    CHECK((uint64_t)FB_MAX_W * FB_MAX_H * 4u <= FB_FLIP_SLOT);
}

static void test_geom_tall(void)
{
    struct fb_geom g;
    /* surnia: an iPhone 5 frame, scaled onto the panel, nothing cropped. */
    CHECK_EQ(fb_geom_init(&g, 540, 960, 1), 0);
    CHECK_EQ(g.disp_w, 640);
    CHECK_EQ(g.disp_h, 1136);
    CHECK_EQ(g.crop_x, 0);
    CHECK_EQ(g.shown_w, 640);
    CHECK_EQ(g.stride, 2560);
    CHECK(g.scaled);
    CHECK(g.stride * g.disp_h <= FB_FLIP_SLOT);
    CHECK_EQ(fb_scanout_addr(&g, 0x83400000), 0x83400000);
    /* A 640x1136 panel needs no scaling. */
    CHECK_EQ(fb_geom_init(&g, 640, 1136, 1), 0);
    CHECK_EQ(g.disp_h, 1136);
    CHECK(!g.scaled);
    /* Not 9:16 (a 2:3 panel, a 3:4 one): cropped as before. */
    CHECK_EQ(fb_geom_init(&g, 640, 960, 1), 0);
    CHECK_EQ(g.disp_h, 960);
    CHECK(!g.scaled);
    CHECK_EQ(fb_geom_init(&g, 480, 640, 1), 0);
    CHECK(!g.scaled);
    /* 9:16 within 1%: 540x958 is, 540x900 is not. */
    CHECK_EQ(fb_geom_init(&g, 540, 958, 1), 0);
    CHECK(g.scaled);
    CHECK_EQ(fb_geom_init(&g, 540, 900, 1), 0);
    CHECK(!g.scaled);

    /* Scaler steps, 1.0 = 1 << 21: 640/540 and 1136/960. */
    CHECK_EQ(fb_phase_step(640, 540), 2485513u);    /* 1.18519 */
    CHECK_EQ(fb_phase_step(1136, 960), 2481629u);   /* 1.18333 */
    CHECK_EQ(fb_phase_step(540, 540), 1u << 21);
    CHECK_EQ(fb_phase_step(1, 0), 0);

    /* The full frame is copied in one piece. */
    struct fb_surface sf = { 640, 1136, 2560, 4, FB_FMT_BGRA, 0, 2560u * 1136u };
    struct fb_rect full = { 0, 0, 640, 1136 };
    struct fb_copy c;
    fb_geom_init(&g, 540, 960, 1);
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_OK);
    CHECK_EQ(c.src_off, 0);
    CHECK_EQ(c.dst_off, 0);
    CHECK_EQ(c.row_bytes, 640u * 4);
    CHECK_EQ(c.rows, 1136);
    CHECK(c.covers_display);
}

static void test_plan(void)
{
    struct fb_geom g;
    fb_geom_init(&g, 540, 960, 0);
    struct fb_surface sf = { 640, 960, 2560, 4, FB_FMT_BGRA, 0, 2560u * 960u };
    struct fb_rect full = { 0, 0, 640, 960 };
    struct fb_copy c;

    /* Only the columns the panel shows (48..587) are copied. */
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_OK);
    CHECK_EQ(c.src_off, 48u * 4);
    CHECK_EQ(c.dst_off, 48u * 4);
    CHECK_EQ(c.row_bytes, 540u * 4);
    CHECK_EQ(c.rows, 960);
    CHECK_EQ(c.src_pitch, c.dst_pitch);
    CHECK_EQ(c.unpack, 0x03020001);
    CHECK(c.covers_display);

    /* Padded rows: the copy goes row by row. */
    sf.bytes_per_row = 2624;
    sf.length = 2624u * 960u;
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_OK);
    CHECK_EQ(c.src_pitch, 2624);
    CHECK_EQ(c.dst_pitch, 2560);

    /* A layer hanging off the top-left corner is clipped with its source. */
    struct fb_rect src = { 10, 20, 100, 50 }, dst = { -30, -5, 100, 50 };
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &dst, &c), FB_PLAN_OK);
    CHECK_EQ(c.src_off, 25u * 2624 + (10u + 78u) * 4);   /* frame column 48 = layer column 78 */
    CHECK_EQ(c.dst_off, 48u * 4);
    CHECK_EQ(c.row_bytes, 22u * 4);
    CHECK_EQ(c.rows, 45);
    CHECK(!c.covers_display);

    /* Off the bottom-right edge. */
    dst = (struct fb_rect){ 550, 950, 100, 50 };
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &dst, &c), FB_PLAN_OK);
    CHECK_EQ(c.row_bytes, 38u * 4);                       /* to column 588 */
    CHECK_EQ(c.rows, 10);
    CHECK_EQ(c.dst_off, 950u * 2560 + 550u * 4);
    /* Entirely in the columns the panel does not show. */
    dst = (struct fb_rect){ 600, 0, 100, 50 };
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &dst, &c), FB_PLAN_EMPTY);
    dst = (struct fb_rect){ -52, 0, 100, 50 };
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &dst, &c), FB_PLAN_EMPTY);

    dst = (struct fb_rect){ 700, 0, 100, 50 };
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &dst, &c), FB_PLAN_EMPTY);
    dst = (struct fb_rect){ 0, 0, 200, 50 };
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &dst, &c), FB_PLAN_SCALE);
    src = (struct fb_rect){ 600, 0, 100, 50 };
    dst = src;
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &dst, &c), FB_PLAN_RECT);
    src = (struct fb_rect){ -1, 0, 10, 10 };
    CHECK_EQ(fb_plan_copy(&g, &sf, &src, &src, &c), FB_PLAN_RECT);

    /* Memory shorter than width x height x bpr, and an offset image. */
    sf.length = 2624u * 959u;
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_BOUNDS);
    sf.length = 2624u * 960u + 64u;
    sf.offset = 64;
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_OK);
    CHECK_EQ(c.src_off, 64u + 48u * 4);
    /* Only the shown columns are read: memory need reach just past column 587 of the last row. */
    sf.offset = 336;                            /* last byte read = last byte of memory */
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_OK);
    sf.offset = 337;
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_BOUNDS);
    sf.offset = 0;

    /* Formats. */
    sf.pixel_format = FB_FMT_ARGB;
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_OK);
    CHECK_EQ(c.unpack, 0x01000203);
    sf.pixel_format = 0x4c353635;   /* 'L565' */
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_FORMAT);
    sf.pixel_format = FB_FMT_BGRA;
    sf.bytes_per_elem = 1;                      /* as backboardd's surfaces have it (run 61) */
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_OK);
    sf.bytes_per_elem = 4;
    uint32_t bpr = sf.bytes_per_row;
    sf.bytes_per_row = sf.width * 4u - 1u;      /* a 1-byte-a-pixel surface named 'BGRA' */
    CHECK_EQ(fb_plan_copy(&g, &sf, &full, &full, &c), FB_PLAN_PITCH);
    sf.bytes_per_row = bpr;
}

static void test_async_msg(void)
{
    uint8_t m[FB_ASYNC_MSG_MAX];
    uint32_t ref[FB_ASYNC_REF_WORDS] = { 0xc0de0000, 0x34fcdf3d, 0x00abcdef, 0, 0, 0, 0, 0 };
    uint32_t args[6];
    fb_vsync_args(args, 0x100000005ull, 0x0000000a12345678ull, 400000);
    CHECK_EQ(args[0], 5);
    CHECK_EQ(args[1], 1);
    CHECK_EQ(args[2], 0x12345678);
    CHECK_EQ(args[3], 0xa);
    CHECK_EQ(args[4], 400000);
    CHECK_EQ(args[5], 0);

    uint32_t n = fb_async_msg(m, 0xc0de0000, ref, 0, args, 6);
    /* The family's sendAsyncResult: 132 - (16 - n) * 4 bytes. */
    CHECK_EQ(n, 132 - (16 - 6) * 4);
    CHECK_EQ(get32(m + 0), 0x13);
    CHECK_EQ(get32(m + 4), n);
    CHECK_EQ(get32(m + 8), 0xc0de0000);
    CHECK_EQ(get32(m + 20), 53);
    CHECK_EQ(get32(m + 24), 4 + 4 * 6);
    CHECK_EQ(get32(m + 28), 150);
    CHECK_EQ(get32(m + 36), 0x34fcdf3d);        /* kIOAsyncCalloutFuncIndex */
    CHECK_EQ(get32(m + 40), 0x00abcdef);        /* kIOAsyncCalloutRefconIndex */
    CHECK_EQ(get32(m + 64), 0);
    CHECK_EQ(get32(m + 68), 5);
    CHECK_EQ(get32(m + 84), 400000);
    uint32_t many[40] = { 0 };
    CHECK_EQ(fb_async_msg(m, 1, ref, 0, many, 40), FB_ASYNC_MSG_MAX);
}

static void test_fbmem(void)
{
    /* surnia: LK's splash at 0x83000000 (540x960x3), the console 1 MiB up. */
    uint32_t console = 0x83200000, bytes = 540u * 4u * 960u;
    CHECK_EQ(fbmem_flip_base(console, bytes), 0x83400000);
    CHECK_EQ(fbmem_vram_base(console, bytes), 0x83400000 + 2 * FB_FLIP_SLOT);
    CHECK_EQ(fbmem_flip_from_vram(fbmem_vram_base(console, bytes)), 0x83400000);
    /* All of it inside cont_splash (0x83000000 + 20 MiB), /vram >= 8 MiB. */
    CHECK(0x84400000u - fbmem_vram_base(console, bytes) >= 8u << 20);
    CHECK_EQ(fbmem_flip_base(0x83300000, 0), 0x83300000);
}

static void test_blend(void)
{
    /* Frame BGRA, opaque grey 0x80. */
    uint8_t f[4 * 4];
    for (int i = 0; i < 16; i++)
        f[i] = 0x80;
    const uint8_t s[4 * 4] = {
        0x10, 0x20, 0x30, 0xff,     /* opaque: replaces */
        0x00, 0x00, 0x00, 0x00,     /* transparent: keeps */
        0x40, 0x00, 0x00, 0x80,     /* half: 0x40 + 0x80 * 127/255 */
        0x00, 0x00, 0x00, 0xff,     /* opaque black */
    };
    fb_blend_row(f, s, 4, FB_FMT_BGRA, FB_FMT_BGRA);
    CHECK_EQ(f[0], 0x10); CHECK_EQ(f[2], 0x30); CHECK_EQ(f[3], 0xff);
    CHECK_EQ(f[4], 0x80); CHECK_EQ(f[7], 0x80);
    CHECK_EQ(f[8], 0x40 + 0x40); CHECK_EQ(f[9], 0x40); CHECK_EQ(f[11], 0x80 + 0x40);
    CHECK_EQ(f[12], 0); CHECK_EQ(f[15], 0xff);

    /* ARGB source over a BGRA frame: bytes reversed. */
    uint8_t g[4] = { 0, 0, 0, 0 };
    const uint8_t a[4] = { 0xff, 0x11, 0x22, 0x33 };   /* A R G B */
    fb_blend_row(g, a, 1, FB_FMT_ARGB, FB_FMT_BGRA);
    CHECK_EQ(g[0], 0x33); CHECK_EQ(g[1], 0x22); CHECK_EQ(g[2], 0x11); CHECK_EQ(g[3], 0xff);
    /* ARGB frame: alpha is byte 0. */
    uint8_t h[4] = { 0xff, 0x80, 0x80, 0x80 };
    const uint8_t t[4] = { 0x00, 0x00, 0x00, 0x00 };
    fb_blend_row(h, t, 1, FB_FMT_ARGB, FB_FMT_ARGB);
    CHECK_EQ(h[1], 0x80);

    const uint8_t row[4 * 4] = { 0, 0, 0, 0xff, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9, 0 };
    CHECK_EQ(fb_count_lit(row, 4, 1), 2);
    CHECK_EQ(fb_count_lit(row, 4, 2), 0);
    CHECK_EQ(fb_count_lit(row, 4, 0), 2);
}

int main(void)
{
    test_parse();
    test_blend();
    test_geom();
    test_geom_tall();
    test_plan();
    test_async_msg();
    test_fbmem();
    printf("fbcore tests: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
