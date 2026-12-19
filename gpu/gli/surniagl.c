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
 * Only processes with SURNIA_GL=1 in the environment get a usable engine;
 * the rest see what they saw with no GPU driver (no EAGLContext), so the
 * system keeps its software paths until GL is ready for it.
 *
 * Not yet: drawables (renderbufferStorage:fromDrawable:, presentRenderbuffer:,
 * IOSurface textures). Offscreen FBO rendering works through the dispatch.
 */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

struct gli_context {
    struct st_context *st;
    struct gli_share *share;
    int api;
};

/* The pixel-format record OpenGLES copies (0x34 bytes). */
struct gli_pixel_format {
    struct gli_pixel_format *next;
    uint32_t renderer_id;
    uint32_t flags;                     /* byte 9 bit 0: usable for the sharegroup */
    uint32_t pad[10];
};
_Static_assert(sizeof(struct gli_pixel_format) == 0x34, "pixel format record");

static int enabled = -1;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct pipe_frontend_screen *fscreen;
static __thread struct gli_context *current;

void gli_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("surniagl: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

static int is_enabled(void)
{
    if (enabled < 0) {
        const char *e = getenv("SURNIA_GL");
        enabled = e && e[0] == '1';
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
    gli_log("initialized (pid %d); %d OpenGLES pointers into libGFXShared rebound", getpid(), n);
    if (n < 3)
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
    gli_fill_dispatch(dispatch);
    if (dispatch2)
        gli_fill_dispatch(dispatch2);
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

EXPORT int gliSetInteger(GLIContext c, GLint pname, const GLint *value)
{
    (void)c; (void)pname; (void)value;
    return GLI_OK;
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

EXPORT int gliBindViewES(GLIContext c, void *a, void *b)
{
    (void)c; (void)a; (void)b;
    gli_log("gliBindViewES: not implemented yet");
    return GLI_BAD_PIXEL_FORMAT;
}

EXPORT int gliPresentViewES(GLIContext c, void *a, void *b)
{
    (void)c; (void)a; (void)b;
    gli_log("gliPresentViewES: not implemented yet");
    return GLI_BAD_PIXEL_FORMAT;
}

EXPORT int gliSwapBuffers(GLIContext c)
{
    (void)c;
    return GLI_OK;
}
