/*
 * surnia's GL engine for iOS 6 (GPU plan step 4): what OpenGLES.framework
 * loads in place of Apple's GLEngine, with Mesa's GL ES (state tracker +
 * freedreno on the Adreno 306) behind it.
 *
 * OpenGLES (10B329) dlopens <framework>/GLEngine.bundle/<name>; tools/
 * cache_patch.py changes <name> from GLEngine to SurniaGL in the shared cache,
 * and this library is installed at that path. The ABI (docs/GPU-PLAN.md,
 * "Step 4"), read from OpenGLES's own code:
 *
 *  - _eagl_init: gliInitializeLibrary, dlsym of the 17 gli* below,
 *    gliGetVersion (nonzero: usable), gliChoosePixelFormat(&pf, attribs)
 *    (0 and a pixel format: usable).
 *  - A pixel format is a list of renderer records; OpenGLES copies the
 *    first 0x34 bytes of each with byte 9 bit 0 set into its sharegroup and
 *    asks libGFXShared for a shared state from the renderer ID at +4. That
 *    needs Apple's SGX driver plugin, so this engine rebinds OpenGLES's three
 *    calls into libGFXShared (create, retain, release) to its own sharegroup
 *    object, at gliInitializeLibrary.
 *  - gliCreateContextWithShared(&ctx, pixel format, shared state, dispatch,
 *    dispatch2, api): the two dispatch tables are OpenGLES's, 914 slots
 *    each (gpu/gli/slots.txt); 4 = ES 1.1, 8 = ES 2.0. 0 is success.
 *  - Every gl* call jumps through the current EAGLContext's dispatch with
 *    our context first; +[EAGLContext setCurrentContext:] never calls the
 *    engine, so the wrappers (gli_dispatch.c) make the Mesa context
 *    current when it differs.
 *
 *  - Drawables: renderbufferStorage:fromDrawable: calls
 *    gliBindViewES(ctx, [layer nativeWindow], retainedBacking, format)
 *    (nonzero: success); presentRenderbuffer: calls gliPresentViewES(ctx).
 *    The native window is QuartzCore's _EAGLNativeWindowObject (version 3):
 *    attach(win, fourcc, callbacks), detach, begin_iosurface (the image
 *    queue's buffer to draw into), swap(win, flags) (queue it, commit the
 *    layer), collect, begin_properties (bit 2: rotated). The view's
 *    renderbuffer gets the surface's size; present reads it back into the
 *    surface (glReadPixels, BGRA) and swaps. A copy per frame for now: the
 *    GPU cannot reach IOSurface memory (not physically contiguous).
 *
 * Only processes with SURNIA_GL=1 in the environment, or named in
 * /private/var/surnia-gl-allow (one program name a line), get a usable
 * engine; the rest see what they saw with no GPU driver (no EAGLContext),
 * so the system keeps its software paths until GL is ready for it.
 * Installed apps (/private/var/mobile/Applications) get it too, unless
 * /Library/Surnia/no-app-gl exists. Their sandbox hides /private/var, so what
 * they are to read is in /Library/Surnia, and their log is in their own folder:
 * Library/Caches/surnia-gl.txt, new at each start.
 *
 * Not yet: IOSurface textures, zero-copy present.
 */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "gli_priv.h"

#include "frontend/api.h"
#include "frontend/drm_driver.h"
#include "freedreno_drm_public.h"
#include "pipe/p_screen.h"
#include "state_tracker/st_context.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include "xf86drm.h"

#define EXPORT __attribute__((visibility("default")))

#define GLI_OK                 0
#define GLI_BAD_PIXEL_FORMAT   10014   /* 0x271e, Apple's engine's "no such pixel format" */
#define GLI_NO_RENDERER        10015
#define GLI_API_ES1            4
#define GLI_API_ES2            8
#define DISPATCH_SLOTS         914

struct gli_share {
    int refs;
    struct gli_context *any;           /* a live context of the group, for sharing */
};

typedef struct __IOSurface *IOSurfaceRef;
size_t IOSurfaceGetWidth(IOSurfaceRef s);
size_t IOSurfaceGetHeight(IOSurfaceRef s);
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s);
void *IOSurfaceGetBaseAddress(IOSurfaceRef s);
uint32_t IOSurfaceGetID(IOSurfaceRef s);
int IOSurfaceLock(IOSurfaceRef s, uint32_t options, uint32_t *seed);
int IOSurfaceUnlock(IOSurfaceRef s, uint32_t options, uint32_t *seed);

/* QuartzCore's native window (10B329: -[CAEAGLLayer nativeWindow]). */
struct eagl_window;
struct eagl_window_callbacks {
    void *data;
    int (*create_buffer)(void *data, IOSurfaceRef s);
    void (*destroy_buffer)(void *data, IOSurfaceRef s);
    int (*preflight)(void *data, int a, int b, int c);
};
struct eagl_window {
    int version;                                            /* 3 */
    int (*attach)(struct eagl_window *w, uint32_t fourcc, const struct eagl_window_callbacks *cb);
    void (*detach)(struct eagl_window *w);
    IOSurfaceRef (*begin_iosurface)(struct eagl_window *w);
    int (*swap)(struct eagl_window *w, unsigned flags);
    void (*collect)(struct eagl_window *w);
    unsigned (*begin_properties)(struct eagl_window *w);
};
#define FOURCC_BGRA 0x42475241u

struct gli_view {
    struct eagl_window *win;
    struct eagl_window_callbacks cb;
    GLuint rb, read_fb;
    IOSurfaceRef surf;      /* the begun buffer: begin_iosurface gives one, then
                               nothing until swap takes it back */
    int w, h;
    int sw, sh;             /* how large the picture is really drawn (small()) */
    int turn;               /* and turned upright, for the display to show by itself */
    unsigned frames;
    struct view_target {    /* the layer's surfaces the GPU draws into (they come round in turn) */
        uint32_t sid;
        GLuint tex, fbo;
        struct pipe_resource *res;
        int w, h;           /* the picture in it: v->w x v->h, or sw x sh */
        int turn;           /* it lies turned (h x w) */
    } to[4];
    unsigned to_next;
    struct {                /* surfaces it did not work for: readbacks for those only */
        uint32_t sid;
        size_t bpr;
    } refused[4];
    unsigned refused_next;
    int retained;           /* the app wants its picture kept after a present: never direct */
    int direct;             /* rb's storage is surf itself, framebuffers flipped (direct.c) */
    unsigned directs;       /* frames shown that way since the last timing line */
    unsigned z_clean;       /* frames in a row that cleared depth before using it */
    int z_turned;           /* the depth buffer has the turned picture's size */
    int z_drop;             /* 1: depth not written out; -1: tried, was needed */
    struct surnia_fd_stats fd0;
    uint64_t busy0;
    double t_line;
    double copy_ms;
    double t_begin, t_read, t_swap;     /* ms since the last timing line */
    double late_t, late_cpu;            /* late_frame(): the last present's end */
    unsigned timed;
};

struct gli_context {
    struct st_context *st;
    GLint row_bytes;        /* GL_UNPACK_ROW_BYTES_APPLE (rowbytes.c) */
    struct gli_share *share;
    int api;
    struct gli_view view;
    struct gli_nodepth nodepth;
};

static void view_detach(struct gli_view *v);
static void targets_drop(struct gli_view *v);

/* The pixel-format record OpenGLES copies (0x34 bytes). */
struct gli_pixel_format {
    struct gli_pixel_format *next;
    uint32_t renderer_id;
    uint32_t flags;                     /* byte 9 bit 0: usable for the sharegroup */
    uint32_t pad[10];
};
_Static_assert(sizeof(struct gli_pixel_format) == 0x34, "pixel format record");

static int enabled = -1;

static int installed_app(void)
{
    static int yes = -1;
    if (yes < 0) {
        char path[1024];
        uint32_t n = sizeof path;
        const char *p = path;
        if (_NSGetExecutablePath(path, &n))
            p = "";
        if (!strncmp(p, "/private/", 9))
            p += 8;
        yes = !strncmp(p, "/var/mobile/Applications/", 25);
    }
    return yes;
}
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct pipe_frontend_screen *fscreen;
static __thread struct gli_context *current;

/* stderr, and /private/var/surnia-gl-<program>.txt when that file exists
 * and is writable (an app's stderr goes nowhere; sd_update makes the file). */
static char log_buf[32768];
static size_t log_len;
static unsigned log_lost;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t log_more = PTHREAD_COND_INITIALIZER;

/* Writes the log out, on its own thread: a line used to be written and
 * synced by the thread that logged it, so backboardd's renderer waited for
 * the SD card at every new surface (each key pop-up, each list row). */
static void *log_writer(void *arg)
{
    static char out[sizeof log_buf];
    char path[160];
    snprintf(path, sizeof path, "/private/var/surnia-gl-%s.txt", getprogname());
    FILE *file = fopen(path, "r+");
    if (!file && installed_app() && getenv("HOME")) {
        char own[1100];
        snprintf(own, sizeof own, "%s/Library/Caches/surnia-gl.txt", getenv("HOME"));
        char before[1100];                      /* the start before this one: .prev */
        snprintf(before, sizeof before, "%s.prev", own);
        rename(own, before);
        file = fopen(own, "w");
    }
    if (file)
        fseek(file, 0, SEEK_END);
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&log_lock);
        while (!log_len)
            pthread_cond_wait(&log_more, &log_lock);
        size_t n = log_len;
        unsigned lost = log_lost;
        memcpy(out, log_buf, n);
        log_len = 0;
        log_lost = 0;
        pthread_mutex_unlock(&log_lock);
        FILE *to[2] = { stderr, file };
        for (int i = 0; i < 2; i++) {
            if (!to[i])
                continue;
            fwrite(out, 1, n, to[i]);
            if (lost)
                fprintf(to[i], "surniagl: (%u lines lost)\n", lost);
            fflush(to[i]);
        }
        if (file)
            fsync(fileno(file));
        usleep(500000);         /* lines in between go out together */
    }
    return NULL;
}

void gli_log(const char *fmt, ...)
{
    static struct timeval t0;   /* seconds since the first line: gaps show where a process stalls */
    static int started;
    struct timeval tv;
    char line[512];
    gettimeofday(&tv, NULL);
    pthread_mutex_lock(&log_lock);
    if (!t0.tv_sec)
        t0 = tv;
    double secs = (double)(tv.tv_sec - t0.tv_sec) + (tv.tv_usec - t0.tv_usec) / 1e6;
    if (!started) {
        pthread_t th;
        started = 1;
        if (!pthread_create(&th, NULL, log_writer, NULL))
            pthread_detach(th);
    }
    pthread_mutex_unlock(&log_lock);
    int n = snprintf(line, sizeof line, "surniagl: [%8.3f] ", secs);
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (m < 0)
        return;
    n += m;
    if (n > (int)sizeof line - 2)
        n = (int)sizeof line - 2;
    line[n++] = '\n';
    pthread_mutex_lock(&log_lock);
    if (log_len + (size_t)n <= sizeof log_buf) {
        memcpy(log_buf + log_len, line, (size_t)n);
        log_len += (size_t)n;
        pthread_cond_signal(&log_more);
    } else {
        log_lost++;
    }
    pthread_mutex_unlock(&log_lock);
}

/*
 * Never unloaded: OpenGLES dlcloses the engine when gliInitializeLibrary
 * declines (a process not allowed GL), and unloading runs Mesa's C++ static
 * destructors, one of which (~builtin_builder) crashed backboardd
 * (2026-12-19). RTLD_NODELETE on our own image pins it.
 */
__attribute__((constructor)) static void pin_image(void)
{
    Dl_info info;
    if (dladdr((const void *)pin_image, &info) && info.dli_fname)
        dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);
}

static int allowed_by_name(void)
{
    FILE *f = fopen("/private/var/surnia-gl-allow", "r");
    if (!f)
        return 0;
    const char *me = getprogname();
    char line[128];
    int ok = 0;
    while (!ok && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        ok = me && line[0] && !strcmp(line, me);
    }
    fclose(f);
    return ok;
}

static int is_enabled(void)
{
    if (enabled < 0) {
        const char *e = getenv("SURNIA_GL");
        enabled = (e && e[0] == '1') || allowed_by_name() ||
                  (installed_app() && access("/Library/Surnia/no-app-gl", F_OK));
        /* Half precision pixel shaders (Mesa patch 0007): up to 1.8 times as
         * fast in the speed test, pictures alike. Before any screen exists. */
        if (enabled && access("/private/var/surnia-gl-nofp16", F_OK))
            setenv("SURNIA_FP16", "1", 0);
        if (!access("/private/var/surnia-gl-nofastclear", F_OK))
            surnia_fastclear = 0;
        /* Tiled textures, once GL Demo's speed test found them right and
         * faster (tiles.c). Not for backboardd. */
        const char *me = getprogname();
        if (enabled && !(me && !strcmp(me, "backboardd")))
            gli_tiles_load();
    }
    return enabled;
}

int gli_slot_of(const char *name)
{
    for (const struct gli_slot *s = gli_slots; s->name; s++)
        if (!strcmp(s->name, name))
            return (int)s->slot;
    return -1;
}

static void noop_proc(void)
{
}

_glapi_proc gli_proc(int off)
{
    if (off < 0)
        return (_glapi_proc)noop_proc;
    return ((_glapi_proc *)_mesa_glapi_get_dispatch())[off];
}

void gli_unknown_slot(void)
{
    static int said;
    if (!said++)
        gli_log("an entry point with no implementation was called (first time only)");
}

void gli_enter(GLIContext c)
{
    if (current != c) {
        st_api_make_current(c ? c->st : NULL, NULL, NULL);
        current = c;
    }
}

/* ---- OpenGLES's calls into libGFXShared, rebound to our sharegroups ---- */

static void *share_create(const uint32_t *ids, int n, int compute)
{
    (void)ids; (void)n; (void)compute;
    struct gli_share *s = calloc(1, sizeof(*s));
    if (s)
        s->refs = 1;
    return s;
}

static void *share_retain(struct gli_share *s, int hash)
{
    (void)hash;
    if (s)
        __atomic_add_fetch(&s->refs, 1, __ATOMIC_SEQ_CST);
    return s;
}

static void share_release(struct gli_share *s, int hash)
{
    (void)hash;
    if (s && !__atomic_sub_fetch(&s->refs, 1, __ATOMIC_SEQ_CST))
        free(s);
}

/* Rewrites one image's lazy and non-lazy pointers to the named imports. */
static int rebind(const struct mach_header *mh, intptr_t slide, const char *const *names, void *const *fns,
                  unsigned n)
{
    const struct segment_command *linkedit = NULL;
    const struct symtab_command *st = NULL;
    const struct dysymtab_command *dy = NULL;
    const uint8_t *p = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, p += ((const struct load_command *)p)->cmdsize) {
        const struct load_command *lc = (const void *)p;
        if (lc->cmd == LC_SEGMENT && !strcmp(((const struct segment_command *)p)->segname, SEG_LINKEDIT))
            linkedit = (const void *)p;
        else if (lc->cmd == LC_SYMTAB)
            st = (const void *)p;
        else if (lc->cmd == LC_DYSYMTAB)
            dy = (const void *)p;
    }
    if (!linkedit || !st || !dy)
        return 0;
    uintptr_t base = (uintptr_t)slide + linkedit->vmaddr - linkedit->fileoff;
    const struct nlist *syms = (const void *)(base + st->symoff);
    const char *strs = (const char *)(base + st->stroff);
    const uint32_t *ind = (const void *)(base + dy->indirectsymoff);
    int done = 0;
    p = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, p += ((const struct load_command *)p)->cmdsize) {
        const struct segment_command *seg = (const void *)p;
        if (seg->cmd != LC_SEGMENT || strcmp(seg->segname, SEG_DATA))
            continue;
        const struct section *sec = (const void *)(seg + 1);
        for (uint32_t j = 0; j < seg->nsects; j++, sec++) {
            uint32_t type = sec->flags & SECTION_TYPE;
            if (type != S_LAZY_SYMBOL_POINTERS && type != S_NON_LAZY_SYMBOL_POINTERS)
                continue;
            void **ptrs = (void **)((uintptr_t)slide + sec->addr);
            for (uint32_t k = 0; k < sec->size / 4; k++) {
                uint32_t isym = ind[sec->reserved1 + k];
                if (isym & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL))
                    continue;
                const char *nm = strs + syms[isym].n_un.n_strx;
                for (unsigned f = 0; f < n; f++)
                    if (nm[0] == '_' && !strcmp(nm + 1, names[f])) {
                        ptrs[k] = fns[f];
                        done++;
                    }
            }
        }
    }
    return done;
}

static int hook_opengles(void)
{
    static const char *const names[] = { "gfxCreateSharedState", "gfxRetainSharedStateAndHash",
                                         "gfxReleaseSharedStateAndHash" };
    void *const fns[] = { (void *)share_create, (void *)share_retain, (void *)share_release };
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *nm = _dyld_get_image_name(i);
        if (nm && strstr(nm, "/OpenGLES.framework/OpenGLES"))
            return rebind(_dyld_get_image_header(i), _dyld_get_image_vmaddr_slide(i), names, fns, 3);
    }
    return 0;
}

/* ---- Mesa ---- */

static const driOptionDescription fd_driconf[] = {
    DRI_CONF_SECTION_MISCELLANEOUS
    DRI_CONF_DISABLE_CONSERVATIVE_LRZ(false)
    DRI_CONF_SECTION_END
    DRI_CONF_SECTION_DEBUG
    DRI_CONF_DISABLE_THROTTLING(false)
    DRI_CONF_DUAL_COLOR_BLEND_BY_LOCATION(false)
    DRI_CONF_SECTION_END
};

static int fs_get_param(struct pipe_frontend_screen *fs, enum st_manager_param param)
{
    (void)fs; (void)param;
    return 0;
}

static int drm_fd = -1;

int gli_drm_fd(void) { return drm_fd; }
struct pipe_screen *gli_pipe_screen(void) { return fscreen ? fscreen->screen : NULL; }

/* The GPU screen, once per process (under lock). */
static struct pipe_frontend_screen *get_screen(void)
{
    if (fscreen)
        return fscreen;
    int fd = drmSurniaOpen();
    if (fd < 0) {
        gli_log("cannot open the GPU (MSMGPU)");
        return NULL;
    }
    static driOptionCache info, opts;
    driParseOptionInfo(&info, fd_driconf, sizeof fd_driconf / sizeof fd_driconf[0]);
    struct pipe_screen_config cfg = { .options = &opts, .options_info = &info };
    struct pipe_screen *ps = fd_drm_screen_create_renderonly(fd, NULL, &cfg);
    if (!ps) {
        gli_log("no freedreno screen");
        return NULL;
    }
    struct pipe_frontend_screen *fs = calloc(1, sizeof(*fs));
    if (!fs)
        return NULL;
    fs->screen = ps;
    fs->get_param = fs_get_param;
    fs->get_egl_image = gli_iosurface_get_image;           /* scan-out surfaces (iosurface.c) */
    fs->validate_egl_image = gli_iosurface_validate_image;
    drm_fd = fd;
    int missing = gli_resolve_procs();
    gli_log("screen %s; %d of the dispatch's functions are not in Mesa", ps->get_name(ps), missing);
    fscreen = fs;
    return fs;
}

/* ---- the gli* entry points ---- */

EXPORT int gliInitializeLibrary(void *services, void *flags, int count, int x, uint32_t opts)
{
    (void)services; (void)flags; (void)count; (void)x; (void)opts;
    if (!is_enabled())
        return GLI_NO_RENDERER;
    int n = hook_opengles();
#ifndef SURNIAGL_BUILD
#define SURNIAGL_BUILD "?"
#endif
    gli_log("initialized (pid %d, engine " SURNIAGL_BUILD "); %d OpenGLES pointers into libGFXShared rebound",
            getpid(), n);
    if (n < 3 && !getenv("SURNIA_RIG"))     /* gpu/test/glbench.c */
        enabled = 0;
    return enabled ? GLI_OK : GLI_NO_RENDERER;
}

EXPORT void gliTerminateLibrary(void)
{
}

EXPORT int gliGetVersion(GLint *major, GLint *minor, GLint *version)
{
    *major = 2;
    *minor = 3;
    *version = 0x20000;
    return is_enabled();
}

EXPORT int gliChoosePixelFormat(struct gli_pixel_format **out, const GLint *attribs)
{
    (void)attribs;
    if (!out)
        return GLI_BAD_PIXEL_FORMAT;
    *out = NULL;
    if (!is_enabled())
        return GLI_NO_RENDERER;
    struct gli_pixel_format *head = calloc(1, sizeof(*head)), *r = calloc(1, sizeof(*r));
    if (!head || !r) {
        free(head);
        free(r);
        return GLI_BAD_PIXEL_FORMAT;
    }
    r->renderer_id = 0x00024600u | 0x20000u;    /* 0x24600: "surnia a306" */
    r->flags = 1u << 8;                         /* byte 9 bit 0 */
    head->next = r;
    *out = head;
    return GLI_OK;
}

EXPORT int gliDestroyPixelFormat(struct gli_pixel_format *pf)
{
    while (pf) {
        struct gli_pixel_format *n = pf->next;
        free(pf);
        pf = n;
    }
    return GLI_OK;
}

EXPORT int gliQueryRendererInfo(void *a, void *b, void *c)
{
    (void)a; (void)b; (void)c;
    return GLI_NO_RENDERER;
}

EXPORT int gliDestroyRendererInfo(void *info)
{
    (void)info;
    return GLI_OK;
}

/*
 * Every GL error Mesa raises, by name, in the log: CoreAnimation's own report
 * is only "rendering error 500". Each message once, at most 48.
 */
static void GLAPIENTRY gl_error(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei len, const GLchar *msg,
                                const void *user)
{
    static uint32_t seen[48];
    static unsigned n;
    (void)source; (void)id; (void)severity; (void)len; (void)user;
    if (type != 0x824C /* GL_DEBUG_TYPE_ERROR */ || !msg)
        return;
    uint32_t h = 5381;
    for (const char *p = msg; *p; p++)
        h = h * 33 + (uint8_t)*p;
    for (unsigned i = 0; i < n; i++)
        if (seen[i] == h)
            return;
    if (n == 48)
        return;
    seen[n++] = h;
    gli_log("GL error: %s", msg);
}

EXPORT int gliCreateContextWithShared(GLIContext *out, struct gli_pixel_format *pf, struct gli_share *share,
                                      void **dispatch, void **dispatch2, uint32_t api)
{
    (void)pf;
    *out = NULL;
    if (!is_enabled() || (api != GLI_API_ES1 && api != GLI_API_ES2))
        return GLI_BAD_PIXEL_FORMAT;
    pthread_mutex_lock(&lock);
    struct pipe_frontend_screen *fs = get_screen();
    struct gli_context *c = fs ? calloc(1, sizeof(*c)) : NULL;
    if (!c) {
        pthread_mutex_unlock(&lock);
        return GLI_NO_RENDERER;
    }
    struct st_context_attribs attribs;
    memset(&attribs, 0, sizeof(attribs));
    attribs.profile = api == GLI_API_ES2 ? API_OPENGLES2 : API_OPENGLES;
    attribs.major = api == GLI_API_ES2 ? 2 : 1;
    attribs.minor = api == GLI_API_ES2 ? 0 : 1;
    attribs.visual.color_format = PIPE_FORMAT_NONE;
    attribs.visual.depth_stencil_format = PIPE_FORMAT_NONE;
    attribs.visual.accum_format = PIPE_FORMAT_NONE;
    enum st_context_error err = ST_CONTEXT_SUCCESS;
    struct st_context *shared = share && share->any ? share->any->st : NULL;
    c->st = st_api_create_context(fs, &attribs, &err, shared);
    current = (struct gli_context *)-1;      /* whatever creation left current: re-enter next call */
    if (!c->st) {
        pthread_mutex_unlock(&lock);
        gli_log("st_api_create_context failed (%d)", (int)err);
        free(c);
        return GLI_NO_RENDERER;
    }
    c->api = (int)api;
    c->share = share;
    if (share) {
        share_retain(share, 0);
        if (!share->any)
            share->any = c;
    }
    pthread_mutex_unlock(&lock);
    gli_enter(c);
    ((void (GLAPIENTRYP)(GLDEBUGPROC, const void *))gli_proc(_mesa_glapi_get_proc_offset("glDebugMessageCallback")))(
        gl_error, NULL);
    ((void (GLAPIENTRYP)(GLenum))gli_proc(_mesa_glapi_get_proc_offset("glEnable")))(0x92E0);  /* GL_DEBUG_OUTPUT */
    gli_fill_dispatch(dispatch);
    gli_iosurface_fill(dispatch);
    gli_rowbytes_fill(dispatch);
    gli_nodepth_fill(dispatch);
    gli_timing_fill(dispatch);
    if (dispatch2) {
        gli_fill_dispatch(dispatch2);
        gli_iosurface_fill(dispatch2);
        gli_rowbytes_fill(dispatch2);
        gli_nodepth_fill(dispatch2);
        gli_timing_fill(dispatch2);
    }
    gli_log("context %p: GL ES %s", (void *)c, api == GLI_API_ES2 ? "2.0" : "1.1");
    *out = c;
    return GLI_OK;
}

EXPORT int gliCreateContext(GLIContext *out, struct gli_pixel_format *pf, void **dispatch, void **dispatch2,
                            uint32_t api)
{
    return gliCreateContextWithShared(out, pf, NULL, dispatch, dispatch2, api);
}

EXPORT int gliDestroyContext(GLIContext c)
{
    if (!c)
        return GLI_OK;
    if (c->view.win)
        gli_enter(c);       /* its GL objects go too */
    view_detach(&c->view);
    pthread_mutex_lock(&lock);
    if (current == c || current == (struct gli_context *)-1) {
        st_api_make_current(NULL, NULL, NULL);
        current = NULL;
    }
    st_destroy_context(c->st);
    if (c->share) {
        if (c->share->any == c)
            c->share->any = NULL;
        share_release(c->share, 0);
    }
    pthread_mutex_unlock(&lock);
    free(c);
    return GLI_OK;
}

EXPORT int gliAttachDrawable(GLIContext c, int type, void *drawable)
{
    (void)c; (void)type; (void)drawable;
    gli_log("gliAttachDrawable: drawables are not implemented yet");
    return GLI_BAD_PIXEL_FORMAT;
}

EXPORT int gliAttachDrawableWithOptions(GLIContext c, int type, void *drawable, void *options)
{
    (void)options;
    return gliAttachDrawable(c, type, drawable);
}

/*
 * 0x38e and 0x399 are OpenGLES's IOSurface calls (texImageIOSurface:...,
 * attachImage:toCoreSurface:invertedRender:): iosurface.c. The rest (the
 * linked-on-older-SDK switches 0x3a0, 0x3a1, 0x3e3, ...) are accepted.
 */
EXPORT int gliSetInteger(GLIContext c, GLint pname, const GLint *value)
{
    static unsigned others;
    if (!c || !value)
        return pname == 0x38e ? 1 : GLI_OK;
    switch (pname) {
    case 0x38e:
        return gli_iosurface_attach(c, value);
    case 0x399:
        return gli_iosurface_invert(c, value);
    case 0x2c1:                 /* swap notification: the end of a CoreAnimation frame */
        gli_iosurface_end_frame(c, value);
        return GLI_OK;
    default:
        if (others++ < 16)
            gli_log("gliSetInteger %#x (%d): ignored", pname, value[0]);
        return GLI_OK;
    }
}

int *gli_row_bytes_of(GLIContext c) { return &c->row_bytes; }
struct gli_nodepth *gli_nodepth_of(GLIContext c) { return &c->nodepth; }

void *gli_share_of(GLIContext c)
{
    return c ? (c->share ? (void *)c->share : (void *)c) : NULL;
}

EXPORT int gliGetInteger(GLIContext c, GLint pname, GLint *value)
{
    (void)c; (void)pname;
    if (value)
        *value = 0;
    return GLI_OK;
}

EXPORT int gliGetAttribute(void *pf, GLint attr, GLint *value)
{
    (void)pf; (void)attr;
    if (value)
        *value = 0;
    return GLI_OK;
}

EXPORT int gliSetAttribute(void *pf, GLint attr, GLint value)
{
    (void)pf; (void)attr; (void)value;
    return GLI_OK;
}

EXPORT int gliCopyAttributes(GLIContext src, GLIContext dst, GLint mask)
{
    (void)src; (void)dst; (void)mask;
    return GLI_OK;
}

/* ---- drawables: CAEAGLLayer's native window ---- */

#define GL_RENDERBUFFER_BINDING_ 0x8CA7
#define GL_READ_FRAMEBUFFER_ 0x8CA8
#define GL_READ_FRAMEBUFFER_BINDING_ 0x8CAA
#define GL_PACK_ROW_LENGTH_ 0x0D02
#define GL_BGRA_EXT_ 0x80E1
#define GL_RGBA8_OES_ 0x8058

static _glapi_proc P(const char *name)
{
    return gli_proc(_mesa_glapi_get_proc_offset(name));
}

static int cb_create(void *data, IOSurfaceRef s)
{
    (void)data; (void)s;
    return 1;
}

static void cb_destroy(void *data, IOSurfaceRef s)
{
    (void)data; (void)s;
}

static int cb_preflight(void *data, int a, int b, int c)
{
    /* 1: we would draw rotated, 2: into tiled surfaces. Neither. */
    (void)data; (void)a; (void)b; (void)c;
    return 0;
}

static double ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* The view's context is current (gli_enter). */
static void view_detach(struct gli_view *v)
{
    if (v->direct)
        gli_direct_flip(v->rb, 0, 0, 0, 0);
    v->direct = 0;
    targets_drop(v);
    if (v->win)
        v->win->detach(v->win);
    v->win = NULL;
    v->surf = NULL;
}

/*
 * The panel has 540 x 960 pixels, an iPhone 5 app's screen 640 x 1136: the
 * display makes it smaller anyway. A game that is short of GPU time is drawn at
 * the panel's size from the start (29 % fewer pixels); it is not told (direct.c,
 * Mesa patch 0014), and backboardd's texture of the surface has that size
 * (iosurface.c). /private/var/surnia-gl-full: as before.
 */
static void small(struct gli_view *v)
{
    const char *me = getprogname(), *e = getenv("SURNIA_SMALL");    /* gpu/test/glbench.c sets it */
    int on = e ? e[0] == '1' : me && !strcmp(me, "GeometryJump") && access("/private/var/surnia-gl-full", F_OK);
    v->sw = v->w;
    v->sh = v->h;
    v->turn = 0;
    if (on && v->w == 1136 && v->h == 640) {
        v->sw = 960;
        v->sh = 540;
        e = getenv("SURNIA_TURN");
        v->turn = e ? e[0] == '1' : access("/private/var/surnia-gl-noturn", F_OK) != 0;
    } else if (on && v->w == 640 && v->h == 1136) {
        v->sw = 540;
        v->sh = 960;
    }
}

/* Binds the current GL_RENDERBUFFER to the layer: storage of the size of
 * the layer's IOSurfaces. Nonzero is success (OpenGLES's test). */
EXPORT int gliBindViewES(GLIContext c, struct eagl_window *win, int retained, GLenum format)
{
    if (!c)
        return 0;
    gli_enter(c);
    struct gli_view *v = &c->view;
    /* Bound again after a frame (a new size, a turn): the surface already begun
     * for the next frame has the old size, and only a detach gives it back. */
    if (v->win && (v->win != win || (v->surf && v->frames)))
        view_detach(v);
    if (!win)
        return 1;
    if (win->version < 3) {
        gli_log("native window version %d (want 3)", win->version);
        return 0;
    }
    v->cb = (struct eagl_window_callbacks){ c, cb_create, cb_destroy, cb_preflight };
    if (v->win != win && win->attach(win, FOURCC_BGRA, &v->cb) != 1) {
        gli_log("native window attach refused");
        return 0;
    }
    v->win = win;
    unsigned props = win->begin_properties(win);
    IOSurfaceRef s = v->surf ? v->surf : win->begin_iosurface(win);
    if (!s) {
        gli_log("native window has no surface");
        view_detach(v);
        return 0;
    }
    v->surf = s;
    targets_drop(v);        /* a new size has new surfaces */
    v->w = (int)IOSurfaceGetWidth(s);
    v->h = (int)IOSurfaceGetHeight(s);
    small(v);
    GLint rb = 0;
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_RENDERBUFFER_BINDING_, &rb);
    if (v->rb && v->rb != (GLuint)rb)
        gli_direct_flip(v->rb, 0, 0, 0, 0);
    v->rb = (GLuint)rb;
    v->retained = retained;
    v->direct = 0;
    v->z_clean = 0;
    v->z_drop = 0;
    v->z_turned = 0;
    gli_direct_flip(v->rb, 0, 0, 0, 0);
    ((void (GLAPIENTRYP)(GLenum, GLenum, GLsizei, GLsizei))P("glRenderbufferStorage"))(
        GL_RENDERBUFFER, GL_RGBA8_OES_, v->w, v->h);
    gli_log("view: renderbuffer %u bound to a %dx%d layer (format %#x, properties %#x, retained %d, %zu bytes a row)",
            v->rb, v->w, v->h, format, props, retained, IOSurfaceGetBytesPerRow(s));
    return 1;
}

/* The frame: the view renderbuffer read back into the image queue's
 * buffer, which then goes to the layer. */
static void targets_drop(struct gli_view *v)
{
    for (unsigned i = 0; i < 4; i++) {
        struct view_target *t = &v->to[i];
        if (t->fbo)
            ((void (GLAPIENTRYP)(GLsizei, const GLuint *))P("glDeleteFramebuffers"))(1, &t->fbo);
        if (t->tex)
            ((void (GLAPIENTRYP)(GLsizei, const GLuint *))P("glDeleteTextures"))(1, &t->tex);
        if (t->res)
            pipe_resource_reference(&t->res, NULL);
        memset(t, 0, sizeof *t);
    }
}

static struct view_target *res_of(struct gli_view *v, IOSurfaceRef s)
{
    uint32_t sid = (uint32_t)IOSurfaceGetID(s);
    for (unsigned i = 0; i < 4; i++)
        if (v->to[i].fbo && v->to[i].sid == sid)
            return &v->to[i];
    return NULL;
}

/* The framebuffer over surface s's own memory; 0: none (read back instead). */
static GLuint target_of(GLIContext c, IOSurfaceRef s)
{
    struct gli_view *v = &c->view;
    uint32_t sid = (uint32_t)IOSurfaceGetID(s);
    for (unsigned i = 0; i < 4; i++)
        if (v->to[i].fbo && v->to[i].sid == sid)
            return v->to[i].fbo;
    if (c->api != GLI_API_ES2)
        return 0;
    /* A layer's first surface can have rows the GPU cannot take (1136 wide:
     * 4544 bytes, not a multiple of 128) while the ones after it can (4608).
     * Giving up for good at the first one cost Geometry Dash 60 ms a frame
     * (2026-12-22). An id comes back with other rows: both must match. */
    size_t bpr = IOSurfaceGetBytesPerRow(s);
    for (unsigned i = 0; i < 4; i++)
        if (v->refused[i].sid == sid && v->refused[i].bpr == bpr)
            return 0;
    struct view_target *t = &v->to[v->to_next++ % 4], n = { .sid = sid, .w = v->sw, .h = v->sh, .turn = v->turn && !v->retained };
    GLint tex = 0, fb = 0;
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_TEXTURE_BINDING_2D, &tex);
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
    ((void (GLAPIENTRYP)(GLsizei, GLuint *))P("glGenTextures"))(1, &n.tex);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindTexture"))(GL_TEXTURE_2D, n.tex);
    int ok = gli_iosurface_target(sid, v->w, v->h, &n.w, &n.h, &n.turn, &n.res);
    if (ok) {
        ((void (GLAPIENTRYP)(GLsizei, GLuint *))P("glGenFramebuffers"))(1, &n.fbo);
        ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_DRAW_FRAMEBUFFER, n.fbo);
        ((void (GLAPIENTRYP)(GLenum, GLenum, GLenum, GLuint, GLint))P("glFramebufferTexture2D"))(
            GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, n.tex, 0);
        GLenum st = ((GLenum (GLAPIENTRYP)(GLenum))P("glCheckFramebufferStatus"))(GL_DRAW_FRAMEBUFFER);
        ok = st == GL_FRAMEBUFFER_COMPLETE;
        ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_DRAW_FRAMEBUFFER, (GLuint)fb);
        gli_log("present: surface %u (%dx%d, drawn %dx%d%s): %s (framebuffer status %#x)", sid, v->w, v->h, n.w, n.h,
                n.turn ? " turned" : "",
                ok ? "the GPU draws straight into it" : "cannot be drawn into", st);
    }
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindTexture"))(GL_TEXTURE_2D, (GLuint)tex);
    struct view_target old = ok ? *t : n;
    if (ok)
        *t = n;
    else {
        unsigned k = v->refused_next++ % 4;
        v->refused[k].sid = sid;
        v->refused[k].bpr = bpr;
    }
    if (old.fbo)
        ((void (GLAPIENTRYP)(GLsizei, const GLuint *))P("glDeleteFramebuffers"))(1, &old.fbo);
    if (old.tex)
        ((void (GLAPIENTRYP)(GLsizei, const GLuint *))P("glDeleteTextures"))(1, &old.tex);
    if (old.res)
        pipe_resource_reference(&old.res, NULL);
    return ok ? n.fbo : 0;
}

/* The view's renderbuffer (bound for reading) into framebuffer fbo, on the GPU,
 * turned over: GL's first row is the bottom one, CoreAnimation takes a surface's
 * first row as the top. (swap's flag 1 does not say otherwise: QuartzCore only
 * marks the surface with it. Geometry Dash was upside down, 2026-12-22.) */
static void draw_across(struct gli_view *v, GLuint fbo, const struct view_target *t)
{
    GLint fb = 0;
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
    GLboolean sc = ((GLboolean (GLAPIENTRYP)(GLenum))P("glIsEnabled"))(GL_SCISSOR_TEST);
    if (sc)
        ((void (GLAPIENTRYP)(GLenum))P("glDisable"))(GL_SCISSOR_TEST);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_DRAW_FRAMEBUFFER, fbo);
    if (t->turn) {      /* a copy cannot turn it: this frame (an app's first) stays black */
        GLfloat was[4];
        ((void (GLAPIENTRYP)(GLenum, GLfloat *))P("glGetFloatv"))(GL_COLOR_CLEAR_VALUE, was);
        ((void (GLAPIENTRYP)(GLfloat, GLfloat, GLfloat, GLfloat))P("glClearColor"))(0, 0, 0, 1);
        ((void (GLAPIENTRYP)(GLbitfield))P("glClear"))(GL_COLOR_BUFFER_BIT);
        ((void (GLAPIENTRYP)(GLfloat, GLfloat, GLfloat, GLfloat))P("glClearColor"))(was[0], was[1], was[2], was[3]);
    } else
    ((void (GLAPIENTRYP)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum))P(
        "glBlitFramebuffer"))(0, 0, v->w, v->h, 0, t->h, t->w, 0, GL_COLOR_BUFFER_BIT,
                              t->w == v->w ? GL_NEAREST : GL_LINEAR);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_DRAW_FRAMEBUFFER, (GLuint)fb);
    if (sc)
        ((void (GLAPIENTRYP)(GLenum))P("glEnable"))(GL_SCISSOR_TEST);
    ((void (GLAPIENTRYP)(void))P("glFlush"))();     /* submitted before the swap: drawn before it is shown */
}

/* The same for rows read back. */
static void turn_over(uint8_t *p, size_t bpr, size_t row, int h)
{
    uint8_t *t = malloc(row);
    if (!t)
        return;
    for (int a = 0, b = h - 1; a < b; a++, b--) {
        memcpy(t, p + (size_t)a * bpr, row);
        memcpy(p + (size_t)a * bpr, p + (size_t)b * bpr, row);
        memcpy(p + (size_t)b * bpr, t, row);
    }
    free(t);
}

/* After a present: the next surface becomes the renderbuffer's storage, or, if
 * it cannot, the renderbuffer gets storage of its own again. */
static void next_target(GLIContext c)
{
    static int off = -1;
    struct gli_view *v = &c->view;
    if (off < 0 && (off = access("/private/var/surnia-gl-nodirect", F_OK) == 0))
        gli_log("present: direct drawing off (/private/var/surnia-gl-nodirect)");
    if (off || v->retained || c->api != GLI_API_ES2)
        return;
    IOSurfaceRef s = v->win->begin_iosurface(v->win);
    v->surf = s;
    struct pipe_resource *res = NULL;
    const struct view_target *t = NULL;
    if (s && (int)IOSurfaceGetWidth(s) == v->w && (int)IOSurfaceGetHeight(s) == v->h && target_of(c, s))
        t = res_of(v, s);
    if (t)
        res = t->res;
    GLint prev = 0;
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_RENDERBUFFER_BINDING_, &prev);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindRenderbuffer"))(GL_RENDERBUFFER, v->rb);
    int was = v->direct;
    v->direct = 0;
    if (res) {
        gli_iosurface_rb(res);
        v->direct = gli_direct_is(v->rb, res);
        if (v->direct)
            gli_direct_forget(res);
        else
            gli_log("present: the renderbuffer would not take surface %u", (unsigned)IOSurfaceGetID(s));
    }
    if (was && !v->direct)
        ((void (GLAPIENTRYP)(GLenum, GLenum, GLsizei, GLsizei))P("glRenderbufferStorage"))(
            GL_RENDERBUFFER, GL_RGBA8_OES_, v->w, v->h);
    int less = v->direct && t->w != v->w;
    gli_direct_flip(v->rb, v->direct, less ? (unsigned)v->w : 0, less ? (unsigned)v->h : 0, less && t->turn);
    GLuint z = less && t->turn && !v->z_turned ? gli_direct_depth(v->rb, 0, 0) : 0;
    if (less && t->turn)
        gli_iosurface_off_screen(t->sid);
    if (z) {            /* 1136 x 640 would leave 640 of the 960 rows; square: also right for a surface that is not turned */
        GLint f = 0;
        ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindRenderbuffer"))(GL_RENDERBUFFER, z);
        ((void (GLAPIENTRYP)(GLenum, GLenum, GLint *))P("glGetRenderbufferParameteriv"))(
            GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &f);
        ((void (GLAPIENTRYP)(GLenum, GLenum, GLsizei, GLsizei))P("glRenderbufferStorage"))(GL_RENDERBUFFER, (GLenum)f,
                                                                                         v->w, v->w);
        gli_direct_depth(v->rb, (unsigned)v->w, (unsigned)v->h);
        ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindRenderbuffer"))(GL_RENDERBUFFER, v->rb);
        v->z_turned = 1;
        gli_log("present: depth buffer %u (%#x) turned too", z, (unsigned)f);
    }
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindRenderbuffer"))(GL_RENDERBUFFER, (GLuint)prev);
    static unsigned said;
    if (was != v->direct && said++ < 20)
        gli_log("present: frame %u on: %s", v->frames + 1,
                v->direct ? "drawn straight into the layer's surface" : "drawn apart and copied");
}

/* Depth that every frame clears before using it need not go to memory. */
static void depth_seen(struct gli_view *v, const struct surnia_fd_stats *a)
{
    const struct surnia_fd_stats *b = &surnia_fd;
    if (v->z_drop < 0 || b->z_passes == a->z_passes)
        return;
    if (b->z_loads != a->z_loads || b->z_garbage != a->z_garbage) {
        if (v->z_drop > 0)
            gli_log("present: frame %u used depth from before: written out again", v->frames + 1);
        v->z_drop = v->z_drop > 0 ? -1 : 0;
        v->z_clean = 0;
    } else if (++v->z_clean == 30) {
        v->z_drop = 1;
        gli_log("present: depth is always cleared first (%s): no longer written out",
                b->z_tested ? "and tested" : "and never tested");
    }
}

/* The GPU's busy cycles so far, over all programs; 0: a kernel without it. */
static uint64_t gpu_busy(void)
{
    struct { uint32_t pipe, param; uint64_t value; uint32_t len, pad; } p = { .pipe = 0x10, .param = 0x53550001 };
    return drmCommandWriteRead(gli_drm_fd(), 0 /* DRM_MSM_GET_PARAM */, &p, sizeof p) ? 0 : p.value;
}

/* The averages of the frames line hide what is seen: single late frames (2026-12-23, Geometry
 * Dash: 5-9 ms of every frame spent waiting, and still up to one in eight late). For each frame
 * later than one refresh: waited = for a free buffer (the display or backboardd is behind);
 * else the program's own part, cpu = what its thread computed, the rest = it was kept waiting
 * (the card, a lock, other programs on the two cores). Said once per 300 frames. */
static double thread_cpu_ms(void)
{
    static __thread mach_port_t me;
    thread_basic_info_data_t b;
    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    if (!me)
        me = mach_thread_self();
    if (thread_info(me, THREAD_BASIC_INFO, (thread_info_t)&b, &n))
        return 0;
    return (b.user_time.seconds + b.system_time.seconds) * 1e3 + (b.user_time.microseconds + b.system_time.microseconds) / 1e3;
}

static void late_frame(struct gli_view *v, double waited)
{
    static struct { unsigned n, late, by[3]; double ms[3], cpu; struct { double all, waited, cpu; } worst[3]; } l;
    static integer_t busy0[CPU_STATE_MAX];
    double now = ms_now(), cpu = thread_cpu_ms(), all = now - v->late_t, c = cpu - v->late_cpu;
    int first = !v->late_t;
    v->late_t = now;
    v->late_cpu = cpu;
    if (first || all > 1000)        /* the first, or a pause */
        return;
    l.n++;
    if (all > 20) {
        double own = all - waited, blocked = own > c ? own - c : 0;
        int k = waited >= c && waited >= blocked ? 0 : c >= blocked ? 1 : 2;
        l.late++;
        l.by[k]++;
        l.ms[k] += all;
        for (int i = 0; i < 3; i++)
            if (all > l.worst[i].all) {
                for (int m = 2; m > i; m--)
                    l.worst[m] = l.worst[m - 1];
                l.worst[i].all = all, l.worst[i].waited = waited, l.worst[i].cpu = c;
                break;
            }
    }
    l.cpu += c;
    if (l.n < 300)
        return;
    integer_t t[CPU_STATE_MAX] = { 0 };
    mach_msg_type_number_t cnt = HOST_CPU_LOAD_INFO_COUNT;
    static mach_port_t host;
    if (!host)
        host = mach_host_self();
    double total = 0, idle = 0;
    if (!host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)t, &cnt)) {
        for (int i = 0; i < CPU_STATE_MAX; i++)
            total += t[i] - busy0[i];
        idle = t[CPU_STATE_IDLE] - busy0[CPU_STATE_IDLE];
        memcpy(busy0, t, sizeof t);
    }
    gli_log("late: %u of %u frames; by waiting for a buffer %u (%.0f ms each), computing %u (%.0f), blocked %u (%.0f); this "
            "thread computes %.1f ms a frame; both cores idle %.0f%%; worst (all/waited/cpu ms): %.0f/%.0f/%.0f %.0f/%.0f/%.0f "
            "%.0f/%.0f/%.0f",
            l.late, l.n, l.by[0], l.by[0] ? l.ms[0] / l.by[0] : 0, l.by[1], l.by[1] ? l.ms[1] / l.by[1] : 0, l.by[2],
            l.by[2] ? l.ms[2] / l.by[2] : 0, l.cpu / l.n, total ? idle / total * 100 : 0, l.worst[0].all, l.worst[0].waited,
            l.worst[0].cpu, l.worst[1].all, l.worst[1].waited, l.worst[1].cpu, l.worst[2].all, l.worst[2].waited, l.worst[2].cpu);
    memset(&l, 0, sizeof l);
}

EXPORT int gliPresentViewES(GLIContext c)
{
    static unsigned no_view, no_surface;
    if (!c || !c->view.win) {
        if (no_view++ < 3 || no_view % 300 == 0)
            gli_log("present %u: context %p has no view (renderbufferStorage:fromDrawable: not done?)", no_view,
                    (void *)c);
        return 0;
    }
    gli_enter(c);
    struct gli_view *v = &c->view;
    double t0 = ms_now();
    IOSurfaceRef s = v->surf ? v->surf : v->win->begin_iosurface(v->win);
    if (!s) {
        if (no_surface++ < 3 || no_surface % 300 == 0)
            gli_log("present %u: the layer gave no surface", no_surface);
        return 0;
    }
    v->surf = s;
    double t1 = ms_now(), t1r = t1;
    if (!v->read_fb)
        ((void (GLAPIENTRYP)(GLsizei, GLuint *))P("glGenFramebuffers"))(1, &v->read_fb);
    struct surnia_fd_stats z0 = surnia_fd;
    if (v->z_drop > 0)
        gli_direct_drop_depth(v->rb);
    if (v->direct) {
        ((void (GLAPIENTRYP)(void))P("glFlush"))();
        v->directs++;
    } else {
    GLint prev = 0, prev_row = 0, prev_align = 4;
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_READ_FRAMEBUFFER_BINDING_, &prev);
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_PACK_ROW_LENGTH_, &prev_row);
    ((void (GLAPIENTRYP)(GLenum, GLint *))P("glGetIntegerv"))(GL_PACK_ALIGNMENT, &prev_align);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_READ_FRAMEBUFFER_, v->read_fb);
    ((void (GLAPIENTRYP)(GLenum, GLenum, GLenum, GLuint))P("glFramebufferRenderbuffer"))(
        GL_READ_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, v->rb);
    GLuint to = target_of(c, s);
    if (to) {
        draw_across(v, to, res_of(v, s));
    } else {
    IOSurfaceLock(s, 0, NULL);
    size_t bpr = IOSurfaceGetBytesPerRow(s);
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ROW_LENGTH_, (GLint)(bpr / 4));
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ALIGNMENT, 4);
    ((void (GLAPIENTRYP)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, GLvoid *))P("glReadPixels"))(
        0, 0, v->w, v->h, GL_BGRA_EXT_, GL_UNSIGNED_BYTE, IOSurfaceGetBaseAddress(s));
    turn_over(IOSurfaceGetBaseAddress(s), bpr, (size_t)v->w * 4, v->h);
    IOSurfaceUnlock(s, 0, NULL);
    }
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ROW_LENGTH_, prev_row);
    ((void (GLAPIENTRYP)(GLenum, GLint))P("glPixelStorei"))(GL_PACK_ALIGNMENT, prev_align);
    ((void (GLAPIENTRYP)(GLenum, GLuint))P("glBindFramebuffer"))(GL_READ_FRAMEBUFFER_, (GLuint)prev);
    }
    depth_seen(v, &z0);
    double t2 = ms_now();
    const volatile uint32_t *w = (const volatile uint32_t *)v->win;
    uint32_t before34 = w[0x34 / 4], before4c = w[0x4c / 4];
    int ok = v->win->swap(v->win, 1);
    if (ok == 1)
        v->surf = NULL;     /* queued: the next present begins another */
    double t3 = ms_now();
    if (ok == 1) {
        next_target(c);
        t1 += ms_now() - t3;    /* waiting for a buffer, too */
    }
    late_frame(v, t1 - t0);
    v->t_begin += t1 - t0;
    v->t_read += t2 - t1r;
    v->t_swap += t3 - t2;
    if (++v->timed == (v->frames < 120 ? 30u : 300u)) {
        gli_log("frames %u-%u, ms a frame: %.1f waiting for a buffer, %.1f drawing or reading back into it, %.1f queueing; "
                "surface id %u at %p",
                v->frames + 2 - v->timed, v->frames + 1, v->t_begin / v->timed, v->t_read / v->timed,
                v->t_swap / v->timed, (unsigned)IOSurfaceGetID(s), IOSurfaceGetBaseAddress(s));
        uint64_t busy = gpu_busy();
        const struct surnia_fd_stats *a = &v->fd0, *b = &surnia_fd;
        double n = v->timed, now = ms_now();
        gli_log("  a frame: %.1f ms, GPU %.1f ms at 400 MHz (all programs); %.1f passes (%.1f untiled), %.0f tiles, "
                "%.0f draws, %.1f colour loads; depth: %.1f passes, %.1f tested, %.1f loads, %.1f stores; %u drawn direct; "
                "%u fast clears so far",
                (now - v->t_line) / n, v->busy0 && busy ? (double)(busy - v->busy0) / 400e3 / n : 0.0,
                (b->passes - a->passes) / n, (b->bypass - a->bypass) / n, (b->tiles - a->tiles) / n,
                (b->draws - a->draws) / n, (b->colour_loads - a->colour_loads) / n, (b->z_passes - a->z_passes) / n,
                (b->z_tested - a->z_tested) / n, (b->z_loads - a->z_loads) / n, (b->z_stores - a->z_stores) / n, v->directs,
                surnia_fast_clears);
        v->fd0 = *b;
        v->busy0 = busy;
        v->t_line = now;
        v->directs = 0;
        v->t_begin = v->t_read = v->t_swap = 0;
        v->timed = 0;
    }
    if (v->frames < 3 || v->frames % 300 == 0) {
        /* QuartzCore 10B329's _CAEAGLNativeWindow: +0x34 flags (2 attached,
         * 4 inserted), +0x3c its CAImageQueue, +0x40 the layer, +0x4c the
         * begun buffer, +0x64 bit 0 opaque, 1 visible, 2 asynchronous. The
         * queue's +0x30 is the context its pings go to (0: none). */
        /* (CAImageQueueGetUnconsumedImageCount on this queue crashed GL Demo,
         * 2026-12-19: plain reads only.) */
        void *q = (void *)(uintptr_t)w[0x3c / 4];
        gli_log("swap %u: rc %d, flags %#x -> %#x, buffer %#x -> %#x, bits %#x, queue %p ctx %#x, "
                "surface %u x %u at %p",
                v->frames, ok, before34, w[0x34 / 4], before4c, w[0x4c / 4], ((const volatile uint8_t *)w)[0x64], q,
                q ? ((const volatile uint32_t *)q)[0x30 / 4] : 0,
                (unsigned)IOSurfaceGetWidth(s), (unsigned)IOSurfaceGetHeight(s), IOSurfaceGetBaseAddress(s));
    }
    if (ok == 1)
        gli_nodepth_frame(c);
    v->copy_ms += ms_now() - t0;
    if (++v->frames % 300 == 1)
        gli_log("present: frame %u, %.1f ms a frame on average to read back and queue", v->frames,
                v->copy_ms / (v->frames % 300 ? v->frames % 300 : 300));
    if (v->frames % 300 == 0)
        v->copy_ms = 0;
    return ok == 1;
}

EXPORT int gliSwapBuffers(GLIContext c)
{
    (void)c;
    return GLI_OK;
}
