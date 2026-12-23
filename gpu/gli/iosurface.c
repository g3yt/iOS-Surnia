/*
 * IOSurface-backed textures and renderbuffers for surnia's GL engine (GPU
 * plan step 5: CoreAnimation on the GPU).
 *
 * OpenGLES's -[EAGLContext texImageIOSurface:target:internalFormat:width:
 * height:format:type:plane:invert:] (and attachImage:toCoreSurface:, which
 * CoreAnimation uses for layer contents and for the screen it renders into)
 * comes to the engine as two gliSetInteger calls (OpenGLES 10B329):
 *
 *   0x38e  {surface id, target, internal format, width, height, format,
 *           type, plane, 0}: back the texture (or renderbuffer) bound to
 *           target with the IOSurface; nonzero return = failure
 *   0x399  {target, invert}
 *
 * Apple's GPU samples and renders the surface's memory itself. Here, for
 * now, it is copies (the GPU cannot reach IOSurface memory yet):
 *
 *   - attach: the texture gets the surface's size and contents;
 *   - glBindTexture of a surface texture uploads it again when the surface
 *     changed since (IOSurfaceGetSeed);
 *   - a framebuffer with a surface texture or renderbuffer as colour
 *     attachment 0 that was bound for drawing is read back into the surface
 *     at the next glFlush / glFinish (CoreAnimation flushes once a frame,
 *     then hands the surface to the display).
 *
 * Rows: a surface's first row is the texture's row 0 (t = 0), as on Apple's
 * GPUs; "invert" flips that. Formats: 'BGRA' and the single-plane formats
 * OpenGLES maps (luminance, alpha, 565, ...); planar (YUV) not yet.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "gli_priv.h"
#include "pixconv.h"
#include "frontend/api.h"
#include "frontend/winsys_handle.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/u_inlines.h"
#include "xf86drm.h"

typedef struct __IOSurface *IOSurfaceRef;
IOSurfaceRef IOSurfaceLookup(uint32_t id);
size_t IOSurfaceGetWidth(IOSurfaceRef s);
size_t IOSurfaceGetHeight(IOSurfaceRef s);
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s);
size_t IOSurfaceGetBytesPerElement(IOSurfaceRef s);
uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef s);
uint32_t IOSurfaceGetSeed(IOSurfaceRef s);
void *IOSurfaceGetBaseAddress(IOSurfaceRef s);
int IOSurfaceLock(IOSurfaceRef s, uint32_t options, uint32_t *seed);
int IOSurfaceUnlock(IOSurfaceRef s, uint32_t options, uint32_t *seed);
void CFRelease(const void *cf);
#define kIOSurfaceLockReadOnly 1u

#define GL_TEXTURE_BINDING_2D_      0x8069
#define GL_RENDERBUFFER_            0x8D41
#define GL_RENDERBUFFER_BINDING_    0x8CA7
#define GL_FRAMEBUFFER_             0x8D40
#define GL_READ_FRAMEBUFFER_        0x8CA8
#define GL_DRAW_FRAMEBUFFER_        0x8CA9
#define GL_FRAMEBUFFER_BINDING_     0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING_ 0x8CAA
#define GL_COLOR_ATTACHMENT0_       0x8CE0
#define GL_BGRA_EXT_                0x80E1
#define GL_RGBA8_OES_               0x8058
#define GL_UNPACK_ROW_LENGTH_       0x0CF2
#define GL_PACK_ROW_LENGTH_         0x0D02
#define GL_UNSIGNED_INT_8_8_8_8_REV_ 0x8367

struct stex {
    void *share;                /* textures and renderbuffers live in the share group */
    GLenum target;              /* GL_TEXTURE_2D or GL_RENDERBUFFER */
    GLuint name;
    IOSurfaceRef s;
    uint32_t seed;              /* the surface's seed our texture matches */
    int w, h, bpe, invert, made;
    GLenum ifmt, fmt, type;     /* what glTexImage2D gets */
    int from555;                /* 16-bit surface behind a BGRA8888 texture (pixconv.h) */
    int blank;                  /* a layout we do not know: never read or written */
    /* as a render target: the framebuffer it is attached to, in which context */
    GLIContext fb_ctx;
    GLuint fbo;
    int dirty;
    uint32_t sid;               /* the IOSurface id */
    int scanout;                /* lives in a display flip buffer: never uploaded or read back */
    struct pipe_resource *res;  /* the surface's own memory (imported; scanout is set too) */
};

#define MAXSTEX 256
static struct stex tab[MAXSTEX];
static unsigned ntab;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned uploads, readbacks;
static double upload_ms, readback_ms;     /* totals since the last log line */
static double sum_t0, sum_up_ms, sum_rb_ms; /* the 5 s summary */
static unsigned sum_up, sum_rb, sum_rb_delete;
static unsigned sum_frames;                 /* frames ended (0x2c1) */
static double sum_wait_ms, max_wait_ms;     /* their wait for the GPU */
static double sum_flush_ms;                 /* of which Mesa's flush (CPU: commands, tiles, submit) */
/* Mesa freedreno's debug flags: FD_DBG_SYSMEM (bit 9) renders straight into
 * the target ("bypass") instead of tile by tile through GMEM. Run C13: 12-20
 * frames/s, 20-33 ms a frame waiting for the GPU. Run C14 alternated the
 * two every 5 s: equally slow (GPU 15-37 ms either way), sysmem with
 * artifacts, so Mesa's default (GMEM) stays; the mode is still logged. */
extern int fd_mesa_debug;
#define FD_DBG_SYSMEM_ (1 << 9)

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1e3 + tv.tv_usec / 1e3;
}

/* The engine's own entries of the slots it hooks, filled by gli_iosurface_fill. */
static void (*o_bind_texture)(GLIContext, GLenum, GLuint);
static void (*o_delete_textures)(GLIContext, GLsizei, const GLuint *);
static void (*o_finish)(GLIContext);
static void (*o_flush)(GLIContext);
static void (*o_bind_framebuffer)(GLIContext, GLenum, GLuint);
static void (*o_delete_framebuffers)(GLIContext, GLsizei, const GLuint *);
static void (*o_fb_texture2d)(GLIContext, GLenum, GLenum, GLenum, GLuint, GLint);
static void (*o_fb_renderbuffer)(GLIContext, GLenum, GLenum, GLenum, GLuint);

static _glapi_proc P(const char *name)
{
    return gli_proc(_mesa_glapi_get_proc_offset(name));
}

static GLint get_int(GLenum pname)
{
    GLint v = 0;
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(pname, &v);
    return v;
}

static struct stex *find(void *share, GLenum target, GLuint name)
{
    for (unsigned i = 0; i < ntab; i++)
        if (tab[i].s && tab[i].share == share && tab[i].name == name &&
            (tab[i].target == GL_RENDERBUFFER_) == (target == GL_RENDERBUFFER_))
            return &tab[i];
    return NULL;
}

static void drop(struct stex *t)
{
    if (t->res)
        pipe_resource_reference(&t->res, NULL);
    if (t->s)
        CFRelease(t->s);
    memset(t, 0, sizeof(*t));
}

/* The surface's pixels into the texture bound to t->target (rows flipped when
 * t->invert). The caller holds lock and has the texture bound. */
static void upload(struct stex *t)
{
    double t0 = now_ms();
    if (t->blank)
        return;
    if (IOSurfaceLock(t->s, kIOSurfaceLockReadOnly, NULL) != 0)
        return;
    const uint8_t *base = IOSurfaceGetBaseAddress(t->s);
    size_t bpr = IOSurfaceGetBytesPerRow(t->s);
    uint8_t *flip = NULL, *wide = NULL;
    int bpe = t->bpe;
    if (t->from555) {
        wide = malloc((size_t)t->w * 4u * (size_t)t->h);
        if (!wide) {
            IOSurfaceUnlock(t->s, kIOSurfaceLockReadOnly, NULL);
            return;
        }
        bgra_from_555((uint32_t *)(void *)wide, base, bpr, t->w, t->h);
        base = wide;
        bpr = (size_t)t->w * 4u;
        bpe = 4;
    }
    if (t->invert) {
        size_t row = (size_t)t->w * (size_t)bpe;
        flip = malloc(row * (size_t)t->h);
        if (flip) {
            for (int y = 0; y < t->h; y++)
                memcpy(flip + (size_t)y * row, base + (size_t)(t->h - 1 - y) * bpr, row);
            base = flip;
            bpr = row;
        }
    }
    GLint row_len = get_int(GL_UNPACK_ROW_LENGTH_), align = get_int(GL_UNPACK_ALIGNMENT);
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_UNPACK_ROW_LENGTH_, (GLint)(bpr / (size_t)bpe));
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_UNPACK_ALIGNMENT, 1);
    if (!t->made) {
        ((void (GLAPIENTRYP)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))P(
            "glTexImage2D"))(GL_TEXTURE_2D, 0, (GLint)t->ifmt, t->w, t->h, 0, t->fmt, t->type, base);
        t->made = 1;
    } else {
        ((void (GLAPIENTRYP)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))P(
            "glTexSubImage2D"))(GL_TEXTURE_2D, 0, 0, 0, t->w, t->h, t->fmt, t->type, base);
    }
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_UNPACK_ROW_LENGTH_, row_len);
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_UNPACK_ALIGNMENT, align);
    IOSurfaceUnlock(t->s, kIOSurfaceLockReadOnly, NULL);
    free(flip);
    free(wide);
    t->seed = IOSurfaceGetSeed(t->s);
    upload_ms += now_ms() - t0;
    sum_up_ms += now_ms() - t0;
    sum_up++;
    if (uploads++ < 8 || uploads % 500 == 0) {
        gli_log("iosurface: upload %u: %s %u, %dx%d, format %#x/%#x, seed %u; %.1f ms in uploads since the last", uploads,
                t->target == GL_RENDERBUFFER_ ? "renderbuffer" : "texture", t->name, t->w, t->h, t->fmt, t->type, t->seed,
                upload_ms);
        upload_ms = 0;
    }
}

/* The framebuffer's colour into the surface (current context = t->fb_ctx). */
static void readback(struct stex *t)
{
    if (t->from555 || t->blank)     /* 4 bytes a pixel would not fit the surface */
        return;
    double t0 = now_ms();
    GLint prev = get_int(GL_READ_FRAMEBUFFER_BINDING_), row_len = get_int(GL_PACK_ROW_LENGTH_),
          align = get_int(GL_PACK_ALIGNMENT);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_READ_FRAMEBUFFER_, t->fbo);
    if (IOSurfaceLock(t->s, 0, NULL) == 0) {
        uint8_t *base = IOSurfaceGetBaseAddress(t->s);
        size_t bpr = IOSurfaceGetBytesPerRow(t->s), row = (size_t)t->w * (size_t)t->bpe;
        uint8_t *tmp = t->invert ? malloc(row * (size_t)t->h) : NULL;
        ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ROW_LENGTH_,
                                                              tmp ? t->w : (GLint)(bpr / (size_t)t->bpe));
        ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ALIGNMENT, 1);
        GLenum fmt = t->fmt, type = t->type;
        ((void (GLAPIENTRYP)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))P("glReadPixels"))(
            0, 0, t->w, t->h, fmt, type, tmp ? tmp : base);
        if (tmp) {
            for (int y = 0; y < t->h; y++)
                memcpy(base + (size_t)y * bpr, tmp + (size_t)(t->h - 1 - y) * row, row);
            free(tmp);
        }
        IOSurfaceUnlock(t->s, 0, NULL);
        t->seed = IOSurfaceGetSeed(t->s);      /* our own write: no upload for it */
    }
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ROW_LENGTH_, row_len);
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ALIGNMENT, align);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_READ_FRAMEBUFFER_, (GLuint)prev);
    readback_ms += now_ms() - t0;
    sum_rb_ms += now_ms() - t0;
    sum_rb++;
    if (readbacks++ < 8 || readbacks % 300 == 0) {
        gli_log("iosurface: readback %u: framebuffer %u -> %dx%d surface, seed %u; %.1f ms in readbacks since the last",
                readbacks, t->fbo, t->w, t->h, t->seed, readback_ms);
        readback_ms = 0;
    }
}

/*
 * Scan-out (GPU plan step 5, native): backboardd's display surfaces are
 * rendered straight into msmfb's flip buffers, which the display scans out:
 * no readback, no copy at the swap. When a display-sized 'BGRA' surface
 * becomes a framebuffer's colour attachment, the kernel pairs it with a flip
 * buffer (MSMGPU_SEL_GEM_SCANOUT: a buffer handle for that memory); the
 * engine wraps the handle as a Mesa resource and binds it to the texture
 * through the EGLImage path (glEGLImageTargetTexture2DOES with one of
 * scans[] as the image). Each later texture of the same surface binds the
 * same resource, so a surface's pixels persist from frame to frame as
 * CoreAnimation expects. msmfb flips to the paired buffer at that surface's
 * swap; the frame's end (0x2c1) waits for the GPU first.
 */
#define MSMGPU_SEL_GEM_SCANOUT 0x42
struct msmgpu_scanout {                 /* kext/msmaudio/msmdrm.h */
    uint32_t surface_id, handle, pitch, width, height, index;
};
/* Pipelined frames (run C19): op 0 waits until flip buffer `index` is off
 * the screen and the previous frame's flip is done; op 1 marks the frame
 * just submitted for it, and msmfb flips when the GPU has finished it. */
#define MSMGPU_SEL_SCANOUT_SYNC 0x43
struct msmgpu_scanout_sync {
    uint32_t index, op;
};
static int pipelined = -1;      /* -1: not yet checked */
static struct scan {
    uint32_t sid;
    struct pipe_resource *res;
    unsigned shown;             /* the frame it was last shown at */
} scans[2];
/* The image for an imported surface, while it is being bound (lock held). */
static struct scan imported;
/* Surfaces seen as the screen at a frame's end (0x2c1): only those are
 * scanned out. CoreAnimation also renders full-screen surfaces it never
 * shows (run C7: surface 67 took a flip buffer from the screen's surface 1,
 * whose textures went on drawing into it, and the screen went back to
 * copies). */
static uint32_t displayed[4];
static unsigned frames;
/* The full-screen surface last attached for drawing, per frame: at the
 * frame's end, the screen (CoreAnimation renders it last; its framebuffer
 * is unbound by then, run C8). */
static uint32_t last_target;
static GLuint last_target_tex;
static GLIContext last_target_ctx;
/* The flip-buffer surface last bound for drawing in this frame: the screen,
 * whatever else was drawn off screen after it. */
static uint32_t last_scan;
static GLIContext last_scan_ctx;
static int scan_failed;                 /* the kernel or Mesa said no: copies from then on */

bool gli_iosurface_get_image(struct pipe_frontend_screen *fs, void *image, struct st_egl_image *out)
{
    struct scan *sc = image;
    if (sc != &scans[0] && sc != &scans[1] && sc != &imported)
        return false;
    if (!sc->res)
        return false;
    pipe_resource_reference(&out->texture, sc->res);    /* the caller drops it */
    out->format = sc->res->format;
    out->level = 0;
    out->layer = 0;
    out->internalformat = GL_RGBA;
    return true;
}

bool gli_iosurface_validate_image(struct pipe_frontend_screen *fs, void *image)
{
    return (image == &scans[0] && scans[0].res) || (image == &scans[1] && scans[1].res) ||
           (image == &imported && imported.res);
}

static int was_displayed(uint32_t sid)
{
    for (int i = 0; i < 4; i++)
        if (sid && displayed[i] == sid)
            return 1;
    return 0;
}

static void note_displayed(uint32_t sid)
{
    if (!sid || was_displayed(sid))
        return;
    memmove(&displayed[1], &displayed[0], sizeof displayed - sizeof displayed[0]);
    displayed[0] = sid;
}

/* The texture bound to GL_TEXTURE_2D gets storage of its own again, with the
 * surface's pixels (it was the flip buffer). Lock held. */
static void unbind_scanout(struct stex *t)
{
    t->scanout = 0;
    t->made = 0;
    upload(t);
}

static struct scan *scan_of(uint32_t sid)
{
    for (int k = 0; k < 2; k++)
        if (sid && scans[k].sid == sid && scans[k].res)
            return &scans[k];
    return NULL;
}

/* Pairs surface sid (w x h) with a flip buffer; the scan entry, or NULL. */
static struct scan *scan_claim(void *share, uint32_t sid, int w, int h)
{
    struct scan *sc = scan_of(sid);
    if (sc || scan_failed)
        return sc;
    static int checked;
    if (!checked++ && access("/private/var/surnia-gl-noscanout", F_OK) == 0) {
        gli_log("iosurface: scan-out off (/private/var/surnia-gl-noscanout)");
        scan_failed = 1;
        return NULL;
    }
    struct pipe_screen *ps = gli_pipe_screen();
    if (!ps || gli_drm_fd() < 0)
        return NULL;
    /* new: the buffer whose surface was shown least recently (or none) */
    unsigned want = !scans[0].res ? 0 : !scans[1].res ? 1 : scans[0].shown <= scans[1].shown ? 0 : 1;
    struct msmgpu_scanout req = { .surface_id = sid, .width = (uint32_t)w, .height = (uint32_t)h, .index = want };
    int rc = drmCommandWriteRead(gli_drm_fd(), MSMGPU_SEL_GEM_SCANOUT, &req, sizeof req);
    if (rc) {
        static int said;
        if (!said++)
            gli_log("iosurface: surface %u (%dx%d): no scan-out (%d)", sid, w, h, rc);
        return NULL;            /* not the display's size: an ordinary surface */
    }
    struct pipe_resource tmpl;
    memset(&tmpl, 0, sizeof tmpl);
    tmpl.target = PIPE_TEXTURE_2D;
    tmpl.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    tmpl.width0 = (uint32_t)w;
    tmpl.height0 = (uint16_t)h;
    tmpl.depth0 = 1;
    tmpl.array_size = 1;
    tmpl.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED;
    struct winsys_handle wh;
    memset(&wh, 0, sizeof wh);
    wh.type = WINSYS_HANDLE_TYPE_KMS;
    wh.handle = req.handle;
    wh.stride = req.pitch;
    wh.offset = 0;
    wh.modifier = 0;            /* DRM_FORMAT_MOD_LINEAR */
    struct pipe_resource *res = ps->resource_from_handle(ps, &tmpl, &wh, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
    if (!res) {
        gli_log("iosurface: Mesa would not take flip buffer %u (pitch %u): copies instead", req.index, req.pitch);
        scan_failed = 1;
        return NULL;
    }
    sc = &scans[req.index & 1u];
    if (sc->res) {
        /* The buffer had another surface: that one's textures get their own
         * storage back (the ones this share group can reach), else they
         * would go on drawing into the buffer. */
        GLint prev = get_int(GL_TEXTURE_BINDING_2D_);
        unsigned moved = 0, stuck = 0;
        for (unsigned i = 0; i < ntab; i++) {
            struct stex *o = &tab[i];
            if (!o->s || o->sid != sc->sid || !o->scanout)
                continue;
            if (o->share == share) {
                ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindTexture"))(GL_TEXTURE_2D, o->name);
                unbind_scanout(o);
                moved++;
            } else {
                o->scanout = 0;
                stuck++;
            }
        }
        ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindTexture"))(GL_TEXTURE_2D, (GLuint)prev);
        gli_log("iosurface: flip buffer %u: surface %u leaves it for %u (%u textures moved, %u not reachable)",
                req.index, sc->sid, sid, moved, stuck);
        pipe_resource_reference(&sc->res, NULL);
    }
    sc->sid = sid;
    sc->res = res;
    sc->shown = frames;
    gli_log("iosurface: surface %u (%dx%d) renders into flip buffer %u (pitch %u, handle %u): no copies",
            sid, w, h, req.index, req.pitch, req.handle);
    return sc;
}

/* The texture bound to GL_TEXTURE_2D becomes the scan-out memory. */
static int bind_scanout(struct stex *t, struct scan *sc)
{
    /* errors still pending are CoreAnimation's (its "rendering error 500"
     * is one; run C7 took that one for ours) */
    GLenum (GLAPIENTRYP get_error)(void) = (GLenum (GLAPIENTRYP)(void))P("glGetError");
    for (int i = 0; i < 8 && get_error(); i++)
        ;
    ((void (GLAPIENTRYP)(GLenum, void *))P("glEGLImageTargetTexture2DOES"))(GL_TEXTURE_2D, sc);
    GLenum e = get_error();
    if (e) {
        gli_log("iosurface: glEGLImageTargetTexture2DOES: error %#x: copies instead", e);
        scan_failed = 1;
        return -1;
    }
    t->scanout = 1;
    t->made = 1;
    return 0;
}

/*
 * Import (GPU plan N2, N4): the surface's own memory as a Mesa resource, so
 * the app's GPU work draws into it and backboardd's samples it, with no
 * readback and no upload. The kernel takes a surface for reading only when
 * some GPU draws into it. Both sides use one ring, so an app's frame,
 * submitted before its swap, is drawn before backboardd's that shows it.
 */
#define MSMGPU_SEL_GEM_IMPORT 0x44
struct msmgpu_import {                  /* kext/msmaudio/msmdrm.h */
    uint32_t surface_id, write;
    uint32_t handle, pitch, width, height;
};

/* Drawing (write): the picture is to be w x h, which every later reader of the
 * surface is told. Reading: at most w x h; *smaller: less than that. */
static struct pipe_resource *import_surface(uint32_t sid, int w, int h, int write, int *smaller)
{
    static int off = -1;
    if (off < 0 && (off = access("/private/var/surnia-gl-noimport", F_OK) == 0))
        gli_log("iosurface: import off (/private/var/surnia-gl-noimport)");
    struct pipe_screen *ps = gli_pipe_screen();
    if (off || !ps || gli_drm_fd() < 0)
        return NULL;
    struct msmgpu_import req = { .surface_id = sid, .write = (uint32_t)write,
                                .width = write ? (uint32_t)w : 0, .height = write ? (uint32_t)h : 0 };
    int rc = drmCommandWriteRead(gli_drm_fd(), MSMGPU_SEL_GEM_IMPORT, &req, sizeof req);
    if (rc) {
        if (write)
            gli_log("iosurface: surface %u (%dx%d): the GPU cannot draw into it (%d): copies", sid, w, h, rc);
        return NULL;
    }
    if (write) {
        *smaller = req.width == (uint32_t)w && req.height == (uint32_t)h;   /* kept as asked */
    } else {
        *smaller = req.width < (uint32_t)w || req.height < (uint32_t)h;
        if (*smaller) {
            w = (int)req.width;
            h = (int)req.height;
        }
    }
    struct pipe_resource tmpl;
    memset(&tmpl, 0, sizeof tmpl);
    tmpl.target = PIPE_TEXTURE_2D;
    tmpl.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    tmpl.width0 = (uint32_t)w;
    tmpl.height0 = (uint16_t)h;
    tmpl.depth0 = 1;
    tmpl.array_size = 1;
    tmpl.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHARED;
    struct winsys_handle wh;
    memset(&wh, 0, sizeof wh);
    wh.type = WINSYS_HANDLE_TYPE_KMS;
    wh.handle = req.handle;
    wh.stride = req.pitch;
    struct pipe_resource *res = NULL;
    if ((uint32_t)w <= req.width && (uint32_t)h <= req.height)
        res = ps->resource_from_handle(ps, &tmpl, &wh, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
    if (!res) {
        struct drm_gem_close cl = { .handle = req.handle };
        drmIoctl(gli_drm_fd(), DRM_IOCTL_GEM_CLOSE, &cl);
        gli_log("iosurface: Mesa would not take surface %u (%dx%d of %ux%u, pitch %u)", sid, w, h, req.width,
                req.height, req.pitch);
    }
    return res;
}

/* res becomes the texture bound to GL_TEXTURE_2D. Lock held. 0 = done. */
static int bind_import(struct pipe_resource *res)
{
    GLenum (GLAPIENTRYP get_error)(void) = (GLenum (GLAPIENTRYP)(void))P("glGetError");
    for (int i = 0; i < 8 && get_error(); i++)
        ;
    imported.res = res;
    ((void (GLAPIENTRYP)(GLenum, void *))P("glEGLImageTargetTexture2DOES"))(GL_TEXTURE_2D, &imported);
    imported.res = NULL;
    GLenum e = get_error();
    if (e)
        gli_log("iosurface: import: glEGLImageTargetTexture2DOES: error %#x", e);
    return e ? -1 : 0;
}

void gli_iosurface_rb(struct pipe_resource *res)
{
    pthread_mutex_lock(&lock);
    imported.res = res;
    ((void (GLAPIENTRYP)(GLenum, void *))P("glEGLImageTargetRenderbufferStorageOES"))(GL_RENDERBUFFER_, &imported);
    imported.res = NULL;
    pthread_mutex_unlock(&lock);
}

int gli_iosurface_target(uint32_t sid, int w, int h, int *sw, int *sh, struct pipe_resource **res)
{
    int kept = 0;
    pthread_mutex_lock(&lock);
    *res = import_surface(sid, *sw, *sh, 1, &kept);
    if (*res && !kept && (*sw != w || *sh != h)) {      /* readers would take it for w x h */
        pipe_resource_reference(res, NULL);
        *sw = w;
        *sh = h;
        *res = import_surface(sid, w, h, 1, &kept);
    }
    int ok = *res && !bind_import(*res);
    if (*res && !ok)
        pipe_resource_reference(res, NULL);
    pthread_mutex_unlock(&lock);
    return ok;
}

/* A shown full-screen surface's texture t becomes (or stays) its flip
 * buffer. Lock held, context c current. */
static void try_scanout(GLIContext c, struct stex *t)
{
    if (t->scanout || t->fmt != GL_BGRA_EXT_ || t->w < 320 || t->h < 320 || scan_failed)
        return;
    int fresh = !scan_of(t->sid);
    struct scan *sc = scan_claim(gli_share_of(c), t->sid, t->w, t->h);
    if (!sc)
        return;
    GLint prev = get_int(GL_TEXTURE_BINDING_2D_);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindTexture"))(GL_TEXTURE_2D, t->name);
    /* a newly paired buffer starts with the surface's pixels: CoreAnimation
     * redraws only what changed. Framebuffers with the texture attached
     * follow it (Mesa's _mesa_update_fbo_texture). */
    if (!bind_scanout(t, sc) && fresh)
        upload(t);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindTexture"))(GL_TEXTURE_2D, (GLuint)prev);
}

/* gliSetInteger 0x38e. 0 = done (OpenGLES's test is "nonzero failed"). */
int gli_iosurface_attach(GLIContext c, const GLint *v)
{
    uint32_t id = (uint32_t)v[0];
    GLenum target = (GLenum)v[1], ifmt = (GLenum)v[2], fmt = (GLenum)v[5], type = (GLenum)v[6];
    int w = v[3], h = v[4], plane = v[7], smaller = 0;
    gli_enter(c);
    if (plane != 0) {
        gli_log("iosurface: surface %u plane %d: planar surfaces not yet", id, plane);
        return 1;
    }
    if (target != GL_TEXTURE_2D && target != GL_RENDERBUFFER_) {
        gli_log("iosurface: surface %u: target %#x not yet", id, target);
        return 1;
    }
    IOSurfaceRef s = IOSurfaceLookup(id);
    if (!s) {
        gli_log("iosurface: no surface %u", id);
        return 1;
    }
    GLuint name = (GLuint)get_int(target == GL_RENDERBUFFER_ ? GL_RENDERBUFFER_BINDING_ : GL_TEXTURE_BINDING_2D_);
    void *share = gli_share_of(c);
    pthread_mutex_lock(&lock);
    struct stex *t = find(share, target, name);
    if (t)
        drop(t);
    else {
        for (unsigned i = 0; i < ntab && !t; i++)
            if (!tab[i].s)
                t = &tab[i];
        if (!t && ntab < MAXSTEX)
            t = &tab[ntab++];
    }
    if (!t) {
        pthread_mutex_unlock(&lock);
        CFRelease(s);
        gli_log("iosurface: table full (%u)", MAXSTEX);
        return 1;
    }
    t->share = share;
    t->target = target;
    t->name = name;
    t->s = s;
    t->sid = id;
    t->w = w;
    t->h = h;
    t->bpe = (int)IOSurfaceGetBytesPerElement(s);
    if (fmt == GL_BGRA_EXT_) {
        /* 'BGRA' (OpenGLES: RGBA or RGBA8, BGRA, 8888_REV): Mesa's ES BGRA8888. */
        t->ifmt = GL_BGRA_EXT_;
        t->fmt = GL_BGRA_EXT_;
        t->type = GL_UNSIGNED_BYTE;
        /* ... unless the surface has two bytes a pixel: reading four ran off
         * its end and crashed backboardd (wallpaper page, 2026-12-22). */
        if (t->bpe != 4) {
            t->from555 = t->bpe == 2 && IOSurfaceGetPixelFormat(s) == 0x4c353535u;     /* 'L555' */
            t->blank = !t->from555;
        }
    } else {
        t->ifmt = fmt;          /* ES: unsized internal format = format */
        t->fmt = fmt;
        t->type = type;
    }
    if (target == GL_RENDERBUFFER_) {
        ((void (GLAPIENTRYP)(GLenum, GLenum, GLsizei, GLsizei))P("glRenderbufferStorage"))(
            GL_RENDERBUFFER_, fmt == GL_BGRA_EXT_ ? GL_RGBA8_OES_ : ifmt, w, h);
        t->made = 1;
        t->seed = IOSurfaceGetSeed(s);
    } else {
        struct scan *sc = t->fmt == GL_BGRA_EXT_ && t->bpe == 4 ? scan_of(id) : NULL;
        if (!sc && t->fmt == GL_BGRA_EXT_ && t->bpe == 4 && (t->res = import_surface(id, w, h, 0, &smaller))) {
            if (bind_import(t->res))
                pipe_resource_reference(&t->res, NULL);
            else
                t->scanout = t->made = 1;
        }
        gli_direct_smooth(t->res && smaller);
        if (!t->res && (!sc || bind_scanout(t, sc)))
            upload(t);
    }
    int direct = t->res != NULL;
    pthread_mutex_unlock(&lock);
    gli_log("iosurface: surface %u ('%c%c%c%c', %dx%d, %zu bytes a row) backs %s %u (gl %#x/%#x/%#x)%s", id,
            (char)(IOSurfaceGetPixelFormat(s) >> 24), (char)(IOSurfaceGetPixelFormat(s) >> 16),
            (char)(IOSurfaceGetPixelFormat(s) >> 8), (char)IOSurfaceGetPixelFormat(s), w, h,
            IOSurfaceGetBytesPerRow(s), target == GL_RENDERBUFFER_ ? "renderbuffer" : "texture", name, ifmt, fmt, type,
            direct ? smaller ? ", read in place (a smaller picture)" : ", read in place" : t->from555 ? ", 16 bits widened" : t->blank ? ": LAYOUT NOT KNOWN, left blank" : "");
    return 0;
}

/* gliSetInteger 0x399 {target, invert}: for what target has bound. */
int gli_iosurface_invert(GLIContext c, const GLint *v)
{
    GLenum target = (GLenum)v[0];
    gli_enter(c);
    GLuint name = (GLuint)get_int(target == GL_RENDERBUFFER_ ? GL_RENDERBUFFER_BINDING_ : GL_TEXTURE_BINDING_2D_);
    pthread_mutex_lock(&lock);
    struct stex *t = find(gli_share_of(c), target, name);
    if (t && t->invert != (v[1] != 0)) {
        t->invert = v[1] != 0;
        if (t->res)
            gli_log("iosurface: surface %u is imported and wanted inverted: shown upside down", t->sid);
        else if (target != GL_RENDERBUFFER_)
            upload(t);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

/* ---- the hooked dispatch entries ---- */

static void h_bind_texture(GLIContext c, GLenum target, GLuint name)
{
    o_bind_texture(c, target, name);
    if (target != GL_TEXTURE_2D || !name || !ntab)
        return;
    pthread_mutex_lock(&lock);
    struct stex *t = find(gli_share_of(c), target, name);
    if (t && !t->scanout && IOSurfaceGetSeed(t->s) != t->seed)
        upload(t);
    pthread_mutex_unlock(&lock);
}

static void h_delete_textures(GLIContext c, GLsizei n, const GLuint *names)
{
    if (ntab && names) {
        gli_enter(c);
        pthread_mutex_lock(&lock);
        for (GLsizei i = 0; i < n; i++) {
            struct stex *t = find(gli_share_of(c), GL_TEXTURE_2D, names[i]);
            if (!t)
                continue;
            if (t->dirty && t->fb_ctx == c && !t->scanout) {
                readback(t);    /* drawn, not flushed yet: deliver it before it goes */
                sum_rb_delete++;
            }
            drop(t);
        }
        pthread_mutex_unlock(&lock);
    }
    o_delete_textures(c, n, names);
}

/* Colour attachment 0 of the framebuffer bound to target is now name
 * (texture or renderbuffer): remember it when that is a surface. */
static void note_attachment(GLIContext c, GLenum fb_target, GLenum attachment, GLenum target, GLuint name)
{
    if (attachment != GL_COLOR_ATTACHMENT0_)
        return;
    GLuint fbo = (GLuint)get_int(fb_target == GL_READ_FRAMEBUFFER_ ? GL_READ_FRAMEBUFFER_BINDING_
                                                                   : GL_FRAMEBUFFER_BINDING_);
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < ntab; i++)
        if (tab[i].s && tab[i].fb_ctx == c && tab[i].fbo == fbo) {
            tab[i].fb_ctx = NULL;
            tab[i].fbo = 0;
            tab[i].dirty = 0;
        }
    struct stex *t = name ? find(gli_share_of(c), target, name) : NULL;
    if (t) {
        t->fb_ctx = c;
        t->fbo = fbo;
        t->dirty = 1;
    }
    pthread_mutex_unlock(&lock);
}

/* t is about to be drawn into. Lock held. */
static void note_target(GLIContext c, const struct stex *t)
{
    if (t->target != GL_TEXTURE_2D || t->fmt != GL_BGRA_EXT_ || t->w < 320 || t->h < 320)
        return;
    last_target = t->sid;
    last_target_tex = t->name;
    last_target_ctx = c;
    if (t->scanout && !t->res) {
        last_scan = t->sid;
        last_scan_ctx = c;
    }
}

static void h_fb_texture2d(GLIContext c, GLenum fb_target, GLenum attachment, GLenum textarget, GLuint tex,
                           GLint level)
{
    /* A display-sized 'BGRA' surface drawn into: render it where the
     * display reads it (scan-out above), before the attachment is made. */
    if (ntab && tex && attachment == GL_COLOR_ATTACHMENT0_ && textarget == GL_TEXTURE_2D && !scan_failed) {
        gli_enter(c);
        pthread_mutex_lock(&lock);
        struct stex *t = find(gli_share_of(c), GL_TEXTURE_2D, tex);
        if (t && was_displayed(t->sid))
            try_scanout(c, t);
        if (t)
            note_target(c, t);
        pthread_mutex_unlock(&lock);
    }
    o_fb_texture2d(c, fb_target, attachment, textarget, tex, level);
    if (ntab)
        note_attachment(c, fb_target, attachment, GL_TEXTURE_2D, tex);
}

static void h_fb_renderbuffer(GLIContext c, GLenum fb_target, GLenum attachment, GLenum rb_target, GLuint rb)
{
    o_fb_renderbuffer(c, fb_target, attachment, rb_target, rb);
    if (ntab)
        note_attachment(c, fb_target, attachment, GL_RENDERBUFFER_, rb);
}

static void h_delete_framebuffers(GLIContext c, GLsizei n, const GLuint *names)
{
    if (ntab && names) {
        gli_enter(c);
        pthread_mutex_lock(&lock);
        for (GLsizei i = 0; i < n; i++)
            for (unsigned k = 0; k < ntab; k++) {
                struct stex *t = &tab[k];
                if (!t->s || t->fb_ctx != c || t->fbo != names[i] || !names[i])
                    continue;
                if (t->dirty && !t->scanout) {
                    readback(t);
                    sum_rb_delete++;
                }
                t->fb_ctx = NULL;
                t->fbo = 0;
                t->dirty = 0;
            }
        pthread_mutex_unlock(&lock);
    }
    o_delete_framebuffers(c, n, names);
}

static void h_bind_framebuffer(GLIContext c, GLenum target, GLuint fbo)
{
    o_bind_framebuffer(c, target, fbo);
    if (!fbo || !ntab || target == GL_READ_FRAMEBUFFER_)
        return;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < ntab; i++)
        if (tab[i].s && tab[i].fb_ctx == c && tab[i].fbo == fbo) {
            tab[i].dirty = 1;
            note_target(c, &tab[i]);
        }
    pthread_mutex_unlock(&lock);
}

/* Drawn-to surfaces of context c back into their memory. */
static void write_back(GLIContext c)
{
    if (!ntab)
        return;
    gli_enter(c);
    pthread_mutex_lock(&lock);
    GLuint draw = 0;
    int got_draw = 0;
    for (unsigned i = 0; i < ntab; i++) {
        struct stex *t = &tab[i];
        if (!t->s || t->fb_ctx != c || !t->dirty)
            continue;
        if (!got_draw) {
            draw = (GLuint)get_int(GL_FRAMEBUFFER_BINDING_);
            got_draw = 1;
        }
        if (!t->scanout)
            readback(t);
        t->dirty = draw == t->fbo;      /* still the draw target: more may come */
    }
    double now = now_ms();
    if (!sum_t0)
        sum_t0 = now;
    else if (now - sum_t0 >= 5000) {
        double s = (now - sum_t0) / 1e3;
        gli_log("iosurface: last %.1f s (%s): %u frames (%.1f/s); at a frame's end %.1f ms average (flush %.1f, GPU "
                "%.1f), %.1f ms longest",
                s, (fd_mesa_debug & FD_DBG_SYSMEM_) ? "sysmem" : "gmem", sum_frames, sum_frames / s,
                sum_frames ? sum_wait_ms / sum_frames : 0.0, sum_frames ? sum_flush_ms / sum_frames : 0.0,
                sum_frames ? (sum_wait_ms - sum_flush_ms) / sum_frames : 0.0, max_wait_ms);
        static struct surnia_fd_stats f0;
        static unsigned c0;
        gli_log("iosurface: %u passes (%u untiled), %u draws, %u loads of the old picture, %u fast clears",
                surnia_fd.passes - f0.passes, surnia_fd.bypass - f0.bypass, surnia_fd.draws - f0.draws,
                surnia_fd.colour_loads - f0.colour_loads, surnia_fast_clears - c0);
        f0 = surnia_fd;
        c0 = surnia_fast_clears;
        sum_frames = 0;
        sum_wait_ms = max_wait_ms = sum_flush_ms = 0;
        gli_log("iosurface: last %.1f s: %u readbacks (%.1f/s, %.1f ms each, %u at a delete), %u uploads (%.1f ms each); "
                "%.0f%% of the time copying",
                s, sum_rb, sum_rb / s, sum_rb ? sum_rb_ms / sum_rb : 0.0, sum_rb_delete, sum_up,
                sum_up ? sum_up_ms / sum_up : 0.0, (sum_rb_ms + sum_up_ms) / (now - sum_t0) * 100);
        sum_t0 = now;
        sum_rb = sum_up = sum_rb_delete = 0;
        sum_rb_ms = sum_up_ms = 0;
    }
    pthread_mutex_unlock(&lock);
}

static void h_flush(GLIContext c)
{
    write_back(c);
    o_flush(c);
}

static void h_finish(GLIContext c)
{
    write_back(c);
    o_finish(c);
}

/*
 * gliSetInteger 0x2c1, OpenGLES's swapNotification:forTransaction:onLayer:
 * (and sendNotification:, for IOSurfaceAccelerator tokens): {framebuffer id,
 * swap token, layer}. CoreAnimation sends it at the end of each frame
 * instead of a glFlush: Apple's driver submits the frame there and signals
 * the display's swap when the GPU is done. Here: the frame goes to the GPU
 * and drawn surfaces are delivered before this returns, ahead of the swap
 * (msmfb flips at SwapEnd and needs no signal).
 */
void gli_iosurface_end_frame(GLIContext c, const GLint *v)
{
    static unsigned n;
    if (n++ < 4 || n % 1000 == 0)
        gli_log("iosurface: end of frame %u (framebuffer %d, token %d, layer %d)", n, v[0], v[1], v[2]);
    gli_enter(c);
    /* the full-screen surface drawn into last is the one about to be shown */
    pthread_mutex_lock(&lock);
    frames++;
    /* framebuffer still bound from the frame before: no bind told us */
    for (unsigned i = 0; i < ntab && !(last_target && last_target_ctx == c); i++)
        if (tab[i].s && tab[i].fb_ctx == c && tab[i].dirty)
            note_target(c, &tab[i]);
    uint32_t shown = last_target && last_target_ctx == c ? last_target : 0;
    GLuint shown_tex = last_target_tex;
    if (last_scan && last_scan_ctx == c)
        shown = last_scan;
    last_scan = 0;
    if (shown) {
        if (!was_displayed(shown))
            gli_log("iosurface: surface %u is shown (frame %u)", shown, frames);
        note_displayed(shown);
        for (int k = 0; k < 2; k++)
            if (scans[k].res && scans[k].sid == shown)
                scans[k].shown = frames;
    }
    last_target = 0;
    pthread_mutex_unlock(&lock);
    write_back(c);
    /* After the readback (this frame's pixels are in the surface): the
     * shown surface's texture moves into its flip buffer, starting with
     * those pixels. CoreAnimation keeps its framebuffers, so the attach
     * (h_fb_texture2d) may never come again (run C9). */
    if (shown) {
        pthread_mutex_lock(&lock);
        struct stex *t = find(gli_share_of(c), GL_TEXTURE_2D, shown_tex);
        if (t && t->sid == shown)     /* not when shown is a scan-out surface already */
            try_scanout(c, t);
        pthread_mutex_unlock(&lock);
    }
    /* A scan-out frame must be finished before msmfb flips to it. Pipelined
     * (the default): the frame goes to the GPU once its buffer is off the
     * screen, and msmfb flips when the GPU is done, so the CPU builds the
     * next frame while the GPU draws this one. Otherwise glFinish here, which
     * kept the CPU idle for the GPU's 15-37 ms each frame (runs C13-C18). */
    if (pipelined < 0) {
        pipelined = access("/private/var/surnia-gl-nopipeline", F_OK) != 0;
        gli_log("iosurface: scan-out frames %s", pipelined ? "pipelined (flip when the GPU is done)"
                                                           : "finished before the swap (glFinish)");
    }
    int k = -1;
    if (shown && pipelined == 1)
        for (int i = 0; i < 2; i++)
            if (scans[i].res && scans[i].sid == shown)
                k = i;
    double w0 = now_ms();
    if (k >= 0) {
        struct msmgpu_scanout_sync ss = { .index = (uint32_t)k, .op = 0 };
        if (drmCommandWrite(gli_drm_fd(), MSMGPU_SEL_SCANOUT_SYNC, &ss, sizeof ss)) {
            gli_log("iosurface: scan-out sync refused: frames finished before the swap from now on");
            pipelined = 0;
            k = -1;
        }
    }
    double f0 = now_ms();
    ((void (GLAPIENTRYP)(void))P("glFlush"))();
    sum_flush_ms += now_ms() - f0;
    if (k >= 0) {
        struct msmgpu_scanout_sync ss = { .index = (uint32_t)k, .op = 1 };
        if (drmCommandWrite(gli_drm_fd(), MSMGPU_SEL_SCANOUT_SYNC, &ss, sizeof ss)) {
            pipelined = 0;
            ((void (GLAPIENTRYP)(void))P("glFinish"))();
        }
    } else if (scans[0].res || scans[1].res) {
        ((void (GLAPIENTRYP)(void))P("glFinish"))();
    }
    double w = now_ms() - w0;
    sum_frames++;
    sum_wait_ms += w;
    if (w > max_wait_ms)
        max_wait_ms = w;
}

/* Called by gli_fill_dispatch's caller after the dispatch is filled. */
void gli_iosurface_fill(void **d)
{
#define HOOK(slot, orig, hook)                                                                                         \
    do {                                                                                                               \
        if (!orig)                                                                                                     \
            orig = (__typeof__(orig))d[slot];                                                                          \
        d[slot] = (void *)hook;                                                                                        \
    } while (0)
    HOOK(5, o_bind_texture, h_bind_texture);
    HOOK(59, o_delete_textures, h_delete_textures);
    HOOK(89, o_finish, h_finish);
    HOOK(90, o_flush, h_flush);
    HOOK(672, o_bind_framebuffer, h_bind_framebuffer);
    HOOK(673, o_delete_framebuffers, h_delete_framebuffers);
    HOOK(677, o_fb_texture2d, h_fb_texture2d);
    HOOK(679, o_fb_renderbuffer, h_fb_renderbuffer);
#undef HOOK
}
