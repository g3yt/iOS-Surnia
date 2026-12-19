/*
 * gputri: Mesa's freedreno driver on the Adreno 306, through the libdrm
 * stand-in (GPU plan step 3). No GL yet: this drives gallium directly, the
 * layer the GL state tracker sits on.
 *
 *  1. the screen: fd_drm_screen_create_renderonly over MSMGPU (the msm
 *     backend reads the version and params, opens a submit queue);
 *  2. a context and a 64x64 RGBA render target;
 *  3. clear to blue, then one red triangle: pass-through vertex and
 *     fragment shaders, compiled on the phone by ir3;
 *  4. flush, wait on the fence, map the target and check it: blue in the
 *     corners, red in the middle, and about a third of the pixels red;
 *     the image is drawn into the log as text.
 *
 * Log in /private/var/surnia-gputri.txt; Mesa's own messages go to stderr,
 * /private/var/surnia-gputri-mesa.txt (org.surnia.gputri.plist).
 */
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

/* The kernel's struct layouts (kext/msmaudio/msmdrm.h) against Mesa's own
 * uapi header as this compiler lays it out (Apple armv7: 64-bit fields
 * 4-byte aligned). */
_Static_assert(sizeof(struct drm_msm_param) == 24, "param");
_Static_assert(sizeof(struct drm_msm_gem_new) == 16, "gem_new");
_Static_assert(sizeof(struct drm_msm_gem_info) == 24, "gem_info");
_Static_assert(sizeof(struct drm_msm_gem_cpu_prep) == 24, "cpu_prep");
_Static_assert(sizeof(struct drm_msm_gem_submit_cmd) == 32, "submit_cmd");
_Static_assert(sizeof(struct drm_msm_gem_submit_bo) == 16, "submit_bo");
_Static_assert(sizeof(struct drm_msm_gem_submit) == 72, "submit");
_Static_assert(sizeof(struct drm_msm_wait_fence) == 28, "wait_fence");

#define LOGFILE "/private/var/surnia-gputri.txt"
#define W 64
#define H 64

static FILE *out;
static int failures;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
}

/* A crash: the fault address, this image's slide and a backtrace (raw
 * addresses and dladdr's nearest symbols) into the log. Unslid addresses
 * are looked up in out/surnia_gputri on the Mac (atos / nm). */
static void on_crash(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    void *bt[48];
    int n = backtrace(bt, 48);
    intptr_t slide = _dyld_get_image_vmaddr_slide(0);
    fprintf(out, "CRASH: signal %d at address %p; image slide %#lx; backtrace (unslid, nearest symbol):\n", sig,
            si ? si->si_addr : NULL, (long)slide);
    for (int i = 0; i < n; i++) {
        Dl_info di;
        const char *name = dladdr(bt[i], &di) && di.dli_sname ? di.dli_sname : "?";
        long off = dladdr(bt[i], &di) && di.dli_saddr ? (long)((char *)bt[i] - (char *)di.dli_saddr) : 0;
        fprintf(out, "  %2d %#lx %s+%ld\n", i, (long)((intptr_t)bt[i] - slide), name, off);
    }
    fflush(out);
    _exit(128 + sig);
}

static double ms_since(int64_t t0)
{
    return (os_time_get_nano() - t0) / 1e6;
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

int main(void)
{
    out = fopen(LOGFILE, "w");
    if (!out)
        return 1;
    say("gputri: Mesa freedreno on the Adreno 306 (GPU plan step 3)");
    struct sigaction sa = { 0 };
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);

    /* 1 */
    /* GLSL's type cache, which NIR uses: normally set up by the GL state
     * tracker, absent here (run G3c crashed in glsl_array_type). */
    glsl_type_singleton_init_or_ref();
    int64_t t0 = os_time_get_nano();
    int fd = drmSurniaOpen();
    if (fd < 0) {
        say("FAIL: drmSurniaOpen");
        return 1;
    }
    static driOptionCache info, opts;
    driParseOptionInfo(&info, fd_driconf, sizeof fd_driconf / sizeof fd_driconf[0]);
    struct pipe_screen_config cfg = { .options = &opts, .options_info = &info };
    struct pipe_screen *screen = fd_drm_screen_create_renderonly(fd, NULL, &cfg);
    if (!screen) {
        say("FAIL: no screen (see surnia-gputri-mesa.txt)");
        return 1;
    }
    say("1. screen \"%s\" by %s, in %.1f ms", screen->get_name(screen), screen->get_vendor(screen), ms_since(t0));

    /* 2 */
    struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
    if (!pipe) {
        say("FAIL: no context");
        return 1;
    }
    struct pipe_resource tmpl = {
        .target = PIPE_TEXTURE_2D,
        .format = PIPE_FORMAT_R8G8B8A8_UNORM,
        .width0 = W,
        .height0 = H,
        .depth0 = 1,
        .array_size = 1,
        .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
        .usage = PIPE_USAGE_DEFAULT,
    };
    struct pipe_resource *tex = screen->resource_create(screen, &tmpl);
    struct pipe_surface stmpl = { .format = tmpl.format };
    struct pipe_surface *surf = tex ? pipe->create_surface(pipe, tex, &stmpl) : NULL;
    if (!surf) {
        say("FAIL: no render target");
        return 1;
    }
    struct pipe_framebuffer_state fb = { .width = W, .height = H, .layers = 1, .nr_cbufs = 1 };
    fb.cbufs[0] = surf;
    pipe->set_framebuffer_state(pipe, &fb);
    say("2. context and %dx%d RGBA target", W, H);

    /* 3 */
    struct pipe_blend_state blend = { 0 };
    blend.rt[0].colormask = PIPE_MASK_RGBA;
    pipe->bind_blend_state(pipe, pipe->create_blend_state(pipe, &blend));
    struct pipe_rasterizer_state rast = { 0 };
    rast.cull_face = PIPE_FACE_NONE;
    rast.half_pixel_center = 1;
    rast.bottom_edge_rule = 1;
    rast.depth_clip_near = 1;
    rast.depth_clip_far = 1;
    pipe->bind_rasterizer_state(pipe, pipe->create_rasterizer_state(pipe, &rast));
    struct pipe_depth_stencil_alpha_state dsa = { 0 };
    pipe->bind_depth_stencil_alpha_state(pipe, pipe->create_depth_stencil_alpha_state(pipe, &dsa));
    pipe->set_sample_mask(pipe, ~0u);
    struct pipe_viewport_state vp = {
        .scale = { W / 2.0f, H / 2.0f, 0.5f },
        .translate = { W / 2.0f, H / 2.0f, 0.5f },
        .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X,
        .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
        .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
        .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W,
    };
    pipe->set_viewport_states(pipe, 0, 1, &vp);

    struct pipe_vertex_element ve[2] = {
        { .src_offset = 0, .vertex_buffer_index = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32 },
        { .src_offset = 16, .vertex_buffer_index = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32 },
    };
    pipe->bind_vertex_elements_state(pipe, pipe->create_vertex_elements_state(pipe, 2, ve));
    static const float verts[3][8] = {
        { -0.8f, -0.8f, 0, 1, 1, 0, 0, 1 },
        { 0.8f, -0.8f, 0, 1, 1, 0, 0, 1 },
        { 0.0f, 0.8f, 0, 1, 1, 0, 0, 1 },
    };
    struct pipe_resource *vbuf =
        pipe_buffer_create_with_data(pipe, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_IMMUTABLE, sizeof verts, verts);
    struct pipe_vertex_buffer vb = { .is_user_buffer = false, .buffer_offset = 0 };
    vb.buffer.resource = vbuf;      /* set_vertex_buffers takes this reference */
    pipe->set_vertex_buffers(pipe, 1, &vb);

    t0 = os_time_get_nano();
    static const enum tgsi_semantic names[2] = { TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_COLOR };
    static const unsigned idx[2] = { 0, 0 };
    void *vs = util_make_vertex_passthrough_shader(pipe, 2, names, idx, false);
    void *fs = util_make_fragment_passthrough_shader(pipe, TGSI_SEMANTIC_COLOR, TGSI_INTERPOLATE_PERSPECTIVE, true);
    if (!vs || !fs) {
        say("FAIL: shaders (vs %p fs %p)", vs, fs);
        return 1;
    }
    pipe->bind_vs_state(pipe, vs);
    pipe->bind_fs_state(pipe, fs);
    double shader_ms = ms_since(t0);

    t0 = os_time_get_nano();
    union pipe_color_union blue = { .f = { 0, 0, 1, 1 } };
    pipe->clear(pipe, PIPE_CLEAR_COLOR0, NULL, &blue, 0, 0);
    util_draw_arrays(pipe, MESA_PRIM_TRIANGLES, 0, 3);
    struct pipe_fence_handle *fence = NULL;
    pipe->flush(pipe, &fence, 0);
    bool done = fence && screen->fence_finish(screen, NULL, fence, 2000000000ull);
    double draw_ms = ms_since(t0);
    say("3. shaders created in %.1f ms; clear + draw + flush: fence %s after %.1f ms", shader_ms,
        done ? "signalled" : "NOT signalled", draw_ms);
    if (!done)
        failures++;

    /* 4 */
    struct pipe_transfer *xfer = NULL;
    const uint8_t *px = pipe_texture_map(pipe, tex, 0, 0, PIPE_MAP_READ, 0, 0, W, H, &xfer);
    if (!px) {
        say("FAIL: cannot map the target");
        return 1;
    }
    unsigned red = 0, blue_n = 0, other = 0;
    char row[W / 2 + 1];
    say("4. the target, every other pixel (R red, . blue, ? other), top row first:");
    for (int y = 0; y < H; y++) {
        const uint32_t *line = (const uint32_t *)(px + (size_t)y * xfer->stride);
        for (int x = 0; x < W; x++) {
            uint32_t p = line[x];                  /* bytes R, G, B, A */
            char c = p == 0xff0000ffu ? 'R' : p == 0xffff0000u ? '.' : '?';
            red += c == 'R';
            blue_n += c == '.';
            other += c == '?';
            if (!(x & 1))
                row[x / 2] = c;
        }
        row[W / 2] = 0;
        if (!(y & 1))
            say("   %s", row);
    }
    uint32_t corner = *(const uint32_t *)px, center = *(const uint32_t *)(px + (H / 2) * xfer->stride + (W / 2) * 4);
    say("   corner %08x, center %08x; %u red, %u blue, %u other of %u", corner, center, red, blue_n, other, W * H);
    pipe_texture_unmap(pipe, xfer);
    if (corner != 0xffff0000u || center != 0xff0000ffu || red < W * H / 5 || red > W * H / 2 || other > W * H / 50) {
        failures++;
        say("FAIL: the image is not a red triangle on blue");
    }

    /* 5: speed. 60 frames of clear + triangle on a 640x1136 target (the
     * screen's size), each flushed, the last one waited for. */
    uint64_t hz = 0;
    {
        struct drm_msm_param prm = { .pipe = MSM_PIPE_3D0, .param = MSM_PARAM_MAX_FREQ };
        if (!drmCommandWriteRead(fd, DRM_MSM_GET_PARAM, &prm, sizeof prm))
            hz = prm.value;
    }
    tmpl.width0 = 640;
    tmpl.height0 = 1136;
    struct pipe_resource *big = screen->resource_create(screen, &tmpl);
    struct pipe_surface *bsurf = big ? pipe->create_surface(pipe, big, &stmpl) : NULL;
    if (bsurf) {
        struct pipe_framebuffer_state bfb = { .width = 640, .height = 1136, .layers = 1, .nr_cbufs = 1 };
        bfb.cbufs[0] = bsurf;
        pipe->set_framebuffer_state(pipe, &bfb);
        struct pipe_viewport_state bvp = vp;
        bvp.scale[0] = bvp.translate[0] = 320;
        bvp.scale[1] = bvp.translate[1] = 568;
        pipe->set_viewport_states(pipe, 0, 1, &bvp);
        t0 = os_time_get_nano();
        struct pipe_fence_handle *bf = NULL;
        for (int i = 0; i < 60; i++) {
            pipe->clear(pipe, PIPE_CLEAR_COLOR0, NULL, &blue, 0, 0);
            util_draw_arrays(pipe, MESA_PRIM_TRIANGLES, 0, 3);
            if (bf)
                screen->fence_reference(screen, &bf, NULL);
            pipe->flush(pipe, &bf, 0);
        }
        bool bdone = bf && screen->fence_finish(screen, NULL, bf, 10000000000ull);
        double bms = ms_since(t0);
        say("5. GPU at %.1f MHz: 60 frames of 640x1136 (clear + triangle) in %.1f ms: %.1f ms a frame, %.0f fps%s",
            hz / 1e6, bms, bms / 60, 60000 / bms, bdone ? "" : " (last fence NOT signalled)");
        if (!bdone)
            failures++;
        screen->fence_reference(screen, &bf, NULL);
    } else {
        say("5. no 640x1136 target; speed test skipped");
    }

    pipe->destroy(pipe);
    screen->destroy(screen);
    say("gputri: %s (%d failures)", failures ? "FAILED" : "ALL OK", failures);
    fclose(out);
    return failures != 0;
}
