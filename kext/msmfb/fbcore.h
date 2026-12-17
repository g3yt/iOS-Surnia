/*
 * MSM8916 framebuffer driver: the parts that do not touch the kernel
 * (portable C, host-tested in tests/host/test_fbcore.c).
 *
 * What QuartzCore sends: IOMobileFramebuffer.framework builds a 216-byte
 * swap record in user space (SwapBegin / SwapSetLayer / SwapEnd) and passes
 * it to the kernel as the structure input of selector 5. The layout here is
 * read from iOS 6.1.3's kern_SwapSetLayer (stores) and the kernel family's
 * swap_submit (loads):
 *
 *   0x00          swap id (from SwapBegin)
 *   0x04 + 4i     IOSurface id of layer i (0: layer set to "null")
 *   0x10 + 16i    source rect of layer i, int32 x, y, w, h (surface pixels)
 *   0x88 + 16i    destination rect of layer i, int32 x, y, w, h (display pixels)
 *   0xb8          bit i: layer i was set in this swap
 *   0xc8 + 4i     layer i transform: 0 none, 1 and 3 rotations (low 3 bits)
 *   0xd4          background colour, bytes R, G, B, A
 */
#ifndef MSMFB_FBCORE_H
#define MSMFB_FBCORE_H

#include <stdint.h>

#define FB_SWAP_RECORD_SIZE 216u
#define FB_LAYERS 3

struct fb_rect {
    int32_t x, y, w, h;
};

struct fb_swap {
    uint32_t swap_id;
    uint32_t set_mask;
    uint32_t surface[FB_LAYERS];
    struct fb_rect src[FB_LAYERS];
    struct fb_rect dst[FB_LAYERS];
    uint32_t transform[FB_LAYERS];
    uint8_t bg_r, bg_g, bg_b;
};

/* 0 on success, -1 if `len` is not a swap record. */
int fb_parse_swap(const void *rec, uint32_t len, struct fb_swap *out);

/*
 * The bottom layer: the lowest set layer with a surface. It is copied into
 * the frame; the layers above it are blended over it (fb_blend_row).
 * backboardd swaps two (run 62: layers 0 and 1, layer 0 black).
 * -1: no layer has a surface (the screen shows the background colour).
 */
int fb_base_layer(const struct fb_swap *s);
/* Set layers above `base` that have a surface, as a bit mask. */
uint32_t fb_extra_layers(const struct fb_swap *s, int base);

/*
 * Display geometry. The panel is what LK lit (540 x 960 on surnia).
 *
 * Tall (the default when the panel is 9:16, as surnia's is): QuartzCore
 * gets an iPhone 5's 640 x 1136 display, and the MDP's VIG0 pipe scales
 * the whole frame down to the panel (0.844 both ways; 9:16 and 640:1136
 * differ by 0.15%). Nothing is cropped (crop_x 0, shown_w = disp_w).
 *
 * Crop (tall == 0, or a panel that is not 9:16): iOS 6 lays out for a 2:3
 * screen, so the display reported to QuartzCore is as tall as the panel
 * and 2/3 as wide (640 x 960), and the panel shows its centre: the MDP
 * pipe fetches a panel-sized window starting crop_x pixels into each frame
 * (the centre rounded down to 16 pixels, keeping the fetch address 64-byte
 * aligned: 48 of the 100 extra columns go left on surnia). A panel that is
 * already that wide or wider, or one whose 2:3 width would not fit a flip
 * buffer (640 x 1136), is reported as it is.
 */
#define FB_TALL_W 640u
#define FB_TALL_H 1136u

struct fb_geom {
    uint32_t panel_w, panel_h;
    uint32_t disp_w, disp_h;
    uint32_t crop_x;
    uint32_t shown_w;         /* frame columns the panel shows, from crop_x */
    uint32_t stride;          /* bytes per row of a flip buffer */
    int scaled;               /* the frame is scaled to the panel (tall) */
};

/* 0, or -1 when the panel is larger than a flip buffer can hold. */
int fb_geom_init(struct fb_geom *g, uint32_t panel_w, uint32_t panel_h, int tall);

/*
 * MDP5 scaler phase step for `src` pixels onto `dst`: src/dst in the
 * 26-bit fixed point of SCALE_PHASE_STEP_X/Y, 1.0 = 1 << 21.
 */
#define FB_PHASE_SHIFT 21
uint32_t fb_phase_step(uint32_t src, uint32_t dst);

/* What the driver knows about an IOSurface (fields of the kernel object). */
struct fb_surface {
    uint32_t width, height, bytes_per_row, bytes_per_elem;
    uint32_t pixel_format;    /* FourCC */
    uint32_t offset;          /* first byte of the image in its memory */
    uint32_t length;          /* bytes in the surface's memory descriptor */
};

#define FB_FMT_BGRA 0x42475241u    /* 'BGRA': bytes B, G, R, A */
#define FB_FMT_ARGB 0x41524742u    /* 'ARGB': bytes A, R, G, B */

/* MDP SSPP SRC_UNPACK for a 4-byte format; 0 if the format is not one. */
uint32_t fb_unpack_for(uint32_t pixel_format);

/*
 * One copy of a surface rectangle into a flip buffer: `rows` rows of
 * `row_bytes`, read from src_off (+ src_pitch per row) of the surface's
 * memory and written at dst_off (+ dst_pitch per row) of the flip buffer.
 */
struct fb_copy {
    uint32_t src_off, src_pitch;
    uint32_t dst_off, dst_pitch;
    uint32_t row_bytes, rows;
    uint32_t unpack;
    int covers_display;       /* nothing of the frame is left to clear */
};

enum {
    FB_PLAN_OK = 0,
    FB_PLAN_FORMAT = -1,      /* not a 4-byte RGB format */
    FB_PLAN_RECT = -2,        /* source rect outside the surface */
    FB_PLAN_SCALE = -3,       /* source and destination sizes differ */
    FB_PLAN_EMPTY = -4,       /* nothing of the destination is on screen */
    FB_PLAN_BOUNDS = -5,      /* surface memory shorter than its geometry */
    FB_PLAN_PITCH = -6,       /* rows shorter than width x 4 bytes */
};

/*
 * Plans the copy of layer `src` -> `dst` of surface `sf` for display `g`.
 * The destination is clipped to the display (and the source with it);
 * scaling is not done by the CPU path, so sizes must match.
 */
int fb_plan_copy(const struct fb_geom *g, const struct fb_surface *sf,
                 const struct fb_rect *src, const struct fb_rect *dst, struct fb_copy *c);

/*
 * Blends `pixels` pixels of a layer row over a frame row, Porter-Duff
 * "source over" with premultiplied alpha (QuartzCore's surfaces are
 * premultiplied): out = src + dst * (255 - src alpha) / 255, each byte.
 * src_fmt and dst_fmt are FB_FMT_BGRA or FB_FMT_ARGB; between the two the
 * byte order is reversed (B G R A <-> A R G B).
 */
void fb_blend_row(uint8_t *dst, const uint8_t *src, uint32_t pixels, uint32_t src_fmt, uint32_t dst_fmt);

/* Bytes of a row that are not 0, every `step`-th pixel: a coarse "is
 * anything drawn here" for the layer log. */
uint32_t fb_count_lit(const uint8_t *row, uint32_t pixels, uint32_t step);

/* XRGB8888 pixel (bytes B, G, R, X) for the swap's background colour. */
uint32_t fb_bg_pixel(const struct fb_swap *s);

/* Physical address the MDP pipe fetches from for flip buffer `buf`. */
uint32_t fb_scanout_addr(const struct fb_geom *g, uint32_t buf);

/*
 * The IOKit asynchronous-completion message the family sends for vsync
 * (IOMobileFramebufferUserClient::sendAsyncResult in iOS 6.1.3, read from
 * the kernel): msgh_bits 0x13 (COPY_SEND), msgh_id 53, an
 * OSNotificationHeader with type 150 (kIOAsyncCompletionNotificationType),
 * the 8-word async reference, the result, then up to 16 argument words.
 * Builds it into `buf` (FB_ASYNC_MSG_MAX bytes) and returns its size.
 */
#define FB_ASYNC_MSG_MAX 132u
#define FB_ASYNC_REF_WORDS 8
uint32_t fb_async_msg(uint8_t *buf, uint32_t port, const uint32_t ref[FB_ASYNC_REF_WORDS],
                      uint32_t result, const uint32_t *args, uint32_t nargs);

/*
 * The vsync callback's six argument words (QuartzCore's
 * IOMFBServer::vsync_callback takes them as three 64-bit values): the
 * vsync count, the vsync time and the frame period, both in mach absolute
 * time units. QuartzCore renders for time + period.
 */
void fb_vsync_args(uint32_t args[6], uint64_t count, uint64_t when, uint64_t period);

#endif
