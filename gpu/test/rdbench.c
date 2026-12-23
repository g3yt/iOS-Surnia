/*
 * rdbench: GPU timings on the phone without the card, its iOS or a person.
 * tools/gpurig.sh puts it into Apple's restore RAM disk in place of
 * restored_external; Mesa's gallium driver directly, as gputri.c. The lines go
 * into the crash-safe log through GET_PARAM 0x53550010 (REBOOT= images only).
 *
 * Each scene is a frame of 640x1136 drawn from tiles, FRAMES of them at a
 * time, in turn, ROUNDS times, in GPU busy cycles (PWR_1): the median counts.
 */
#include <stdlib.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <time.h>

#include "drm-uapi/msm_drm.h"
void glsl_type_singleton_init_or_ref(void);   /* compiler/glsl_types.h (needs Mesa's build defines) */
#include "frontend/drm_driver.h"
#include "freedreno_drm_public.h"
#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/driconf.h"
#include "util/os_time.h"
#include "util/u_draw.h"
#include "util/u_inlines.h"
#include "util/u_simple_shaders.h"
#include "util/xmlconfig.h"
#include "xf86drm.h"

#include "util/u_sampler.h"

extern bool surnia_tile;                /* Mesa patch 0010 */
extern unsigned surnia_tile_block, surnia_bins, surnia_fastclear;
extern uint16_t surnia_tile_order[32 * 32];

enum { FRAMES = 30, ROUNDS = 9, W = 640, H = 1136 };
static int fd = -1;

static void say(const char *fmt, ...)
{
    char l[121] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l, sizeof l - 1, fmt, ap);
    va_end(ap);
    l[strlen(l)] = '\n';
    for (unsigned i = 0; i < 120 && l[i]; i += 8) {
        struct drm_msm_param p = { .pipe = MSM_PIPE_3D0, .param = 0x53550010 };
        memcpy(&p.value, l + i, 8);
        drmCommandWriteRead(fd, DRM_MSM_GET_PARAM, &p, sizeof p);
    }
}

static uint64_t busy(void)
{
    struct drm_msm_param p = { .pipe = MSM_PIPE_3D0, .param = 0x53550001 };
    return drmCommandWriteRead(fd, DRM_MSM_GET_PARAM, &p, sizeof p) ? 0 : p.value;
}

static void on_crash(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    void *bt[24];
    int n = backtrace(bt, 24);
    say("RD CRASH: signal %d at %p", sig, si ? si->si_addr : NULL);
    for (int i = 0; i < n; i++)
        say("RD   %#lx", (long)((intptr_t)bt[i] - _dyld_get_image_vmaddr_slide(0)));
    for (;;)
        sleep(100);
}

static const driOptionDescription fd_driconf[] = {
    DRI_CONF_SECTION_MISCELLANEOUS
    DRI_CONF_DISABLE_CONSERVATIVE_LRZ(false)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
    DRI_CONF_DISABLE_THROTTLING(false)
    DRI_CONF_DUAL_COLOR_BLEND_BY_LOCATION(false)
    DRI_CONF_SECTION_END
};


enum { CLEAR = 1, TWICE = 2, FAST = 4, SMOOTH = 8, TILED = 16 };
static struct scene {
    const char *name;
    int flags, turned, draws;       /* turned: the picture is 1136x640; draws 0: no picture */
    unsigned bins;                  /* tile columns, 0: Mesa's */
    struct pipe_sampler_view *view;
    uint32_t sum;
} scenes[] = {
    { "clear, drawn", CLEAR, 0, 0, 0, NULL, 0 },
    { "clear twice, drawn", CLEAR | TWICE, 0, 0, 0, NULL, 0 },
    { "clear, with the write-out", CLEAR | FAST, 0, 0, 0, NULL, 0 },
    { "same, 3 columns", CLEAR | FAST, 0, 0, 3, NULL, 0 },
    { "picture, no clear", 0, 1, 1, 0, NULL, 0 },
    { "picture, clear drawn", CLEAR, 1, 1, 0, NULL, 0 },
    { "picture, clear with it", CLEAR | FAST, 1, 1, 0, NULL, 0 },
    { "smooth, clear drawn", CLEAR | SMOOTH, 1, 1, 0, NULL, 0 },
    { "smooth, clear with it", CLEAR | FAST | SMOOTH, 1, 1, 0, NULL, 0 },
};
enum { N = sizeof scenes / sizeof scenes[0] };

static int by_value(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* The game's screen: 1136x640, whose last tile column is narrower. A quarter of it
 * covered by the picture, the rest is what the clear left; depth: 1 a depth
 * buffer cleared after the colour, 2 one kept from the frame before. */
static uint32_t odd_picture(struct pipe_screen *screen, struct pipe_context *pipe, struct pipe_resource *to,
                            struct pipe_resource *z, int depth, int fast, unsigned bins, double *cost)
{
    struct pipe_surface ct = { .format = to->format }, zt = { .format = z->format };
    struct pipe_framebuffer_state fb = { .width = H, .height = W, .layers = 1, .nr_cbufs = 1 };
    fb.cbufs[0] = pipe->create_surface(pipe, to, &ct);
    if (depth)
        fb.zsbuf = pipe->create_surface(pipe, z, &zt);
    pipe->set_framebuffer_state(pipe, &fb);
    struct pipe_viewport_state vp = {
        .scale = { H / 4.0f, W / 4.0f, 0.5f }, .translate = { H / 2.0f + 13, W / 2.0f + 7, 0.5f },
        .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X, .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
        .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z, .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W,
    };
    pipe->set_viewport_states(pipe, 0, 1, &vp);
    surnia_fastclear = fast;
    surnia_bins = bins;
    struct pipe_fence_handle *f = NULL;
    uint64_t b0 = busy();
    for (int n = 0; n < 4; n++) {
        union pipe_color_union c = { .f = { 0.1f * n, 0.9f - 0.2f * n, 0.3f, 0.25f * n } };
        pipe->clear(pipe, PIPE_CLEAR_COLOR0, NULL, &c, 0, 0);
        if (depth == 1 || (depth == 2 && n == 0))
            pipe->clear(pipe, PIPE_CLEAR_DEPTH, NULL, &c, 1.0, 0);
        util_draw_arrays(pipe, MESA_PRIM_TRIANGLE_STRIP, 0, 4);
        screen->fence_reference(screen, &f, NULL);
        pipe->flush(pipe, &f, 0);
    }
    screen->fence_finish(screen, NULL, f, 5000000000ull);
    screen->fence_reference(screen, &f, NULL);
    *cost = (double)(busy() - b0) / 400e3 / 4;
    struct pipe_transfer *x = NULL;
    uint32_t sum = 0;
    const uint32_t *p = pipe_texture_map(pipe, to, 0, 0, PIPE_MAP_READ, 0, 0, H, W, &x);
    for (int y = 0; p && y < W; y++)
        for (int c = 0; c < H; c++)
            sum = (sum ^ (sum >> 15)) * 16777619u + p[(size_t)y * (x->stride / 4) + c];
    if (p)
        pipe_texture_unmap(pipe, x);
    return sum;
}

static void run(void)
{
    setenv("SURNIA_FP16", "1", 1);          /* as the engine in iOS */
    glsl_type_singleton_init_or_ref();
    static driOptionCache info, opts;
    driParseOptionInfo(&info, fd_driconf, sizeof fd_driconf / sizeof fd_driconf[0]);
    struct pipe_screen_config cfg = { .options = &opts, .options_info = &info };
    struct pipe_screen *screen = fd_drm_screen_create_renderonly(fd, NULL, &cfg);
    struct pipe_context *pipe = screen ? screen->context_create(screen, NULL, 0) : NULL;
    if (!pipe) {
        say("RD FAIL: no screen or context");
        return;
    }
    struct pipe_resource tmpl = {
        .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_R8G8B8A8_UNORM, .width0 = W, .height0 = H, .depth0 = 1,
        .array_size = 1, .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW, .usage = PIPE_USAGE_DEFAULT,
    };
    struct pipe_resource *to = screen->resource_create(screen, &tmpl);
    struct pipe_surface stmpl = { .format = tmpl.format };
    struct pipe_framebuffer_state fb = { .width = W, .height = H, .layers = 1, .nr_cbufs = 1 };
    fb.cbufs[0] = pipe->create_surface(pipe, to, &stmpl);
    pipe->set_framebuffer_state(pipe, &fb);

    struct pipe_blend_state blend = { 0 };
    blend.rt[0].colormask = PIPE_MASK_RGBA;
    pipe->bind_blend_state(pipe, pipe->create_blend_state(pipe, &blend));
    struct pipe_rasterizer_state rast = { .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
                                          .depth_clip_near = 1, .depth_clip_far = 1 };
    pipe->bind_rasterizer_state(pipe, pipe->create_rasterizer_state(pipe, &rast));
    struct pipe_depth_stencil_alpha_state dsa = { 0 };
    pipe->bind_depth_stencil_alpha_state(pipe, pipe->create_depth_stencil_alpha_state(pipe, &dsa));
    pipe->set_sample_mask(pipe, ~0u);
    struct pipe_viewport_state vp = {
        .scale = { W / 2.0f, H / 2.0f, 0.5f }, .translate = { W / 2.0f, H / 2.0f, 0.5f },
        .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X, .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
        .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z, .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W,
    };
    pipe->set_viewport_states(pipe, 0, 1, &vp);
    struct pipe_vertex_element ve[2] = {
        { .src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32 },
        { .src_offset = 16, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32 },
    };
    pipe->bind_vertex_elements_state(pipe, pipe->create_vertex_elements_state(pipe, 2, ve));
    static const float quad[2][4][8] = {
        { { -1, -1, 0, 1, 0, 0, 0, 1 }, { 1, -1, 0, 1, 1, 0, 0, 1 }, { -1, 1, 0, 1, 0, 1, 0, 1 }, { 1, 1, 0, 1, 1, 1, 0, 1 } },
        { { -1, -1, 0, 1, 0, 1, 0, 1 }, { 1, -1, 0, 1, 0, 0, 0, 1 }, { -1, 1, 0, 1, 1, 1, 0, 1 }, { 1, 1, 0, 1, 1, 0, 0, 1 } },
    };
    struct pipe_resource *vbuf =
        pipe_buffer_create_with_data(pipe, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_IMMUTABLE, sizeof quad, quad);
    struct pipe_vertex_buffer vb = { .buffer.resource = vbuf };
    pipe->set_vertex_buffers(pipe, 1, &vb);
    static const enum tgsi_semantic names[2] = { TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_GENERIC };
    static const unsigned idx[2] = { 0, 0 };
    pipe->bind_vs_state(pipe, util_make_vertex_passthrough_shader(pipe, 2, names, idx, false));
    pipe->bind_fs_state(pipe, util_make_fragment_tex_shader(pipe, TGSI_TEXTURE_2D, TGSI_RETURN_TYPE_FLOAT,
                                                            TGSI_RETURN_TYPE_FLOAT, false, false));
    void *samp[2];
    for (int i = 0; i < 2; i++) {
        struct pipe_sampler_state s = { .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                        .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                        .min_img_filter = i, .mag_img_filter = i };
        samp[i] = pipe->create_sampler_state(pipe, &s);
    }
    /* the A306's tile order (gpu/gli/tiles.c): plain rows of four */
    surnia_tile_block = 4;
    for (unsigned i = 0; i < 16; i++)
        surnia_tile_order[i] = (uint16_t)i;
    uint32_t *px = malloc(W * H * 4);
    for (unsigned i = 0; i < W * H; i++)
        px[i] = i * 2654435761u;
    for (int i = 0; i < N; i++) {
        struct scene *s = &scenes[i];
        if (!s->draws)
            continue;
        struct pipe_resource t = tmpl;
        int w = s->turned ? H : W, h = s->turned ? W : H;
        t.width0 = w;
        t.height0 = h;
        t.bind = PIPE_BIND_SAMPLER_VIEW;
        surnia_tile = (s->flags & TILED) != 0;
        struct pipe_resource *r = screen->resource_create(screen, &t);
        surnia_tile = false;
        struct pipe_box box = { .width = w, .height = h, .depth = 1 };
        pipe->texture_subdata(pipe, r, 0, PIPE_MAP_WRITE, &box, px, w * 4, 0);
        struct pipe_sampler_view v;
        u_sampler_view_default_template(&v, r, r->format);
        s->view = pipe->create_sampler_view(pipe, r, &v);
    }
    static double ms[N][ROUNDS];
    union pipe_color_union blue = { .f = { 0.2f, 0.4f, 0.8f, 1 } };
    for (int round = -1; round < ROUNDS; round++)       /* the first does not count */
        for (int k = 0; k < N; k++) {
            int i = round & 1 ? N - 1 - k : k;
            struct scene *s = &scenes[i];
            struct pipe_fence_handle *f = NULL;
            surnia_bins = s->bins;
            surnia_fastclear = (s->flags & FAST) != 0;
            uint64_t b0 = busy();
            for (int n = 0; n < FRAMES; n++) {
                if (!(s->flags & CLEAR))
                    pipe->invalidate_resource(pipe, to);
                for (int c = 0; c < !!(s->flags & CLEAR) + !!(s->flags & TWICE); c++)
                    pipe->clear(pipe, PIPE_CLEAR_COLOR0, NULL, &blue, 0, 0);
                for (int d = 0; d < s->draws; d++) {
                    pipe->bind_sampler_states(pipe, PIPE_SHADER_FRAGMENT, 0, 1, &samp[(s->flags & SMOOTH) != 0]);
                    pipe->set_sampler_views(pipe, PIPE_SHADER_FRAGMENT, 0, 1, 0, false, &s->view);
                    util_draw_arrays(pipe, MESA_PRIM_TRIANGLE_STRIP, 4 * s->turned, 4);
                }
                screen->fence_reference(screen, &f, NULL);
                pipe->flush(pipe, &f, 0);
            }
            if (!screen->fence_finish(screen, NULL, f, 5000000000ull))
                say("RD %s: the GPU did not finish", s->name);
            screen->fence_reference(screen, &f, NULL);
            if (round < 0) {        /* the picture itself, once */
                struct pipe_transfer *x = NULL;
                const uint32_t *p = pipe_texture_map(pipe, to, 0, 0, PIPE_MAP_READ, 0, 0, W, H, &x);
                for (int y = 0; p && y < H; y++)
                    for (int c = 0; c < W; c++)
                        s->sum = (s->sum ^ (s->sum >> 15)) * 16777619u + p[(size_t)y * (x->stride / 4) + c];
                if (p)
                    pipe_texture_unmap(pipe, x);
            }
            if (round >= 0)
                ms[i][round] = (double)(busy() - b0) / 400e3 / FRAMES;
        }
    for (int i = 0; i < N; i++) {
        qsort(ms[i], ROUNDS, sizeof(double), by_value);
        say("RD %-26s %.2f ms a frame (%.2f - %.2f) picture %08x", scenes[i].name, ms[i][ROUNDS / 2], ms[i][0],
            ms[i][ROUNDS - 1], scenes[i].sum);
    }

    struct pipe_resource t = tmpl;
    t.width0 = H;
    t.height0 = W;
    struct pipe_resource *odd = screen->resource_create(screen, &t);
    t.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    t.bind = PIPE_BIND_DEPTH_STENCIL;
    struct pipe_resource *z = screen->resource_create(screen, &t);
    dsa.depth_enabled = 1;
    dsa.depth_writemask = 1;
    dsa.depth_func = PIPE_FUNC_LEQUAL;
    void *with_z = pipe->create_depth_stencil_alpha_state(pipe, &dsa);
    int bad = 0;
    for (int depth = 0; depth < 3; depth++) {
        if (depth)
            pipe->bind_depth_stencil_alpha_state(pipe, with_z);
        for (unsigned bins = 0; bins < 8; bins += bins ? 1 : 3) {
            double a, b;
            uint32_t p = odd_picture(screen, pipe, odd, z, depth, 0, bins, &a);
            uint32_t q = odd_picture(screen, pipe, odd, z, depth, 1, bins, &b);
            bad += p != q;
            say("RD odd: depth %d, %u columns: %08x %08x %s, %.2f -> %.2f ms", depth, bins, p, q,
                p == q ? "same" : "DIFFERENT", a, b);
        }
    }
    say("RD odd: %d differ", bad);
}

int main(void)
{
    for (int i = 0; fd < 0 && i < 300; i++, usleep(100000))
        fd = drmSurniaOpen();
    if (fd >= 0) {
        struct sigaction sa = { 0 };
        sa.sa_sigaction = on_crash;
        sa.sa_flags = SA_SIGINFO;
        static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT };
        for (unsigned i = 0; i < 4; i++)
            sigaction(sigs[i], &sa, NULL);
        say("RD start");
        run();
        say("RD end");
    }
    for (;;)                    /* the kernel restarts the phone (REBOOT=) */
        sleep(100);
}
