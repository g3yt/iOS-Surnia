/*
 * AppleCLCD for the Moto E 2015 LTE (MSM8916 MDP5): the display service
 * iOS 6's QuartzCore talks to.
 *
 * QuartzCore (backboardd's render server) renders every frame on the CPU
 * (CA::OGL::SWContext: no PowerVR driver, so EAGLServer::renderer() fails
 * and the software path takes over) into an IOSurface, and hands that
 * surface to this driver through IOMobileFramebuffer's swap calls. Each
 * swap is copied into one of two flip buffers in cont_splash memory
 * (shim/include/fbmem.h) and the MDP pipe LK lit is pointed at it; the
 * change lands at the next frame. The other buffer is not written until
 * the panel has moved on to the new one (the INTF frame counter, or one
 * frame time where the counter does not run).
 *
 * Vsync notifications drive QuartzCore's rendering (IOMFBServer::
 * vsync_callback -> render_for_time), so while any client has them on, a
 * timer sends one per frame period with the frame count, time and period.
 *
 * Not done here (TODO, each with its next step):
 *  - Layers 1 and 2 (video overlays): stage them on the MDP's RGB1/VIG0
 *    pipes on mixer 0 (CTL0 LAYER0 stage bits, mdp_pick.c stage_shift)
 *    instead of logging them once and leaving them out.
 *  - Scaled layers: a swap whose source and destination sizes differ is
 *    refused. (The whole frame is scaled: in tall mode VIG0 shrinks iOS's
 *    640 x 1136 frame onto the panel, mdp_vig_switch.)
 *  - Vsync from the MDP interrupt (MDSS IRQ 72 on msm8916) instead of a
 *    timer: needs this kernel's interrupt controller to deliver GIC SPIs
 *    to an IOInterruptEventSource.
 *  - Panel power (RequestPowerChange 0): the panel's DSI off sequence; the
 *    backlight already follows it (bl.c).
 */
#include "msmfb.h"
#include "fbmem.h"
#include "soc.h"

#define FRAME_NS       16666667ull               /* LK runs the panel at 60 Hz */

enum {
    WARN_SCALE = 1u << 1, WARN_FORMAT = 1u << 2, WARN_TRANSFORM = 1u << 3,
    WARN_NOSURF = 1u << 4, WARN_RECT = 1u << 5, WARN_BOUNDS = 1u << 6, WARN_ROOT = 1u << 7,
    WARN_FULL = 1u << 8, WARN_PITCH = 1u << 9,
    WARN_MAP = 1u << 10,
};

static void warn_once(struct fbdev *d, uint32_t bit, const char *msg, uint32_t a, uint32_t b)
{
    if (d->warned & bit)
        return;
    d->warned |= bit;
    IOLog("msmfb: %s (%u, %u)\n", msg, a, b);
}

/* ---- frame counting ---- */

static uint32_t intf_frame_count(void)
{
    return msm_readl(MDP_INTF1 + MDP_INTF_FRAME_COUNT);
}

/* Widens the 32-bit counter (caller holds d->lock or is single-threaded). */
static uint64_t frames_now(struct fbdev *d)
{
    if (!d->hw_frames)
        return d->frames;
    uint32_t v = intf_frame_count();
    d->frames += (uint32_t)(v - d->frame_lo);
    d->frame_lo = v;
    return d->frames;
}

static void probe_frame_counter(struct fbdev *d)
{
    if (!d->so.timing_engine_on || d->so.cmd_mode)
        return;
    msm_writel(msm_readl(MDP_INTF1 + MDP_INTF_FRAME_LINE_COUNT_EN) | 1u,
               MDP_INTF1 + MDP_INTF_FRAME_LINE_COUNT_EN);
    uint32_t a = intf_frame_count();
    IOSleep(50);
    uint32_t b = intf_frame_count();
    /* About 3 frames in 50 ms; anything from 1 to 10 is a live counter. */
    d->hw_frames = (uint32_t)(b - a) >= 1 && (uint32_t)(b - a) <= 10;
    d->frame_lo = b;
}

/*
 * Waits until buffer `buf` is no longer on screen: the panel finished the
 * frame in which the flip away from it was written.
 */
static void wait_released(struct fbdev *d, int buf)
{
    if (buf != d->front && d->front >= 0) {
        if (d->hw_frames) {
            for (int i = 0; i < 40 && intf_frame_count() == d->flip_frame; i++)
                IOSleep(1);
        } else {
            uint64_t due = d->flip_time + d->period;
            for (int i = 0; i < 40 && mach_absolute_time() < due; i++)
                IOSleep(1);
        }
    }
}

/* ---- flips ---- */

static void fill32(uint8_t *dst, uint32_t word, uint32_t bytes)
{
    volatile uint32_t *p = (volatile uint32_t *)dst;
    for (uint32_t i = 0; i < bytes / 4u; i++)
        p[i] = word;
}

static void flip_to(struct fbdev *d, int buf, uint32_t unpack)
{
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t addr = fb_scanout_addr(&d->g, d->flip_phys[buf]);
    if (d->vig_pending) {
        /* The first iOS frame: the scaled pipe replaces LK's, which kept
         * the kernel console on screen until now. */
        d->vig_pending = 0;
        uint32_t sx = 0, sy = 0, w = d->g.panel_w, h = d->g.panel_h;
        if (!d->vig_noscale) {
            sx = fb_phase_step(d->g.disp_w, w);
            sy = fb_phase_step(d->g.disp_h, h);
            w = d->g.disp_w;
            h = d->g.disp_h;
        }
        mdp_vig_switch(&d->so, &d->vig, addr, d->g.stride, unpack, w, h, sx, sy);
        IOLog("msmfb: VIG0 on, %ux%u (%x %x)\n", w, h, sx, sy);
    } else {
        mdp_retarget(&d->so, addr, d->g.stride, unpack);
    }
    d->flip_frame = d->hw_frames ? intf_frame_count() : 0;
    d->flip_time = mach_absolute_time();
    d->front = buf;
}

static void *surface_root(struct fbdev *d)
{
    if (!d->surface_root) {
        struct mach_timespec t = { 5, 0 };
        d->surface_root = IOService_waitForService(IOService_nameMatching("IOCoreSurfaceRoot", 0), &t);
        if (!d->surface_root)
            warn_once(d, WARN_ROOT, "IOCoreSurfaceRoot did not appear", 5, 0);
    }
    return d->surface_root;
}

static uint32_t rd_u32(const void *obj, uint32_t off)
{
    return *(const uint32_t *)((const uint8_t *)obj + off);
}

/* One row of a layer, for blending (FB_MAX_W pixels); used under swap_lock. */
static uint8_t *layer_row; /* 2 rows of FB_MAX_W * 4 bytes, kmod_alloc in fb_meta_init */
/* Swaps each layer slot has been in, for log_layer. */
static uint32_t layer_swaps[FB_LAYERS];

enum { LAYER_COPY, LAYER_BLEND };

/* The surfaces the GPU draws straight into flip buffers 0 and 1 (see
 * fb_scanout_claim). */
static uint32_t scan_surface[2];
/* The last two different surfaces swapped as the bottom layer: the screen.
 * Only they may take a flip buffer that is in use. The engine guessed from its drawing order, and
 * gave a flip buffer to pictures the compositor draws off screen (run of
 * 2026-12-22: tearing and errors everywhere from then on). */
static uint32_t swapped[2];

static int scan_index(uint32_t surface_id)
{
    return !surface_id ? -1 : surface_id == scan_surface[0] ? 0 : surface_id == scan_surface[1] ? 1 : -1;
}

/* The buffer for a frame this driver puts together. While surfaces are
 * claimed, flip buffers 0 and 1 hold the compositor's own frames, which it
 * redraws only in part: mixing there left garbage on screen, also after the
 * app that needed it was gone. */
static int next_buf(const struct fbdev *d)
{
    if (d->flip_va[2] && (scan_surface[0] | scan_surface[1]))
        return d->front == 2 ? 3 : 2;
    return d->front == 0 ? 1 : 0;
}

/*
 * Where a layer's pixels are read from. A surface whose client asked for an
 * uncached or write-combined mapping (IOSurfaceCacheMode) is written by
 * user space around the data cache, so the kernel's cached view of its
 * pages (readBytes) can hold stale lines: it is read through a kernel
 * mapping with the same cache mode instead. Cached surfaces are read with
 * readBytes.
 */
struct layer_src {
    void *md;
    void *map;                /* IOMemoryMap, or 0 */
    const uint8_t *va;        /* its address (offset 0 of the descriptor) */
};

/*
 * Kernel mappings of uncached surfaces, kept from swap to swap: mapping a
 * 640x960 surface means entering and later removing 600 page-table entries
 * (and a TLB flush), every frame, for the few surfaces CoreAnimation swaps
 * in turn. A mapping holds its memory descriptor, so an entry stays valid
 * after the surface is freed; the least recently used is dropped when a
 * new surface needs room (at most MAP_CACHE surfaces' memory kept alive).
 * Used under swap_lock.
 */
#define MAP_CACHE 4
static struct {
    void *md, *map;
    const uint8_t *va;
    uint32_t cache, used;
} maps[MAP_CACHE];
static uint32_t map_clock;

static const uint8_t *map_surface(void *md, uint32_t cache, void **map_out)
{
    unsigned victim = 0;
    map_clock++;
    for (unsigned i = 0; i < MAP_CACHE; i++) {
        if (maps[i].map && maps[i].md == md && maps[i].cache == cache) {
            maps[i].used = map_clock;
            *map_out = maps[i].map;
            return maps[i].va;
        }
        if (!maps[i].map || (maps[victim].map && maps[i].used < maps[victim].used))
            victim = i;
    }
    void *map = IOMemoryDescriptor_map(md, cache);
    if (!map)
        return 0;
    if (maps[victim].map)
        os_release(maps[victim].map);
    maps[victim].md = md;
    maps[victim].map = map;
    maps[victim].va = (const uint8_t *)IOMemoryMap_getVirtualAddress(map);
    maps[victim].cache = cache;
    maps[victim].used = map_clock;
    *map_out = map;
    return maps[victim].va;
}

static void maps_drop(void)
{
    for (unsigned i = 0; i < MAP_CACHE; i++) {
        if (maps[i].map)
            os_release(maps[i].map);
        maps[i].map = 0;
        maps[i].md = 0;
    }
}

/* What swaps cost, logged every SWAP_STATS swaps (up to 30 times): time
 * spent waiting for the buffer to leave the screen, and copying layers. */
#define SWAP_STATS 100u
static struct {
    uint32_t n, logs;
    uint64_t wait, copy, copy_max;
} st;

static uint32_t abs_us(uint64_t abs)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(abs, &ns);
    return (uint32_t)(ns / 1000u);
}

static uint32_t scan_flips, scan_deferred;     /* scan-out swaps; of them, flipped after the GPU finished */

static void swap_stats(uint64_t wait, uint64_t copy)
{
    st.wait += wait;
    st.copy += copy;
    if (copy > st.copy_max)
        st.copy_max = copy;
    if (++st.n < SWAP_STATS)
        return;
    if (st.logs < 30) {
        IOLog("msmfb: last %u swaps: copy %u us average, %u us longest; waited %u us average for a buffer; "
              "%u scanned out (%u flipped later, when the GPU was done)\n",
              st.n, abs_us(st.copy) / st.n, abs_us(st.copy_max), abs_us(st.wait) / st.n, scan_flips, scan_deferred);
        scan_flips = scan_deferred = 0;
        st.logs++;
    }
    st.n = 0;
    st.wait = st.copy = st.copy_max = 0;
}

/* The kernel's memcpy (10B329, ARM code): 32 bytes a load. This kext's own
 * memcpy goes byte by byte, ~90 ns each on uncached memory: ~220 ms for an
 * app's 640x960 GL frame (GL Demo: 4 fps). */
#define K_MEMCPY ((void *(*)(void *, const void *, size_t))0x80087c6cu)

static void src_read(const struct layer_src *s, uint32_t off, void *dst, uint32_t len)
{
    if (s->va)
        K_MEMCPY(dst, s->va + off, len);
    else
        IOMemoryDescriptor_readBytes(s->md, off, dst, len);
}

/*
 * Logs a layer at its swaps 1, 2, 3, 10, 60, 600 and 3600: its surface, size,
 * format and cache mode, where it goes, and how much of it is drawn
 * (non-black pixels in a sample: every 32nd pixel of every 64th row), so a
 * post-mortem shows whether, when and in which layer iOS draws.
 */
static void log_layer(struct fbdev *d, int layer, uint32_t surface_id, const struct fb_surface *sf,
                      uint32_t cache, const struct fb_copy *c, const struct layer_src *src)
{
    uint32_t n = ++layer_swaps[layer];
    if (n > 3 && n != 10 && n != 60 && n != 600 && n != 3600)
        return;
    uint32_t lit = 0, seen = 0;
    for (uint32_t y = 0; y < c->rows; y += 64) {
        src_read(src, c->src_off + y * c->src_pitch, layer_row, c->row_bytes);
        lit += fb_count_lit(layer_row, c->row_bytes / 4u, 32);
        seen += (c->row_bytes / 4u + 31u) / 32u;
    }
    IOLog("msmfb: layer %d swap %u: surface %u %ux%u '%c%c%c%c' cache %x, to %ux%u at %u,%u; %u of %u sampled pixels lit\n",
          layer, n, surface_id, sf->width, sf->height, (char)(sf->pixel_format >> 24),
          (char)(sf->pixel_format >> 16), (char)(sf->pixel_format >> 8), (char)sf->pixel_format, cache,
          c->row_bytes / 4u, c->rows, c->dst_off % d->g.stride / 4u, c->dst_off / d->g.stride, lit, seen);
}

/*
 * Puts one surface layer into flip buffer `buf`: LAYER_COPY replaces the
 * frame (clearing what the layer does not cover to `bg`) and sets *unpack
 * and *fmt from the surface; LAYER_BLEND draws it over what is there, in
 * the frame's format *fmt. Returns kIOReturnSuccess, or an error with the
 * layer left out.
 */
static IOReturn put_layer(struct fbdev *d, int buf, int layer, int mode, uint32_t surface_id,
                          const struct fb_rect *src, const struct fb_rect *dst, uint32_t bg, uint32_t *unpack,
                          uint32_t *fmt)
{
    void *root = surface_root(d);
    if (!root)
        return kIOReturnNotReady;
    void *surf = VCALL(root, VT_SURFROOT_LOOKUP, void *(*)(void *, uint32_t, task_t))(
        root, surface_id, current_task());
    if (!surf) {
        warn_once(d, WARN_NOSURF, "swap names a surface the caller does not have", surface_id, 0);
        return kIOReturnBadArgument;
    }
    void *md = VCALL(surf, VT_SURF_GETMD, void *(*)(void *, void *))(surf, 0);
    struct fb_surface sf = {
        .width = rd_u32(surf, IOSURF_WIDTH),
        .height = rd_u32(surf, IOSURF_HEIGHT),
        .bytes_per_row = rd_u32(surf, IOSURF_BPR),
        .bytes_per_elem = *(const uint16_t *)((const uint8_t *)surf + IOSURF_BPE),
        .pixel_format = rd_u32(surf, IOSURF_PIXFMT),
        .offset = rd_u32(surf, IOSURF_OFFSET),
        .length = md ? VCALL(md, VT_MD_GETLENGTH, uint32_t (*)(void *))(md) : 0,
    };
    struct fb_rect whole = { 0, 0, (int32_t)sf.width, (int32_t)sf.height };
    struct fb_rect at = { 0, 0, (int32_t)sf.width, (int32_t)sf.height };
    struct fb_copy c;
    int r = md ? fb_plan_copy(&d->g, &sf, src ? src : &whole, dst ? dst : &at, &c) : FB_PLAN_BOUNDS;
    if (r != FB_PLAN_OK) {
        static const uint32_t bits[] = { 0, WARN_FORMAT, WARN_RECT, WARN_SCALE, WARN_RECT, WARN_BOUNDS,
                                         WARN_PITCH };
        static const char *const why[] = {
            "", "surface format is not 4-byte BGRA/ARGB (format, bytes per element)",
            "source rect outside the surface (w, h)", "scaled layer, not supported (w, h)",
            "layer entirely off screen (w, h)", "surface memory shorter than its geometry (length, bpr)",
            "surface rows shorter than width x 4 (width, bpr)",
        };
        uint32_t a = r == FB_PLAN_FORMAT ? sf.pixel_format : r == FB_PLAN_BOUNDS ? sf.length : sf.width;
        uint32_t b = r == FB_PLAN_FORMAT ? sf.bytes_per_elem
                   : r == FB_PLAN_BOUNDS || r == FB_PLAN_PITCH ? sf.bytes_per_row : sf.height;
        warn_once(d, bits[-r], why[-r], a, b);
        os_release(surf);
        if (r != FB_PLAN_EMPTY)
            return kIOReturnBadArgument;
        if (mode == LAYER_COPY)
            fill32(d->flip_va[buf], bg, d->g.stride * d->g.disp_h);
        return kIOReturnSuccess;
    }

    uint8_t *va = d->flip_va[buf];
    IOReturn pr = VCALL(md, VT_MD_PREPARE, IOReturn (*)(void *, uint32_t))(md, kIODirectionOut);
    if (pr != kIOReturnSuccess) {
        os_release(surf);
        return pr;
    }
    /* An uncached or write-combined surface is read through a cached kernel
     * mapping whose lines are cleaned and invalidated first: the writer's
     * stores went around the cache, and reading through an uncached mapping
     * took ~450 ms per 640x1136 frame (run C5: backboardd's GPU frames are
     * write-combined). The kernel never writes through this mapping, so the
     * clean is a no-op and nothing stale can be read. */
    uint32_t cache = rd_u32(surf, IOSURF_CACHEMODE) & 0x700u;
    struct layer_src in = { md, 0, 0 };
    int k = scan_index(surface_id);
    if (k >= 0) {   /* its pixels are in its flip buffer, not in the surface */
        in.va = d->flip_va[k];
    } else if (cache) {
        in.va = map_surface(md, 0, &in.map);
        if (!in.va)
            warn_once(d, WARN_MAP, "cannot map an uncached surface; read cached (surface, cache mode)",
                      surface_id, cache);
        else if (c.rows)
            flush_dcache((uint32_t)(uintptr_t)(in.va + c.src_off), (c.rows - 1u) * c.src_pitch + c.row_bytes, 0);
    }
    log_layer(d, layer, surface_id, &sf, cache, &c, &in);
    if (mode == LAYER_COPY) {
        if (!c.covers_display)
            fill32(va, bg, d->g.stride * d->g.disp_h);
        if (c.src_pitch == c.dst_pitch && c.row_bytes == c.dst_pitch) {
            src_read(&in, c.src_off, va + c.dst_off, c.row_bytes * c.rows);
        } else {
            for (uint32_t y = 0; y < c.rows; y++)
                src_read(&in, c.src_off + y * c.src_pitch, va + c.dst_off + y * c.dst_pitch, c.row_bytes);
        }
        *unpack = c.unpack;
        *fmt = sf.pixel_format;
    } else {
        for (uint32_t y = 0; y < c.rows; y++) {
            /* Blended in cached memory: the frame is write-combined, slow
             * to read a byte at a time. */
            uint8_t *row = layer_row + FB_MAX_W * 4u, *to = va + c.dst_off + y * c.dst_pitch;
            src_read(&in, c.src_off + y * c.src_pitch, layer_row, c.row_bytes);
            K_MEMCPY(row, to, c.row_bytes);
            fb_blend_row(row, layer_row, c.row_bytes / 4u, sf.pixel_format, *fmt);
            K_MEMCPY(to, row, c.row_bytes);
        }
    }
    VCALL(md, VT_MD_COMPLETE, IOReturn (*)(void *, uint32_t))(md, kIODirectionOut);
    os_release(surf);
    return kIOReturnSuccess;
}

/*
 * GPU scan-out (GPU plan step 5): the GL engine renders backboardd's two
 * display surfaces straight into the flip buffers (msmaudio's
 * MSMGPU_SEL_GEM_SCANOUT claims one per surface), so a swap of a claimed
 * surface is only a flip: no copy, which took ~450 ms a frame for the GPU's
 * write-combined surfaces (runs C5, C6). Claims end when the GPU client that
 * made them closes (fb_scanout_release).
 */
static struct fbdev *scan_dev;
/* Pipelined frames (run C19): the engine submits a frame without waiting
 * for the GPU and gives its fence here; the swap flips once the fence has
 * retired (at once, or from the vsync timer or the next wait). */
static uint32_t scan_fence[2];
static int (*scan_retired)(uint32_t);
static int scan_pend;           /* 1 + the buffer whose flip waits for its fence */


static int scan_ready(int k)
{
    return !scan_retired || !scan_fence[k] || scan_retired(scan_fence[k]);
}

/* Under swap_lock. */
static void scan_flip_pending(struct fbdev *d)
{
    if (scan_pend && scan_ready(scan_pend - 1)) {
        flip_to(d, scan_pend - 1, MDP_UNPACK_XRGB8888);
        scan_pend = 0;
    }
}

/* msmaudio: buffer k's frame was submitted up to GPU fence seq. */
void fb_scanout_fence(uint32_t k, uint32_t seq, int (*retired)(uint32_t))
{
    scan_retired = retired;
    scan_fence[k & 1u] = seq;
}

/* msmaudio, before a frame into buffer k is submitted: the previous frame's
 * flip done, and k off the screen (up to ~50 ms, then on regardless). */
void fb_scanout_wait(uint32_t k)
{
    struct fbdev *d = scan_dev;
    if (!d)
        return;
    for (int i = 0; i < 50; i++) {
        lck_mtx_lock(d->swap_lock);
        scan_flip_pending(d);
        int pend = scan_pend;
        if (!pend)
            wait_released(d, (int)(k & 1u));
        lck_mtx_unlock(d->swap_lock);
        if (!pend)
            return;
        IOSleep(1);
    }
}

/* in: out[2], out[3] the surface's width and height (must be the display's),
 * out[4] the flip buffer to give it when it has none (the claimer knows
 * which of its surfaces is gone).
 * out: GPU/physical address of the surface's first pixel, row pitch, width,
 * height, flip buffer index. 0, or -1 (no display, another size, or a
 * geometry the plain copy would not do). */
int fb_scanout_claim(uint32_t surface_id, uint32_t out[5])
{
    struct fbdev *d = scan_dev;
    if (!d || !surface_id || out[2] != d->g.disp_w || out[3] != d->g.disp_h)
        return -1;
    struct fb_surface sf = { .width = d->g.disp_w, .height = d->g.disp_h, .bytes_per_row = d->g.disp_w * 4u,
                             .bytes_per_elem = 4, .pixel_format = 0x42475241u /* 'BGRA' */,
                             .length = d->g.disp_w * 4u * d->g.disp_h };
    struct fb_rect whole = { 0, 0, (int32_t)d->g.disp_w, (int32_t)d->g.disp_h };
    struct fb_copy c;
    if (fb_plan_copy(&d->g, &sf, &whole, &whole, &c) != FB_PLAN_OK || !c.covers_display)
        return -1;
    if (scan_surface[out[4] & 1u] && surface_id != swapped[0] && surface_id != swapped[1])
        return -1;
    lck_mtx_lock(d->swap_lock);
    int k = scan_index(surface_id);
    if (k < 0) {
        k = (int)(out[4] & 1u);
        scan_surface[k] = surface_id;
    }
    out[0] = d->flip_phys[k] + c.dst_off;
    out[1] = c.dst_pitch;
    out[2] = d->g.disp_w;
    out[3] = d->g.disp_h;
    out[4] = (uint32_t)k;
    lck_mtx_unlock(d->swap_lock);
    return 0;
}

/* msmaudio, before the first claim: two buffers (one after the other,
 * FB_FLIP_SLOT each, from the GPU's pool) for frames of several layers. */
void fb_scanout_mix(uint32_t phys)
{
    struct fbdev *d = scan_dev;
    if (!d || d->flip_va[2])
        return;
    void *md = IOMemoryDescriptor_withPhysicalAddress(phys, FB_FLIP_SLOT * 2u, kIODirectionInOut);
    void *map = md ? IOMemoryDescriptor_map(md, kIOMapWriteCombineCache) : 0;
    if (!map)
        return;
    uint8_t *va = (uint8_t *)IOMemoryMap_getVirtualAddress(map);
    d->flip_phys[2] = phys;
    d->flip_phys[3] = phys + FB_FLIP_SLOT;
    d->flip_va[3] = va + FB_FLIP_SLOT;
    d->flip_va[2] = va;
}

/* Word stores: a swap sees a claim or none (msmfb's slot has no room for
 * more; the claimer logs, kext/msmaudio/gpuuc.c). */
void fb_scanout_release(void)
{
    scan_surface[0] = scan_surface[1] = 0;
    scan_fence[0] = scan_fence[1] = 0;
    scan_pend = 0;
}

IOReturn fb_swap(struct clcd *c, const void *rec, uint32_t len)
{
    struct fbdev *d = &c->d;
    struct fb_swap s;
    if (fb_parse_swap(rec, len, &s))
        return kIOReturnBadArgument;

    lck_mtx_lock(d->swap_lock);
    int buf = next_buf(d);
    uint64_t t0 = mach_absolute_time();
    wait_released(d, buf);
    uint64_t t1 = mach_absolute_time();
    int base = fb_base_layer(&s);
    uint32_t bg = fb_bg_pixel(&s), unpack = MDP_UNPACK_XRGB8888, fmt = FB_FMT_BGRA;
    IOReturn r = kIOReturnSuccess;
    if (base >= 0 && s.surface[base] != swapped[0]) {
        swapped[1] = swapped[0];
        swapped[0] = s.surface[base];
    }
    int k = base < 0 || fb_extra_layers(&s, base) ? -1 : scan_index(s.surface[base]);
    if (k >= 0) {               /* the GPU drew (or is drawing) it there */
        /* With vsync notifications on, the vsync timer flips once the fence
         * retires; without, nothing would: wait here (up to 50 ms). */
        for (int i = 0; i < 50 && !d->timer_on && !scan_ready(k); i++)
            IOSleep(1);
        if (scan_ready(k) || !d->timer_on) {
            flip_to(d, k, unpack);
            scan_pend = 0;
        } else {
            scan_pend = k + 1;  /* flipped when its fence retires */
            scan_deferred++;
        }
        scan_flips++;
        swap_stats(t1 - t0, mach_absolute_time() - t1);
        lck_mtx_unlock(d->swap_lock);
        return kIOReturnSuccess;
    }
    scan_pend = 0;              /* this frame replaces it */
    for (int i = 0; i < FB_LAYERS; i++) {   /* a layer the GPU is still drawing */
        k = scan_index(s.surface[i]);
        for (int n = 0; k >= 0 && n < 50 && !scan_ready(k); n++)
            IOSleep(1);
    }
    if (base < 0) {
        fill32(d->flip_va[buf], bg, d->g.stride * d->g.disp_h);
    } else {
        uint32_t extra = fb_extra_layers(&s, base);
        r = put_layer(d, buf, base, LAYER_COPY, s.surface[base], &s.src[base], &s.dst[base], bg, &unpack, &fmt);
        for (int i = base + 1; r == kIOReturnSuccess && i < FB_LAYERS; i++)
            if (extra & (1u << i))
                put_layer(d, buf, i, LAYER_BLEND, s.surface[i], &s.src[i], &s.dst[i], bg, &unpack, &fmt);
        for (int i = base; i < FB_LAYERS; i++)
            if (s.transform[i] && (i == base || (extra & (1u << i))))
                warn_once(d, WARN_TRANSFORM, "rotated layer shown unrotated (layer, transform)", (uint32_t)i,
                          s.transform[i]);
    }
    if (r == kIOReturnSuccess)
        flip_to(d, buf, unpack);
    swap_stats(t1 - t0, mach_absolute_time() - t1);
    lck_mtx_unlock(d->swap_lock);
    return r;
}

IOReturn fb_show_surface(struct clcd *c, uint32_t surface_id)
{
    struct fbdev *d = &c->d;
    lck_mtx_lock(d->swap_lock);
    int buf = next_buf(d);
    wait_released(d, buf);
    uint32_t unpack = MDP_UNPACK_XRGB8888;
    uint32_t fmt = FB_FMT_BGRA;
    IOReturn r = put_layer(d, buf, 0, LAYER_COPY, surface_id, 0, 0, 0, &unpack, &fmt);
    if (r == kIOReturnSuccess)
        flip_to(d, buf, unpack);
    lck_mtx_unlock(d->swap_lock);
    return r;
}

/* RequestPowerChange from IOMobileFramebuffer: logged with how far the
 * swaps had got, so the log shows whether a black screen is iOS turning the
 * display off (run 68: SpringBoard alive, swaps stopped). */
void fb_power_change(struct clcd *c, uint32_t state)
{
    struct fbdev *d = &c->d;
    IOLog("msmfb: RequestPowerChange %u -> %u, after %u swaps of layer 0, %u of layer 1\n", d->power_state, state,
          layer_swaps[0], layer_swaps[1]);
    /* The backlight follows the display (bl.c); the panel keeps scanning
     * out (TODO(display power) there). */
    if ((state != 0) != (d->power_state != 0) || !d->power_known) {
        lck_mtx_lock(d->lock);
        bl_power(state != 0);
        lck_mtx_unlock(d->lock);
        d->power_known = 1;
    }
    d->power_state = state;
}

void fb_print_regs(struct clcd *c)
{
    struct mdp_snapshot s;
    lck_mtx_lock(c->d.swap_lock);
    mdp_read_snapshot(&s);
    lck_mtx_unlock(c->d.swap_lock);
    IOLog("msmfb: MDP %08x clocks %d ctl0 layer %08x op %08x intf1 %08x frames %u\n", s.hw_version,
          s.clocks_on, s.ctl0_layer0, s.ctl0_op, s.intf1_timing_en,
          c->d.hw_frames ? intf_frame_count() : 0);
    for (int i = 0; i < MDP_NPIPES; i++)
        IOLog("msmfb: %s src %08x stride %08x size %08x out %08x fmt %08x unpack %08x op %08x\n",
              mdp_pipe_name(i), s.pipe[i].src0_addr, s.pipe[i].stride_a, s.pipe[i].src_size,
              s.pipe[i].out_size, s.pipe[i].src_format, s.pipe[i].src_unpack, s.pipe[i].op_mode);
}

/* ---- vsync ---- */

static void vsync_fire(void *owner, void *sender)
{
    struct clcd *c = owner;
    struct fbdev *d = &c->d;
    uint32_t args[6];
    lck_mtx_lock(d->lock);
    if (!d->hw_frames)
        d->frames++;
    fb_vsync_args(args, frames_now(d), mach_absolute_time(), d->period);
    int any = 0;
    for (int i = 0; i < MSMFB_MAX_CLIENTS; i++) {
        struct fb_uc *u = d->clients[i];
        if (u && u->s.vsync_on) {
            uc_notify(u, FB_NOTIFY_VSYNC, u->s.vsync_ref, args, 6);
            any = 1;
        }
    }
    d->timer_on = any;
    if (any)
        IOTimerEventSource_setTimeoutUS(d->timer, (uint32_t)(FRAME_NS / 1000u));
    lck_mtx_unlock(d->lock);
    if (scan_pend) {
        lck_mtx_lock(d->swap_lock);
        scan_flip_pending(d);
        lck_mtx_unlock(d->swap_lock);
    }
}

/* A client turned vsync notifications on or off (caller holds d->lock). */
void fb_vsync_changed(struct clcd *c)
{
    struct fbdev *d = &c->d;
    int any = 0;
    for (int i = 0; i < MSMFB_MAX_CLIENTS; i++)
        any |= d->clients[i] && d->clients[i]->s.vsync_on;
    if (any && !d->timer_on && d->timer) {
        d->timer_on = 1;
        IOTimerEventSource_setTimeoutUS(d->timer, (uint32_t)(FRAME_NS / 1000u));
    }
    /* Off: the next tick finds no client and does not re-arm. */
}

int fb_add_client(struct clcd *c, struct fb_uc *u)
{
    struct fbdev *d = &c->d;
    int ok = 0;
    lck_mtx_lock(d->lock);
    for (int i = 0; i < MSMFB_MAX_CLIENTS && !ok; i++)
        if (!d->clients[i]) {
            d->clients[i] = u;
            ok = 1;
        }
    lck_mtx_unlock(d->lock);
    if (!ok)
        warn_once(d, WARN_FULL, "too many clients (max, 0)", MSMFB_MAX_CLIENTS, 0);
    return ok;
}

void fb_remove_client(struct clcd *c, struct fb_uc *u)
{
    struct fbdev *d = &c->d;
    lck_mtx_lock(d->lock);
    for (int i = 0; i < MSMFB_MAX_CLIENTS; i++)
        if (d->clients[i] == u)
            d->clients[i] = 0;
    lck_mtx_unlock(d->lock);
}

/* ---- bring-up ---- */

static int read_vram(uint32_t *base, uint32_t *size)
{
    void *e = IORegistryEntry_fromPath("/vram", gIODTPlane, 0, 0, 0);
    if (!e)
        return -1;
    int r = -1;
    void *data = OSMetaClassBase_safeMetaCast(IORegistryEntry_getProperty(e, "reg"), OSData_gMetaClass);
    if (data && OSData_getLength(data) >= 8) {
        const uint32_t *w = OSData_getBytesNoCopy(data);
        *base = w[0];
        *size = w[1];
        r = 0;
    }
    os_release(e);
    return r;
}

/* Cold, built for size (the slot is 0xe000 bytes). */
__attribute__((optimize("Os"))) static int hw_init(struct clcd *c)
{
    struct fbdev *d = &c->d;
    int on = 1;
    if (PE_parse_boot_argn("msmfb", &on, sizeof(on)) && !on) {
        IOLog("msmfb: off (boot-arg msmfb=0); the kernel console stays on screen\n");
        return -1;
    }
    struct mdp_snapshot snap;
    mdp_read_snapshot(&snap);
    int r = mdp_pick_scanout(&snap, 0, &d->so);
    if (r) {
        IOLog("msmfb: no scanout pipe (%d; clocks %d, MDP %08x)\n", r, snap.clocks_on, snap.hw_version);
        return -1;
    }
    d->console_addr = d->so.addr;
    d->console_stride = d->so.stride;
    /* Tall: iOS draws an iPhone 5 frame (640 x 1136) and VIG0 scales it to
     * the panel. msmfb_tall=0: the 640 x 960 frame, cropped (as before).
     * msmfb_tall=2: VIG0 without scaling, the frame's top-left 540 x 960
     * (an A/B test of the pipe switch against the scaler). */
    int tall = 1;
    PE_parse_boot_argn("msmfb_tall", &tall, sizeof(tall));
    d->vig_noscale = tall == 2;
    if (fb_geom_init(&d->g, d->so.width, d->so.height, tall)) {
        IOLog("msmfb: panel %ux%u does not fit a flip buffer\n", d->so.width, d->so.height);
        return -1;
    }
    if (d->g.scaled) {
        int rc = mdp_vig_check(&d->so, &d->vig);
        if (rc) {
            IOLog("msmfb: no VIG0 scaling (%d, layer %x, smp %x %x %x / %x %x %x): crop\n", rc, d->vig.layer0,
                  d->vig.alloc_w[0], d->vig.alloc_w[1], d->vig.alloc_w[2], d->vig.alloc_r[0], d->vig.alloc_r[1],
                  d->vig.alloc_r[2]);
            fb_geom_init(&d->g, d->so.width, d->so.height, 0);
        } else {
            d->vig_pending = 1;
            IOLog("msmfb: tall: stage %u, smp %u (lk %u) %x %x %x\n", d->vig.stage, d->vig.blocks,
                  d->vig.from_blocks, d->vig.alloc_w[0], d->vig.alloc_w[1], d->vig.alloc_w[2]);
        }
    }

    uint32_t vram, vram_size;
    if (read_vram(&vram, &vram_size)) {
        IOLog("msmfb: no /vram reg in the device tree\n");
        return -1;
    }
    uint32_t flip0 = fbmem_flip_from_vram(vram);
    uint32_t console_end = d->console_addr + d->console_stride * d->so.height;
    if (flip0 < console_end || flip0 & (FB_ALIGN - 1u)) {
        IOLog("msmfb: /vram %08x leaves no flip buffers after the console (%08x-%08x)\n", vram,
              d->console_addr, console_end);
        return -1;
    }
    d->flip_md = IOMemoryDescriptor_withPhysicalAddress(flip0, FB_FLIP_SLOT * FB_FLIP_COUNT,
                                                        kIODirectionInOut);
    if (d->flip_md)
        d->flip_map = IOMemoryDescriptor_map(d->flip_md, kIOMapWriteCombineCache);
    if (d->flip_md && !d->flip_map)
        d->flip_map = IOMemoryDescriptor_map(d->flip_md, kIOMapInhibitCache);
    if (!d->flip_map) {
        IOLog("msmfb: cannot map the flip buffers at %08x\n", flip0);
        return -1;
    }
    uint8_t *va = (uint8_t *)IOMemoryMap_getVirtualAddress(d->flip_map);
    for (uint32_t i = 0; i < FB_FLIP_COUNT; i++) {
        d->flip_phys[i] = flip0 + i * FB_FLIP_SLOT;
        d->flip_va[i] = va + i * FB_FLIP_SLOT;
    }
    d->front = -1;
    scan_dev = d;
    nanoseconds_to_absolutetime(FRAME_NS, &d->period);
    probe_frame_counter(d);

    IOLog("msmfb: %s %ux%u at %08x (%s mode), display %ux%u, flip buffers %08x %08x, vsync %s\n",
          mdp_pipe_name(d->so.pipe), d->g.panel_w, d->g.panel_h, d->console_addr,
          d->so.cmd_mode ? "command" : "video", d->g.disp_w, d->g.disp_h, d->flip_phys[0],
          d->flip_phys[1], d->hw_frames ? "INTF1 frame counter" : "timer");
    return 0;
}

/*
 * The backlight, as iOS's HID display code looks for it (IOKit IOHIDDisplay,
 * what AppleARMBacklight offers on the N94): a registered service with
 * backlight-control, whose IODisplayParameters brightness gives min, max
 * and value; setProperties({brightness}) then sets the level (bl.c). Without
 * one, the lock button's "brightness 0" reaches nothing and the screen stays
 * lit. FadePeriod and the calibration tables (new-backlight-architecture)
 * are optional and left out: IOHIDDisplay falls back to its legacy linear
 * slider.
 */
static void publish_backlight(struct clcd *c)
{
    struct fbdev *d = &c->d;
    lck_mtx_lock(d->lock);
    uint32_t now = bl_level();
    lck_mtx_unlock(d->lock);
    void *params = OSDictionary_withCapacity(1), *bright = OSDictionary_withCapacity(3);
    void *mn = OSNumber_withNumber(0, 32), *mx = OSNumber_withNumber(BL_MAX, 32);
    d->bl_value = OSNumber_withNumber(now, 32);
    if (params && bright && mn && mx && d->bl_value && OSDictionary_setObject(bright, "min", mn) &&
        OSDictionary_setObject(bright, "max", mx) && OSDictionary_setObject(bright, "value", d->bl_value) &&
        OSDictionary_setObject(params, "brightness", bright) &&
        IORegistryEntry_setPropertyObj(c, "IODisplayParameters", params))
        IORegistryEntry_setPropertyBool(c, "backlight-control", 1);
    else
        IOLog("msmfb: cannot publish the backlight's IODisplayParameters\n");
    void *objs[] = { params, bright, mn, mx };
    for (unsigned i = 0; i < 4; i++)
        if (objs[i])
            os_release(objs[i]);
}

static IOReturn (*service_setProperties)(void *, void *);

static IOReturn clcd_setProperties(struct clcd *c, void *props)
{
    struct fbdev *d = &c->d;
    void *dict = OSMetaClassBase_safeMetaCast(props, OSDictionary_gMetaClass);
    void *num = dict ? OSMetaClassBase_safeMetaCast(OSDictionary_getObject(dict, "brightness"), OSNumber_gMetaClass) : 0;
    if (!num)
        return service_setProperties(c, props);
    uint32_t v = OSNumber_unsigned32BitValue(num);
    lck_mtx_lock(d->lock);
    int rc = bl_brightness(v);
    if (d->bl_value)
        OSNumber_setValue(d->bl_value, bl_level());
    lck_mtx_unlock(d->lock);
    return rc ? kIOReturnError : kIOReturnSuccess;
}

__attribute__((optimize("Os"))) static int clcd_start(struct clcd *c, void *provider)
{
    struct fbdev *d = &c->d;
    if (!IOService_start(c, provider))
        return 0;
    d->lock = IOLockAlloc();
    d->swap_lock = IOLockAlloc();
    if (!d->lock || !d->swap_lock || hw_init(c))
        goto fail;
    d->wl = IOWorkLoop_workLoop();
    d->timer = d->wl ? IOTimerEventSource_timerEventSource(c, vsync_fire) : 0;
    if (!d->timer || IOWorkLoop_addEventSource(d->wl, d->timer) != kIOReturnSuccess) {
        IOLog("msmfb: cannot create the vsync timer\n");
        goto fail;
    }
    IORegistryEntry_setPropertyNum(c, "panel-height", d->g.panel_h, 32);
    IORegistryEntry_setPropertyNum(c, "display-width", d->g.disp_w, 32);
    IORegistryEntry_setPropertyNum(c, "display-height", d->g.disp_h, 32);
    /* The panel shows columns crop-x .. crop-x + panel-width of iOS's frame
     * (all of it when scaled): the HID daemon maps touches into that window,
     * so here panel-width counts frame columns, not panel pixels. */
    IORegistryEntry_setPropertyNum(c, "crop-x", d->g.crop_x, 32);
    IORegistryEntry_setPropertyNum(c, "panel-width", d->g.shown_w, 32);
    IORegistryEntry_setPropertyBool(c, "scaled", d->g.scaled);
    IORegistryEntry_setPropertyNum(c, "mdp-pipe", (uint32_t)d->so.pipe, 32);
    IORegistryEntry_setPropertyBool(c, "hardware-vsync-count", d->hw_frames);
    publish_backlight(c);
    IOService_registerService(c, 0);
    return 1;
fail:
    IOService_stop(c, provider);
    return 0;
}

static void clcd_stop(struct clcd *c, void *provider)
{
    struct fbdev *d = &c->d;
    if (d->timer) {
        IOTimerEventSource_cancelTimeout(d->timer);
        if (d->wl)
            IOWorkLoop_removeEventSource(d->wl, d->timer);
    }
    if (d->swap_lock) {
        lck_mtx_lock(d->swap_lock);
        maps_drop();
        lck_mtx_unlock(d->swap_lock);
    }
    IOService_stop(c, provider);
}

static void clcd_free(struct clcd *c)
{
    struct fbdev *d = &c->d;
    if (d->timer)
        os_release(d->timer);
    if (d->bl_value)
        os_release(d->bl_value);
    if (d->wl)
        os_release(d->wl);
    /* The flip buffers stay mapped while the panel may still show one. */
    if (d->front < 0) {
        if (d->flip_map)
            os_release(d->flip_map);
        if (d->flip_md)
            os_release(d->flip_md);
    }
    if (d->lock)
        IOLockFree(d->lock);
    if (d->swap_lock)
        IOLockFree(d->swap_lock);
    IOService_free(c);
}

static IOReturn clcd_newUserClient(struct clcd *c, task_t task, void *security, uint32_t type,
                                   void **handler)
{
    struct fb_uc *u = uc_alloc();
    if (!u)
        return kIOReturnNoMemory;
    if (!VCALL(u, VT_INITWITHTASK3, int (*)(void *, task_t, void *, uint32_t))(u, task, security, type) ||
        !IOService_attach(u, c)) {
        os_release(u);
        return kIOReturnError;
    }
    if (!VCALL(u, VT_START, int (*)(void *, void *))(u, c)) {
        IOService_detach(u, c);
        os_release(u);
        return kIOReturnError;
    }
    *handler = u;
    return kIOReturnSuccess;
}

/* ---- class plumbing ---- */

struct metaclass {
    vfn *vptr;
    uint32_t fields[5];       /* reserved, superClassLink, className, classSize, instanceCount */
};

static struct metaclass clcd_meta;
static vfn clcd_meta_vt[VT_META_SLOTS];
static vfn *clcd_vt;   /* VT_IOMFB_SLOTS slots, kmod_vt_alloc */

static const void *clcd_getMetaClass(const void *self) { return &clcd_meta; }

static struct clcd *clcd_d1(struct clcd *c)
{
    IOService_dtor(c);
    return c;
}

static void clcd_d0(struct clcd *c)
{
    IOService_dtor(c);
    OSObject_delete(c, sizeof(*c));
}

static void *clcd_alloc(const void *meta)
{
    struct clcd *c = OSObject_new(sizeof(*c));
    if (!c)
        return 0;
    bzero(c, sizeof(*c));
    IOService_ctor(c, &clcd_meta);
    c->vptr = clcd_vt;
    OSMetaClass_instanceConstructed(&clcd_meta);
    return c;
}

/*
 * IOMobileFramebuffer methods (slots 206..269 of its vtable) are never
 * implemented here: this class answers user clients itself. Kernel code
 * that casts it to IOMobileFramebuffer and calls one stops with the slot.
 */
static void iomfb_slot(unsigned slot) __attribute__((noreturn));
static void iomfb_slot(unsigned slot)
{
    /* AppleCLCD only serves IOMobileFramebuffer.framework's user client. */
    panic("msmfb: IOMFB vtable slot %u called", slot);
}

#define G1(n) static void g##n(void) { iomfb_slot(n); }
#define G10(n) G1(n##0) G1(n##1) G1(n##2) G1(n##3) G1(n##4) G1(n##5) G1(n##6) G1(n##7) G1(n##8) G1(n##9)
G10(20) G10(21) G10(22) G10(23) G10(24) G10(25) G10(26)
#define R10(n) g##n##0, g##n##1, g##n##2, g##n##3, g##n##4, g##n##5, g##n##6, g##n##7, g##n##8, g##n##9
/* iomfb_guards[i] reports slot 200 + i; slots 206 .. 269 use [6] .. [69]. */
static const vfn iomfb_guards[] = { R10(20), R10(21), R10(22), R10(23), R10(24), R10(25), R10(26) };
_Static_assert(sizeof(iomfb_guards) / sizeof(iomfb_guards[0]) == 70, "guards");

void fb_meta_init(void)
{
    layer_row = kmod_alloc(2u * FB_MAX_W * 4u);
    vfn *svc = VT_SLOTS(IOService_vtable);
    clcd_vt = kmod_vt_alloc(VT_IOMFB_SLOTS);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        clcd_vt[i] = svc[i];
    for (int i = VT_IOSERVICE_SLOTS; i < VT_IOMFB_SLOTS; i++)
        clcd_vt[i] = iomfb_guards[i - 200];
    clcd_vt[VT_D1] = (vfn)clcd_d1;
    clcd_vt[VT_D0] = (vfn)clcd_d0;
    clcd_vt[VT_GETMETACLASS] = (vfn)clcd_getMetaClass;
    clcd_vt[VT_FREE] = (vfn)clcd_free;
    clcd_vt[VT_START] = (vfn)clcd_start;
    clcd_vt[VT_STOP] = (vfn)clcd_stop;
    clcd_vt[VT_NEWUSERCLIENT4] = (vfn)clcd_newUserClient;
    service_setProperties = (IOReturn (*)(void *, void *))svc[VT_SETPROPERTIES];
    clcd_vt[VT_SETPROPERTIES] = (vfn)clcd_setProperties;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        clcd_meta_vt[i] = mvt[i];
    clcd_meta_vt[VT_META_ALLOC] = (vfn)clcd_alloc;
    OSMetaClass_ctor(&clcd_meta, "AppleCLCD", IOMobileFramebuffer_gMetaClass, sizeof(struct clcd));
    clcd_meta.vptr = clcd_meta_vt;
}

void fb_meta_fini(void)
{
    OSMetaClass_dtor(&clcd_meta);
}
