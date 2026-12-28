/*
 * glbench: surnia's whole GL engine on tools/gpurig.sh (no card, no iOS). A game
 * draws through gliBindViewES / gliPresentViewES into IOSurfaces, a second context
 * samples them turned onto the screen as CoreAnimation does (gliSetInteger 0x38e),
 * and the screens are compared: drawn at the full 1136 x 640 and at the panel's
 * 960 x 540 (SURNIA_SMALL). Built by `bash gpu/gli/build.sh glbench`.
 */
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <signal.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/time.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "../../kext/msmfb/fbcore.h"
#include "drm-uapi/msm_drm.h"
#include "xf86drm.h"

typedef const void *CFTypeRef;
typedef struct __CFDictionary *CFMutableDictionaryRef;
typedef struct __IOSurface *IOSurfaceRef;
extern const char kCFTypeDictionaryKeyCallBacks[], kCFTypeDictionaryValueCallBacks[];
CFMutableDictionaryRef CFDictionaryCreateMutable(const void *, long, const void *, const void *);
void CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
CFTypeRef CFNumberCreate(const void *, long type, const void *value);
extern const CFTypeRef kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfaceBytesPerRow,
    kIOSurfacePixelFormat;
IOSurfaceRef IOSurfaceCreate(CFMutableDictionaryRef);
uint32_t IOSurfaceGetID(IOSurfaceRef);

typedef struct gli_context *GLIContext;
int gliInitializeLibrary(void *services, void *flags, int count, int x, uint32_t opts);
int gliCreateContext(GLIContext *out, void *pf, void **dispatch, void **dispatch2, uint32_t api);
int gliSetInteger(GLIContext c, GLint pname, const GLint *value);
int gliPresentViewES(GLIContext c);
int gli_slot_of(const char *name);

enum { GW = 1136, GH = 640, SW = 640, SH = 1136, FRAMES = 12, ROUNDS = 5, NSURF = 3 };
static int fd = -1;
static pthread_mutex_t say_lock = PTHREAD_MUTEX_INITIALIZER;

static void say(const char *fmt, ...)
{
    char l[401] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l, sizeof l - 1, fmt, ap);
    va_end(ap);
    size_t n = strlen(l);
    if (!n || l[n - 1] != '\n')
        l[n] = '\n';
    pthread_mutex_lock(&say_lock);
    for (unsigned i = 0; i < 400 && l[i]; i += 8) {
        struct drm_msm_param p = { .pipe = MSM_PIPE_3D0, .param = 0x53550010 };
        memcpy(&p.value, l + i, 8);
        drmCommandWriteRead(fd, DRM_MSM_GET_PARAM, &p, sizeof p);
    }
    pthread_mutex_unlock(&say_lock);
}

static void *engine_log(void *f)
{
    char l[512];
    while (fgets(l, sizeof l, f))
        say("GL | %s", l);
    return NULL;
}

static void on_crash(int sig, siginfo_t *si, void *uc)
{
    void *bt[24];
    (void)uc;
    say("GB CRASH: signal %d at %p", sig, si ? si->si_addr : NULL);
    int n = backtrace(bt, 24);
    for (int i = 0; i < n; i++)
        say("GB   %#lx", (long)((intptr_t)bt[i] - _dyld_get_image_vmaddr_slide(0)));
    for (;;)
        sleep(100);
}

static uint64_t busy(void)
{
    struct drm_msm_param p = { .pipe = MSM_PIPE_3D0, .param = 0x53550001 };
    return drmCommandWriteRead(fd, DRM_MSM_GET_PARAM, &p, sizeof p) ? 0 : p.value;
}

/* ---- calls into the engine's dispatch, as OpenGLES makes them ---- */
struct gl { GLIContext c; void *d[4096]; };
#define G(g, name, types, ...) \
    (((void (*) types)(g)->d[gli_slot_of(#name)])((g)->c, ##__VA_ARGS__))
#define GR(ret, g, name, types, ...) \
    (((ret (*) types)(g)->d[gli_slot_of(#name)])((g)->c, ##__VA_ARGS__))
#define C GLIContext

static GLuint program(struct gl *g)
{
    static const char *vs = "attribute vec4 p; varying vec2 t; uniform vec4 u; void main()"
                            "{ gl_Position = vec4(p.xy * u.zw + u.xy, 0.0, 1.0); t = p.zw; }";
    static const char *fs = "precision mediump float; varying vec2 t; uniform sampler2D s; uniform vec4 k;"
                            "void main() { gl_FragColor = texture2D(s, t) * k; }";
    GLuint pr = GR(GLuint, g, glCreateProgram, (C));
    for (int i = 0; i < 2; i++) {
        GLuint sh = GR(GLuint, g, glCreateShader, (C, GLenum), i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        G(g, glShaderSource, (C, GLuint, GLsizei, const char **, const GLint *), sh, 1, i ? &fs : &vs, NULL);
        G(g, glCompileShader, (C, GLuint), sh);
        G(g, glAttachShader, (C, GLuint, GLuint), pr, sh);
    }
    G(g, glBindAttribLocation, (C, GLuint, GLuint, const char *), pr, 0, "p");
    G(g, glLinkProgram, (C, GLuint), pr);
    GLint ok = 0;
    G(g, glGetProgramiv, (C, GLuint, GLenum, GLint *), pr, GL_LINK_STATUS, &ok);
    if (!ok)
        say("GB FAIL: the program does not link");
    G(g, glUseProgram, (C, GLuint), pr);
    G(g, glEnableVertexAttribArray, (C, GLuint), 0);
    return pr;
}

static GLint uni(struct gl *g, GLuint pr, const char *n)
{
    return GR(GLint, g, glGetUniformLocation, (C, GLuint, const char *), pr, n);
}

static const float quad[16] = { -1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1 };
/* the game's landscape picture on an upright screen, first row on top */
static const float turned[16] = { -1, -1, 0, 0, 1, -1, 0, 1, -1, 1, 1, 0, 1, 1, 1, 1 };

static void put(struct gl *g, GLint u, GLint k, float x, float y, float w, float h, const float c[4])
{
    G(g, glUniform4f, (C, GLint, GLfloat, GLfloat, GLfloat, GLfloat), u, x, y, w, h);
    G(g, glUniform4f, (C, GLint, GLfloat, GLfloat, GLfloat, GLfloat), k, c[0], c[1], c[2], c[3]);
    G(g, glDrawArrays, (C, GLenum, GLint, GLsizei), GL_TRIANGLE_STRIP, 0, 4);
}

/* ---- the layer ---- */
struct window {
    int version;
    int (*attach)(struct window *, uint32_t, const void *);
    void (*detach)(struct window *);
    IOSurfaceRef (*begin_iosurface)(struct window *);
    int (*swap)(struct window *, unsigned);
    void (*collect)(struct window *);
    unsigned (*begin_properties)(struct window *);
    uint32_t room[64];
    IOSurfaceRef s[NSURF], begun, shown;
    unsigned next;
};
int gliBindViewES(GLIContext c, struct window *win, int retained, GLenum format);

static int w_attach(struct window *w, uint32_t f, const void *cb) { (void)w, (void)f, (void)cb; return 1; }
static void w_none(struct window *w) { w->begun = NULL; }
static unsigned w_props(struct window *w) { (void)w; return 0x10; }
static IOSurfaceRef w_begin(struct window *w)
{
    return w->begun ? NULL : (w->begun = w->s[w->next++ % NSURF]);
}
static int w_swap(struct window *w, unsigned f)
{
    (void)f;
    w->shown = w->begun;
    w->begun = NULL;
    return 1;
}

static IOSurfaceRef surface(int w, int h, int bpr)
{
    CFMutableDictionaryRef d =
        CFDictionaryCreateMutable(NULL, 0, kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
    int bpe = 4, fmt = 0x42475241; /* 'BGRA' */
    CFDictionarySetValue(d, kIOSurfaceWidth, CFNumberCreate(NULL, 3, &w));
    CFDictionarySetValue(d, kIOSurfaceHeight, CFNumberCreate(NULL, 3, &h));
    CFDictionarySetValue(d, kIOSurfaceBytesPerElement, CFNumberCreate(NULL, 3, &bpe));
    CFDictionarySetValue(d, kIOSurfaceBytesPerRow, CFNumberCreate(NULL, 3, &bpr));
    CFDictionarySetValue(d, kIOSurfacePixelFormat, CFNumberCreate(NULL, 3, &fmt));
    return IOSurfaceCreate(d);
}

static uint8_t pic[3][SW * SH * 4];

static int by_value(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void one(int small, int layers, uint8_t *to)      /* small: 1 at the panel's size, 2 and turned */
{
    static struct gl app, scr;
    memset(&app, 0, sizeof app);
    memset(&scr, 0, sizeof scr);
    static const char *names[3] = { "full  ", "small ", "turned" };
    setenv("SURNIA_SMALL", small ? "1" : "0", 1);
    setenv("SURNIA_TURN", small == 2 ? "1" : "0", 1);
    int a = gliCreateContext(&app.c, NULL, app.d, NULL, 8), b = gliCreateContext(&scr.c, NULL, scr.d, NULL, 8);
    if (a || b) {
        say("GB FAIL: contexts (%d %d)", a, b);
        return;
    }
    struct window *w = calloc(1, sizeof *w);
    *w = (struct window){ .version = 3, .attach = w_attach, .detach = w_none, .begin_iosurface = w_begin,
                          .swap = w_swap, .collect = w_none, .begin_properties = w_props };
    for (int i = 0; i < NSURF; i++)
        if (!(w->s[i] = surface(GW, GH, 4608)))
            say("GB FAIL: no surface");

    /* the game */
    GLuint fb, rb, tx;
    G(&app, glGenFramebuffers, (C, GLsizei, GLuint *), 1, &fb);
    G(&app, glBindFramebuffer, (C, GLenum, GLuint), GL_FRAMEBUFFER, fb);
    G(&app, glGenRenderbuffers, (C, GLsizei, GLuint *), 1, &rb);
    G(&app, glBindRenderbuffer, (C, GLenum, GLuint), GL_RENDERBUFFER, rb);
    if (!gliBindViewES(app.c, w, 0, 0x8058))
        say("GB FAIL: the view would not bind");
    G(&app, glFramebufferRenderbuffer, (C, GLenum, GLenum, GLenum, GLuint), GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
      GL_RENDERBUFFER, rb);
    GLuint zb;
    G(&app, glGenRenderbuffers, (C, GLsizei, GLuint *), 1, &zb);
    G(&app, glBindRenderbuffer, (C, GLenum, GLuint), GL_RENDERBUFFER, zb);
    G(&app, glRenderbufferStorage, (C, GLenum, GLenum, GLsizei, GLsizei), GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, GW, GH);
    G(&app, glFramebufferRenderbuffer, (C, GLenum, GLenum, GLenum, GLuint), GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
      GL_RENDERBUFFER, zb);
    G(&app, glBindRenderbuffer, (C, GLenum, GLuint), GL_RENDERBUFFER, rb);
    GLuint pr = program(&app);
    GLint u = uni(&app, pr, "u"), k = uni(&app, pr, "k");
    G(&app, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 0, 4, GL_FLOAT, 0, 0, quad);
    static uint32_t px[256 * 256];
    for (int i = 0; i < 256 * 256; i++)
        px[i] = 0xff000000u | (uint32_t)(i & 255) << 16 | (uint32_t)(i >> 8) << 8 | 0x40u;
    G(&app, glGenTextures, (C, GLsizei, GLuint *), 1, &tx);
    G(&app, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, tx);
    G(&app, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    G(&app, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    G(&app, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    G(&app, glTexImage2D, (C, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *), GL_TEXTURE_2D, 0,
      GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    G(&app, glEnable, (C, GLenum), GL_BLEND);
    G(&app, glBlendFunc, (C, GLenum, GLenum), GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    G(&app, glCullFace, (C, GLenum), GL_BACK);
    G(&app, glEnable, (C, GLenum), GL_CULL_FACE);

    /* the screen */
    GLuint sfb, stx, layer[NSURF] = { 0 };
    G(&scr, glGenTextures, (C, GLsizei, GLuint *), 1, &stx);
    G(&scr, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, stx);
    G(&scr, glTexImage2D, (C, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *), GL_TEXTURE_2D, 0,
      GL_RGBA, SW, SH, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    G(&scr, glGenFramebuffers, (C, GLsizei, GLuint *), 1, &sfb);
    G(&scr, glBindFramebuffer, (C, GLenum, GLuint), GL_FRAMEBUFFER, sfb);
    G(&scr, glFramebufferTexture2D, (C, GLenum, GLenum, GLenum, GLuint, GLint), GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
      GL_TEXTURE_2D, stx, 0);
    pr = program(&scr);
    GLint su = uni(&scr, pr, "u"), sk = uni(&scr, pr, "k");
    G(&scr, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 0, 4, GL_FLOAT, 0, 0, turned);
    G(&scr, glViewport, (C, GLint, GLint, GLsizei, GLsizei), 0, 0, SW, SH);

    static const float white[4] = { 1, 1, 1, 1 }, thin[4] = { 0.2f, 0.1f, 0.15f, 0.2f }, red[4] = { 1, 0.2f, 0.1f, 1 };
    double ms[2][ROUNDS] = { { 0 } };
    for (int round = -1; round < ROUNDS; round++)
        for (int n = 0; n < FRAMES; n++) {
            uint64_t b0 = busy();
            G(&app, glViewport, (C, GLint, GLint, GLsizei, GLsizei), 0, 0, GW, GH);
            G(&app, glClearColor, (C, GLfloat, GLfloat, GLfloat, GLfloat), 0.1f, 0.3f, 0.6f, 1);
            G(&app, glClear, (C, GLbitfield), GL_COLOR_BUFFER_BIT);
            for (int i = 0; i < layers; i++)
                put(&app, u, k, 0, 0, 1, 1, i ? thin : white);
            put(&app, u, k, -0.5f, 0.4f, 0.2f, 0.3f, red);
            /* a clipped sprite, a clipped clear, a second viewport */
            G(&app, glEnable, (C, GLenum), GL_SCISSOR_TEST);
            G(&app, glScissor, (C, GLint, GLint, GLsizei, GLsizei), 700, 100, 300, 200);
            put(&app, u, k, 0.4f, -0.4f, 0.5f, 0.5f, white);
            G(&app, glScissor, (C, GLint, GLint, GLsizei, GLsizei), 1000, 40, 136, 60);
            G(&app, glClearColor, (C, GLfloat, GLfloat, GLfloat, GLfloat), 1, 1, 0, 1);
            G(&app, glClear, (C, GLbitfield), GL_COLOR_BUFFER_BIT);
            G(&app, glDisable, (C, GLenum), GL_SCISSOR_TEST);
            G(&app, glViewport, (C, GLint, GLint, GLsizei, GLsizei), 40, 500, 200, 100);
            put(&app, u, k, 0, 0, 1, 1, white);
            gliPresentViewES(app.c);
            G(&app, glFinish, (C));
            uint64_t b1 = busy();
            int i = 0;
            while (i < NSURF - 1 && w->s[i] != w->shown)
                i++;
            if (!layer[i]) {
                G(&scr, glGenTextures, (C, GLsizei, GLuint *), 1, &layer[i]);
                G(&scr, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, layer[i]);
                G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                GLint v[9] = { (GLint)IOSurfaceGetID(w->shown), GL_TEXTURE_2D, GL_RGBA, GW, GH, GL_BGRA_EXT, 0x8367, 0, 0 };
                if (gliSetInteger(scr.c, 0x38e, v))
                    say("GB FAIL: the screen cannot read surface %d", v[0]);
            }
            G(&scr, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, layer[i]);
            put(&scr, su, sk, 0, 0, 1, 1, white);
            G(&scr, glFinish, (C));
            if (round >= 0) {
                ms[0][round] += (double)(b1 - b0) / 400e3 / FRAMES;
                ms[1][round] += (double)(busy() - b1) / 400e3 / FRAMES;
            }
        }
    if (to)
        G(&scr, glReadPixels, (C, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *), 0, 0, SW, SH, GL_RGBA,
          GL_UNSIGNED_BYTE, to);
    GLint rw = 0;
    G(&app, glGetRenderbufferParameteriv, (C, GLenum, GLenum, GLint *), GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &rw);
    qsort(ms[0], ROUNDS, sizeof(double), by_value);
    qsort(ms[1], ROUNDS, sizeof(double), by_value);
    say("GB %s, %2d layers: game %.2f ms (%.2f - %.2f), screen %.2f ms (%.2f - %.2f); the game sees %d wide; errors %#x %#x",
        names[small], layers, ms[0][ROUNDS / 2], ms[0][0], ms[0][ROUNDS - 1], ms[1][ROUNDS / 2], ms[1][0],
        ms[1][ROUNDS - 1], rw, GR(GLenum, &app, glGetError, (C)), GR(GLenum, &scr, glGetError, (C)));
}

/*
 * The whole way to the panel: CoreAnimation's shader and its two screen surfaces,
 * swapped through IOMobileFramebuffer. `alone`: the game's picture is all there is.
 */
struct rect { int x, y, w, h; };
typedef mach_port_t io_object_t;
extern const mach_port_t kIOMasterPortDefault;
void *IOServiceMatching(const char *name);
io_object_t IOServiceGetMatchingService(mach_port_t master, void *matching);
kern_return_t IOServiceOpen(io_object_t s, task_port_t t, uint32_t type, mach_port_t *c);
kern_return_t IOConnectSetNotificationPort(mach_port_t c, uint32_t type, mach_port_t port, uintptr_t ref);
kern_return_t IOConnectCallMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, const void *s, size_t sn,
                                  uint64_t *out, uint32_t *nout, void *so, size_t *son);
static mach_port_t disp;

/* IOMobileFramebufferSwapBegin, SetLayer 0 and SwapEnd in one (kext/msmfb/fbcore.c, fb_parse_swap);
 * Apple's library for it wants CoreGraphics, which the RAM disk does without. */
static kern_return_t swap(IOSurfaceRef s)
{
    static uint8_t rec[FB_SWAP_RECORD_SIZE];
    uint64_t id = 0;
    uint32_t n = 1, sid = IOSurfaceGetID(s), one = 1, tok;
    struct rect all = { 0, 0, SW, SH };
    kern_return_t kr = IOConnectCallMethod(disp, 4, NULL, 0, NULL, 0, &id, &n, NULL, NULL);
    if (kr)
        return kr;
    tok = (uint32_t)id;
    memcpy(rec, &tok, 4);
    memcpy(rec + 0x04, &sid, 4);
    memcpy(rec + 0x10, &all, 16);
    memcpy(rec + 0x88, &all, 16);
    memcpy(rec + 0xb8, &one, 4);
    return IOConnectCallMethod(disp, 5, NULL, 0, rec, sizeof rec, NULL, NULL, NULL, NULL);
}

static double apart(const uint8_t *p, const uint8_t *q)
{
    uint64_t sum = 0;
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++)
            for (int c = 0; c < 3 && !(x < 220 && y < 220); c++)        /* not where the popup is */
                sum += (unsigned)abs(p[(y * SW + x) * 4 + c] - q[(y * SW + x) * 4 + c]);
    return (double)sum / (SW * SH * 3.0);
}

static void show(int turn)
{
    static struct gl app, scr;
    memset(&app, 0, sizeof app);
    memset(&scr, 0, sizeof scr);
    kern_return_t kr = 0;
    if (!disp) {
        kr = IOServiceOpen(IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("AppleCLCD")), mach_task_self(),
                           0, &disp);
        /* the frame signal on, as in iOS: finished pictures are then shown from it (nobody reads the port) */
        mach_port_t port = 0;
        const uint64_t on[2] = { 1, 0 };
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
        IOConnectSetNotificationPort(disp, 0, port, 0);
        IOConnectCallMethod(disp, 9, on, 2, NULL, 0, NULL, NULL, NULL, NULL);
    }
    if (kr || !disp) {
        say("GB FAIL: no display (%#x)", kr);
        return;
    }
    setenv("SURNIA_SMALL", "1", 1);
    setenv("SURNIA_TURN", turn ? "1" : "0", 1);
    if (gliCreateContext(&app.c, NULL, app.d, NULL, 8) || gliCreateContext(&scr.c, NULL, scr.d, NULL, 8))
        return;
    struct window *w = calloc(1, sizeof *w);
    *w = (struct window){ .version = 3, .attach = w_attach, .detach = w_none, .begin_iosurface = w_begin,
                          .swap = w_swap, .collect = w_none, .begin_properties = w_props };
    for (int i = 0; i < NSURF; i++)
        w->s[i] = surface(GW, GH, 4608);
    GLuint fb, rb, tx;
    G(&app, glGenFramebuffers, (C, GLsizei, GLuint *), 1, &fb);
    G(&app, glBindFramebuffer, (C, GLenum, GLuint), GL_FRAMEBUFFER, fb);
    G(&app, glGenRenderbuffers, (C, GLsizei, GLuint *), 1, &rb);
    G(&app, glBindRenderbuffer, (C, GLenum, GLuint), GL_RENDERBUFFER, rb);
    gliBindViewES(app.c, w, 0, 0x8058);
    G(&app, glFramebufferRenderbuffer, (C, GLenum, GLenum, GLenum, GLuint), GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
      GL_RENDERBUFFER, rb);
    GLuint pr = program(&app);
    GLint u = uni(&app, pr, "u"), k = uni(&app, pr, "k");
    G(&app, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 0, 4, GL_FLOAT, 0, 0, quad);
    static uint32_t px[64 * 64];
    for (int i = 0; i < 64 * 64; i++)
        px[i] = 0xff000000u | (uint32_t)(i & 63) << 18 | (uint32_t)(i >> 6) << 10 | 0x40u;
    G(&app, glGenTextures, (C, GLsizei, GLuint *), 1, &tx);
    G(&app, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, tx);
    G(&app, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    G(&app, glTexImage2D, (C, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *), GL_TEXTURE_2D, 0,
      GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);

    /* CoreAnimation */
    IOSurfaceRef ss[2];
    GLuint stx[2], sfb[2], layer[NSURF] = { 0 };
    for (int i = 0; i < 2; i++) {
        ss[i] = surface(SW, SH, SW * 4);
        G(&scr, glGenTextures, (C, GLsizei, GLuint *), 1, &stx[i]);
        G(&scr, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, stx[i]);
        G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GLint v[9] = { (GLint)IOSurfaceGetID(ss[i]), GL_TEXTURE_2D, GL_RGBA, SW, SH, GL_BGRA_EXT, 0x8367, 0, 0 };
        gliSetInteger(scr.c, 0x38e, v);
        G(&scr, glGenFramebuffers, (C, GLsizei, GLuint *), 1, &sfb[i]);
        G(&scr, glBindFramebuffer, (C, GLenum, GLuint), GL_FRAMEBUFFER, sfb[i]);
        G(&scr, glFramebufferTexture2D, (C, GLenum, GLenum, GLenum, GLuint, GLint), GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
          GL_TEXTURE_2D, stx[i], 0);
    }
    static const char *vs = "attribute highp vec4 vertex_position; attribute highp vec2 vertex_texcoord0;"
        "attribute lowp vec4 vertex_color0; uniform highp mat4 vertex_matrix; uniform highp vec4 texmat0;"
        "varying highp vec2 t; varying lowp vec4 c; void main() { gl_Position = vertex_matrix * vertex_position;"
        "t = vertex_texcoord0 * texmat0.xy + texmat0.zw; c = vertex_color0; }";
    static const char *fs = "varying highp vec2 t; varying lowp vec4 c; uniform lowp sampler2D texture0;"
        "void main() { gl_FragColor = texture2D(texture0, t) * c; }";
    GLuint cp = GR(GLuint, &scr, glCreateProgram, (C));
    for (int i = 0; i < 2; i++) {
        GLuint sh = GR(GLuint, &scr, glCreateShader, (C, GLenum), i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        G(&scr, glShaderSource, (C, GLuint, GLsizei, const char **, const GLint *), sh, 1, i ? &fs : &vs, NULL);
        G(&scr, glCompileShader, (C, GLuint), sh);
        G(&scr, glAttachShader, (C, GLuint, GLuint), cp, sh);
    }
    static const char *names[3] = { "vertex_position", "vertex_texcoord0", "vertex_color0" };
    for (GLuint i = 0; i < 3; i++)
        G(&scr, glBindAttribLocation, (C, GLuint, GLuint, const char *), cp, i, names[i]);
    G(&scr, glLinkProgram, (C, GLuint), cp);
    G(&scr, glUseProgram, (C, GLuint), cp);
    /* points of a 640 x 1136 screen; the game a quarter turn round */
    static struct { float p[4], t[2]; uint8_t c[4]; } v[8] = {
        { { 0, 0, 0, 1 }, { 0, 1 }, { 255, 255, 255, 255 } }, { { 640, 0, 0, 1 }, { 0, 0 }, { 255, 255, 255, 255 } },
        { { 0, 1136, 0, 1 }, { 1, 1 }, { 255, 255, 255, 255 } }, { { 640, 1136, 0, 1 }, { 1, 0 }, { 255, 255, 255, 255 } },
        { { 10, 10, 0, 1 }, { 0, 1 }, { 255, 0, 0, 255 } }, { { 210, 10, 0, 1 }, { 0, 0 }, { 255, 0, 0, 255 } },
        { { 10, 210, 0, 1 }, { 1, 1 }, { 255, 0, 0, 255 } }, { { 210, 210, 0, 1 }, { 1, 0 }, { 255, 0, 0, 255 } },
    };
    static const float mat[16] = { 2 / 640.f, 0, 0, 0, 0, 2 / 1136.f, 0, 0, 0, 0, 1, 0, -1, -1, 0, 1 };
    G(&scr, glUniformMatrix4fv, (C, GLint, GLsizei, GLboolean, const GLfloat *), uni(&scr, cp, "vertex_matrix"), 1, 0, mat);
    G(&scr, glUniform4f, (C, GLint, GLfloat, GLfloat, GLfloat, GLfloat), uni(&scr, cp, "texmat0"), 1, 1, 0, 0);
    G(&scr, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 0, 4, GL_FLOAT, 0, sizeof v[0], v[0].p);
    G(&scr, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 1, 2, GL_FLOAT, 0, sizeof v[0], v[0].t);
    G(&scr, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 2, 4, GL_UNSIGNED_BYTE, 1, sizeof v[0], v[0].c);
    for (GLuint i = 0; i < 3; i++)
        G(&scr, glEnableVertexAttribArray, (C, GLuint), i);
    G(&scr, glViewport, (C, GLint, GLint, GLsizei, GLsizei), 0, 0, SW, SH);

    static const float white[4] = { 1, 1, 1, 1 }, green[4] = { 0.1f, 1, 0.2f, 1 };
    enum { WARM = 20, ALONE = 200, POPUP = 210, END = 360 };
    uint64_t b0 = 0, t0 = 0, at[5] = { 0 }, x;
#define STEP(i) (at[i] += mach_absolute_time() - x, x = mach_absolute_time())
    for (int n = 0; n < END; n++) {
        x = mach_absolute_time();
        G(&app, glViewport, (C, GLint, GLint, GLsizei, GLsizei), 0, 0, GW, GH);
        G(&app, glClear, (C, GLbitfield), GL_COLOR_BUFFER_BIT);
        put(&app, u, k, 0, 0, 1, 1, white);
        /* the square elsewhere in the last frames copied before the display takes over: what
         * the flip buffers hold then is not what a popup must find around it */
        put(&app, u, k, n >= WARM - 6 && n < WARM ? 0.5f : -0.6f, 0.5f, 0.2f, 0.3f, green);
        int popup = n >= ALONE && n < POPUP;
        STEP(0);
        if (!popup)             /* the game stands still while something is over it */
            gliPresentViewES(app.c);
        STEP(1);
        int i = 0;
        while (i < NSURF - 1 && w->s[i] != w->shown)
            i++;
        G(&scr, glBindFramebuffer, (C, GLenum, GLuint), GL_FRAMEBUFFER, sfb[n & 1]);
        if (!layer[i]) {
            G(&scr, glGenTextures, (C, GLsizei, GLuint *), 1, &layer[i]);
            G(&scr, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, layer[i]);
            G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            G(&scr, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            GLint sv[9] = { (GLint)IOSurfaceGetID(w->shown), GL_TEXTURE_2D, GL_RGBA, GW, GH, GL_BGRA_EXT, 0x8367, 0, 0 };
            gliSetInteger(scr.c, 0x38e, sv);
        }
        G(&scr, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, layer[i]);
        for (int d = 0; d < (popup ? 0 : n < WARM ? 2 : 1); d++)        /* twice: never alone */
            G(&scr, glDrawArrays, (C, GLenum, GLint, GLsizei), GL_TRIANGLE_STRIP, 0, 4);
        if (popup)              /* CoreAnimation draws only what changed */
            G(&scr, glDrawArrays, (C, GLenum, GLint, GLsizei), GL_TRIANGLE_STRIP, 4, 4);
        if (n == WARM - 8 || n == WARM - 1 || n == POPUP - 1)
            G(&scr, glReadPixels, (C, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *), 0, 0, SW, SH, GL_RGBA,
              GL_UNSIGNED_BYTE, pic[n > WARM ? 1 : n == WARM - 1 ? 2 : 0]);
        STEP(2);
        static const GLint end[3] = { 1, 1, 0 };
        gliSetInteger(scr.c, 0x2c1, end);
        STEP(3);
        kr = swap(ss[n & 1]);
        STEP(4);
        if (kr && n < 3)
            say("GB FAIL: swap %d: %#x", n, kr);
        if (n == WARM + 20 || n == POPUP + 20) {
            b0 = busy();
            t0 = mach_absolute_time();
        }
        if (n == ALONE - 1 || n == END - 1) {
            double f = n == END - 1 ? END - 1 - POPUP - 20 : ALONE - 1 - WARM - 20;
            say("GB to the panel, %s: %.2f ms of GPU a frame, a frame every %.2f ms", turn ? "turned" : "small ",
                (double)(busy() - b0) / 400e3 / f, (double)(mach_absolute_time() - t0) / 19200.0 / f);
        }
    }
    say("GB   ms a frame: game draws %.2f, presents %.2f, screen draws %.2f, frame's end %.2f, swap %.2f", at[0] / 19200.0 / END,
        at[1] / 19200.0 / END, at[2] / 19200.0 / END, at[3] / 19200.0 / END, at[4] / 19200.0 / END);
    const uint8_t *in = pic[1] + (100 * SW + 100) * 4;
    say("GB   popup over the game: %.2f of 255 apart from the full copy around it (control %.2f), %02x%02x%02x in it; errors %#x %#x",
        apart(pic[0], pic[1]), apart(pic[0], pic[2]), in[0], in[1], in[2], GR(GLenum, &app, glGetError, (C)), GR(GLenum, &scr, glGetError, (C)));
    if (turn)
        sleep(4);               /* the last picture stays, for whoever looks */
}

/* mean difference a channel, and pixels off by more than 24; turned over in y as a control */
static void compare(int with)
{
    for (int over = 0; over < 2; over++) {
        uint64_t sum = 0;
        unsigned far = 0;
        for (int y = 0; y < SH; y++)
            for (int x = 0; x < SW; x++) {
                const uint8_t *p = pic[0] + (y * SW + x) * 4, *q = pic[with] + ((over ? SH - 1 - y : y) * SW + x) * 4;
                int most = 0;
                for (int c = 0; c < 3; c++) {
                    int d = abs(p[c] - q[c]);
                    sum += (unsigned)d;
                    most = d > most ? d : most;
                }
                far += most > 24;
            }
        say("GB pictures%s: %.2f of 255 apart on average, %.2f %% of the pixels far apart", over ? " (one turned over)" : "",
            (double)sum / (SW * SH * 3.0), far * 100.0 / (SW * SH));
    }
    for (int i = 0; i <= with; i += with) {       /* a few pixels: corners, the red sprite, the yellow clear */
        static const int at[6][2] = { { 2, 2 }, { 637, 2 }, { 2, 1133 }, { 637, 1133 }, { 448, 284 }, { 70, 1068 } };
        char l[128] = "";
        for (int k = 0; k < 6; k++) {
            const uint8_t *p = pic[i] + (at[k][1] * SW + at[k][0]) * 4;
            snprintf(l + strlen(l), sizeof l - strlen(l), " %02x%02x%02x", p[0], p[1], p[2]);
        }
        say("GB   %d:%s", i, l);
    }
}

/* The game's kind of drawing: hundreds of turned sprites out of one large sheet, with
 * driver settings taken in turn. Pictures must be equal. */
extern int gli_squeeze_on;
unsigned gli_tiles_learn(void);
void gli_enter(GLIContext c);
void gli_tiles_use(int on);
float sinf(float), cosf(float);
static void sprites(void)
{
    enum { S = 2048, W = 544, H = 960, N = 100, T = 5 };
    enum { K = 1, ROUNDS = 3 };
    static struct gl g;
    if (gliCreateContext(&g.c, NULL, g.d, NULL, 8)) {
        say("GB FAIL: sprites: context");
        return;
    }
    gli_enter(g.c);
    say("GB tiles learned: %u", gli_tiles_learn());
    uint32_t *px = malloc(S * S * 4);
    for (unsigned i = 0, r = 1; i < S * S; i++) {
        r = r * 1664525 + 1013904223;
        unsigned x = i % S / 8, y = i / S / 8;
        px[i] = (x * 37 + y * 91) % 5 ? 0xff000000u | (x * 5 & 255) << 16 | (y * 3 & 255) << 8 | (r >> 28) : 0;
    }
    GLuint t[T], fb, pr = program(&g);
    G(&g, glGenTextures, (C, GLsizei, GLuint *), T, t);
    for (int i = 0; i < T; i++) {
        gli_tiles_use(i == 1);
        G(&g, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, t[i]);
        G(&g, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        G(&g, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        G(&g, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gli_squeeze_on = i == 3;
        if (i == 4) {           /* 16 bits a pixel, as the game has it */
            uint16_t *q = (uint16_t *)(void *)px;
            for (unsigned k = 0; k < S * S; k++) {
                uint32_t v = px[k];
                q[k] = (uint16_t)((v >> 4 & 15) << 12 | (v >> 12 & 15) << 8 | (v >> 20 & 15) << 4 | v >> 28);
            }
            gli_squeeze_on = 1;
            G(&g, glTexImage2D, (C, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *), GL_TEXTURE_2D, 0,
              GL_RGBA, S, S, 0, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, px);
            gli_squeeze_on = 0;
            continue;
        }
        G(&g, glTexImage2D, (C, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *), GL_TEXTURE_2D, 0,
          GL_RGBA, i == 2 ? W : S, i == 2 ? H : S, 0, GL_RGBA, GL_UNSIGNED_BYTE, i == 2 ? NULL : px);
        gli_squeeze_on = 0;
    }
    free(px);
    G(&g, glGenFramebuffers, (C, GLsizei, GLuint *), 1, &fb);
    G(&g, glBindFramebuffer, (C, GLenum, GLuint), GL_FRAMEBUFFER, fb);
    G(&g, glFramebufferTexture2D, (C, GLenum, GLenum, GLenum, GLuint, GLint), GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[2], 0);
    G(&g, glViewport, (C, GLint, GLint, GLsizei, GLsizei), 0, 0, W, H);
    G(&g, glEnable, (C, GLenum), GL_BLEND);
    G(&g, glBlendFunc, (C, GLenum, GLenum), GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    static float v[N * 6][4];
    G(&g, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 0, 4, GL_FLOAT, 0, 0, v);
    G(&g, glUniform4f, (C, GLint, GLfloat, GLfloat, GLfloat, GLfloat), uni(&g, pr, "u"), 0.f, 0.f, 1.f, 1.f);
    G(&g, glUniform4f, (C, GLint, GLfloat, GLfloat, GLfloat, GLfloat), uni(&g, pr, "k"), 1.f, 1.f, 1.f, 1.f);
    static uint32_t out[W * H], ref[W * H];
    /* texels a pixel: the sprite is 0.26 * 272 = 70.7 pixels */
    static const float per[] = { 0.5f, 0.85f, 1.0f, 1.75f };
    for (int cs = 0; cs < 8; cs++) {
    int angle = cs & 1;
    float ts = per[cs / 2] * 0.13f * W / S;
    for (unsigned i = 0, r = 7; i < N; i++) {
        float q[4][4];
        r = r * 1664525 + 1013904223;
        float a = angle ? (float)(r >> 24) / 40 : 0, x = (float)(r >> 12 & 1023) / 512 - 1, y = (float)(r & 1023) / 512 - 1, z = 0.13f;
        float u = (float)(r >> 8 & 7) / 8, w = (float)(r >> 16 & 7) / 8;
        for (int k = 0; k < 4; k++) {
            float dx = k & 1 ? z : -z, dy = k & 2 ? z : -z;
            q[k][0] = x + dx * cosf(a) - dy * sinf(a);
            q[k][1] = y + (dx * sinf(a) + dy * cosf(a)) * W / H;
            q[k][2] = u + (k & 1 ? ts : 0);
            q[k][3] = w + (k & 2 ? ts : 0);
        }
        static const int o[6] = { 0, 1, 2, 2, 1, 3 };
        for (int k = 0; k < 6; k++)
            memcpy(v[i * 6 + (unsigned)k], q[o[k]], 16);
    }
    for (int ti = 0; ti < 4; ti++) {
        int tiled = ti < 2 ? ti : ti + 1;
        double ms[K][ROUNDS];
        uint32_t sum[K];
        G(&g, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, t[tiled]);
        for (int r = 0; r < ROUNDS; r++)
            for (int k = 0; k < (int)K; k++) {
                uint64_t b = 0;
                for (int f = 0; f < 6; f++) {
                    if (f == 1)
                        b = busy();
                    G(&g, glClearColor, (C, GLfloat, GLfloat, GLfloat, GLfloat), 0.1f, 0.2f, 0.3f, 1.f);
                    G(&g, glClear, (C, GLbitfield), GL_COLOR_BUFFER_BIT);
                    G(&g, glDrawArrays, (C, GLenum, GLint, GLsizei), GL_TRIANGLES, 0, N * 6);
                    G(&g, glFinish, (C));
                }
                ms[k][r] = (double)(busy() - b) / 400e3 / 5;
                if (!r) {
                    G(&g, glReadPixels, (C, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *), 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out);
                    sum[k] = 0;
                    for (int i = 0; i < W * H; i++)
                        sum[k] = (sum[k] ^ (sum[k] >> 15)) * 16777619u + out[i];
                }
            }
        for (int k = 0; k < (int)K; k++)
            qsort(ms[k], ROUNDS, sizeof(double), by_value);
        unsigned worst = 0, off = 0;
        if (!ti)
            memcpy(ref, out, sizeof ref);
        for (int i = 0; i < W * H * 4; i++) {
            int d = ((uint8_t *)out)[i] - ((uint8_t *)ref)[i];
            d = d < 0 ? -d : d;
            worst = (unsigned)d > worst ? (unsigned)d : worst;
            off += (unsigned)d;
        }
        static const char *const kind[] = { "rows", "tiled", "small", "4444s" };
        say("GB sprites %.2f texels, %s, %-5s %.2f ms, off the first by %u.%02u on average, %u at most", (double)per[cs / 2], angle ? "turned" : "level ", kind[ti],
            ms[0][1], off / (W * H * 4), (unsigned)(off * 25ull / (W * H) % 100), worst);
    }
    }
}

#ifdef CAMBENCH
#include "cambench.c"
#endif

/* A camera picture the way CoreAnimation takes it: a surface of two planes, each a
 * texture, through a YUV shader. Bars in both; read back and compared. */
extern const CFTypeRef kIOSurfacePlaneInfo, kIOSurfacePlaneWidth, kIOSurfacePlaneHeight, kIOSurfacePlaneBytesPerRow,
    kIOSurfacePlaneOffset, kIOSurfacePlaneSize, kIOSurfacePlaneBytesPerElement, kIOSurfaceAllocSize;
extern const struct { long v; void *p[4]; } kCFTypeArrayCallBacks;
CFTypeRef CFArrayCreate(CFTypeRef, const void **, long, const void *);
void *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef, size_t);
int IOSurfaceLock(IOSurfaceRef, uint32_t, uint32_t *), IOSurfaceUnlock(IOSurfaceRef, uint32_t, uint32_t *);

static void planar(void)
{
    enum { W = 1280, H = 960, R = 1344 };
    static struct gl g;
    if (gliCreateContext(&g.c, NULL, g.d, NULL, 8)) {
        say("GB FAIL: planar: context");
        return;
    }
    const void *pl[2];
    int off = 0;
    for (int i = 0; i < 2; i++) {
        int w = W >> i, h = H >> i, bpr = R, size = R * h, bpe = 1 + i;
        CFMutableDictionaryRef p = CFDictionaryCreateMutable(NULL, 0, kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(p, kIOSurfacePlaneWidth, CFNumberCreate(NULL, 3, &w));
        CFDictionarySetValue(p, kIOSurfacePlaneHeight, CFNumberCreate(NULL, 3, &h));
        CFDictionarySetValue(p, kIOSurfacePlaneBytesPerRow, CFNumberCreate(NULL, 3, &bpr));
        CFDictionarySetValue(p, kIOSurfacePlaneOffset, CFNumberCreate(NULL, 3, &off));
        CFDictionarySetValue(p, kIOSurfacePlaneSize, CFNumberCreate(NULL, 3, &size));
        CFDictionarySetValue(p, kIOSurfacePlaneBytesPerElement, CFNumberCreate(NULL, 3, &bpe));
        pl[i] = p;
        off += size;
    }
    int w = W, h = H, fmt = 0x34323066;
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(d, kIOSurfaceWidth, CFNumberCreate(NULL, 3, &w));
    CFDictionarySetValue(d, kIOSurfaceHeight, CFNumberCreate(NULL, 3, &h));
    CFDictionarySetValue(d, kIOSurfacePixelFormat, CFNumberCreate(NULL, 3, &fmt));
    CFDictionarySetValue(d, kIOSurfaceAllocSize, CFNumberCreate(NULL, 3, &off));
    CFDictionarySetValue(d, kIOSurfacePlaneInfo, CFArrayCreate(NULL, pl, 2, &kCFTypeArrayCallBacks));
    IOSurfaceRef s = IOSurfaceCreate(d);
    if (!s) {
        say("GB FAIL: planar: no surface");
        return;
    }
    static const char *vs = "attribute vec4 p; varying vec2 t; void main() { gl_Position = vec4(p.xy, 0.0, 1.0); t = p.zw; }";
    static const char *fs = "precision mediump float; varying vec2 t; uniform sampler2D a, b; void main() {"
                            "float y = texture2D(a, t).r; vec2 c = texture2D(b, t).ra - 0.502;"
                            "gl_FragColor = vec4(y + 1.402 * c.y, y - 0.344 * c.x - 0.714 * c.y, y + 1.772 * c.x, 1.0); }";
    GLuint pr = GR(GLuint, &g, glCreateProgram, (C)), t[3], fb;
    for (int i = 0; i < 2; i++) {
        GLuint sh = GR(GLuint, &g, glCreateShader, (C, GLenum), i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        G(&g, glShaderSource, (C, GLuint, GLsizei, const char **, const GLint *), sh, 1, i ? &fs : &vs, NULL);
        G(&g, glCompileShader, (C, GLuint), sh);
        G(&g, glAttachShader, (C, GLuint, GLuint), pr, sh);
    }
    G(&g, glBindAttribLocation, (C, GLuint, GLuint, const char *), pr, 0, "p");
    G(&g, glLinkProgram, (C, GLuint), pr);
    G(&g, glUseProgram, (C, GLuint), pr);
    G(&g, glUniform1i, (C, GLint, GLint), uni(&g, pr, "b"), 1);
    G(&g, glEnableVertexAttribArray, (C, GLuint), 0);
    G(&g, glVertexAttribPointer, (C, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *), 0, 4, GL_FLOAT, 0, 0, quad);
    G(&g, glGenTextures, (C, GLsizei, GLuint *), 3, t);
    G(&g, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, t[2]);
    G(&g, glTexImage2D, (C, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *), GL_TEXTURE_2D, 0,
      GL_RGBA, 640, 480, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    G(&g, glGenFramebuffers, (C, GLsizei, GLuint *), 1, &fb);
    G(&g, glBindFramebuffer, (C, GLenum, GLuint), GL_FRAMEBUFFER, fb);
    G(&g, glFramebufferTexture2D, (C, GLenum, GLenum, GLenum, GLuint, GLint), GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[2], 0);
    G(&g, glViewport, (C, GLint, GLint, GLsizei, GLsizei), 0, 0, 640, 480);
    static const uint8_t yuv[2][4][3] = { { { 76, 85, 255 }, { 150, 44, 21 }, { 29, 255, 107 }, { 200, 128, 128 } },
                                          { { 29, 255, 107 }, { 200, 128, 128 }, { 76, 85, 255 }, { 150, 44, 21 } } };
    static uint8_t out[640 * 480 * 4];
    int bad = 0, failed = 0;
    double up = 0;
    for (int turn = 0; turn < 2; turn++) {              /* the second time only the surface's contents change */
        IOSurfaceLock(s, 0, NULL);
        uint8_t *y = IOSurfaceGetBaseAddressOfPlane(s, 0), *c = IOSurfaceGetBaseAddressOfPlane(s, 1);
        for (int j = 0; j < H; j++)
            for (int i = 0; i < R; i++)
                y[j * R + i] = i < W ? yuv[turn][i * 4 / W][0] : 255;
        for (int j = 0; j < H / 2; j++)
            for (int i = 0; i < R; i++)
                c[j * R + i] = i < W ? yuv[turn][i * 4 / W][1 + (i & 1)] : 0;
        IOSurfaceUnlock(s, 0, NULL);
        uint64_t a = mach_absolute_time();
        for (int i = 1; i >= 0; i--) {
            G(&g, glActiveTexture, (C, GLenum), GL_TEXTURE0 + (GLenum)i);
            G(&g, glBindTexture, (C, GLenum, GLuint), GL_TEXTURE_2D, t[i]);
            if (!turn) {
                G(&g, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                G(&g, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                G(&g, glTexParameteri, (C, GLenum, GLenum, GLint), GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                GLenum f = i ? 0x190A : 0x1909;
                GLint v[9] = { (GLint)IOSurfaceGetID(s), GL_TEXTURE_2D, (GLint)f, W >> i, H >> i, (GLint)f, GL_UNSIGNED_BYTE, i, 0 };
                failed += gliSetInteger(g.c, 0x38e, v) != 0;
            }
        }
        up = (double)(mach_absolute_time() - a) / 19200.0;
        G(&g, glDrawArrays, (C, GLenum, GLint, GLsizei), GL_TRIANGLE_STRIP, 0, 4);
        G(&g, glReadPixels, (C, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *), 0, 0, 640, 480, GL_RGBA, GL_UNSIGNED_BYTE, out);
        for (int i = 0; i < 640 * 480; i++) {
            if (i % 640 % 160 < 4 || i % 640 % 160 > 155)
                continue;                               /* colours run together at the bars' edges */
            const uint8_t *q = yuv[turn][i % 640 / 160];
            double cb = q[1] - 128, cr = q[2] - 128, rgb[3] = { q[0] + 1.402 * cr, q[0] - 0.344 * cb - 0.714 * cr, q[0] + 1.772 * cb };
            for (int k = 0; k < 3; k++) {
                double e = rgb[k] < 0 ? 0 : rgb[k] > 255 ? 255 : rgb[k];
                bad += out[i * 4 + k] < e - 4 || out[i * 4 + k] > e + 4;
            }
        }
        const uint8_t *m = out + (240 * 640 + 80) * 4;
        say("GB planar %d: %d refused, %d wrong values; first bar %d %d %d; handed over in %.1f ms", turn, failed, bad, m[0], m[1], m[2], up);
    }
}

#ifdef SCENES       /* the scenes both systems draw (bench.h): how close to Android's driver */
#include "bench_gli.h"
static double bench_now(void)
{
    struct timeval t;
    gettimeofday(&t, NULL);
    return (double)t.tv_sec + (double)t.tv_usec * 1e-6;
}
#define BENCH_SAY(...) say(__VA_ARGS__)
#include "bench.h"

static void scenes(void)
{
    float fps[BN_SCENES];
    if (gliCreateContext(&bn_gl.c, NULL, bn_gl.d, NULL, 8)) {
        say("GB FAIL: scenes: context");
        return;
    }
    gli_enter(bn_gl.c);
    say("GB scenes: %d", bench_run(fps));
}
#endif

#ifdef CPUBENCH
#include "cpubench.c"
#endif

int main(void)
{
    for (int i = 0; fd < 0 && i < 300; i++, usleep(100000))
        fd = drmSurniaOpen();
    struct sigaction sa = { 0 };
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT };
    for (unsigned i = 0; i < 4; i++)
        sigaction(sigs[i], &sa, NULL);
    int p[2];
    pthread_t t;
    if (!pipe(p)) {
        dup2(p[1], 2);
        setvbuf(stderr, NULL, _IOLBF, 0);
        pthread_create(&t, NULL, engine_log, fdopen(p[0], "r"));
    }
    say("GB start");
#ifdef CPUBENCH
    cpubench();
#endif
#ifdef SCENES
    setenv("SURNIA_GL", "1", 1);
    setenv("SURNIA_RIG", "1", 1);
    gliInitializeLibrary(NULL, NULL, 0, 0, 0);
    scenes();
    sleep(1);
    say("GB end");
    for (;;)
        sleep(100);
#endif
#ifdef CAMBENCH
    setenv("SURNIA_GL", "1", 1);
    setenv("SURNIA_RIG", "1", 1);
    gliInitializeLibrary(NULL, NULL, 0, 0, 0);
    sprites();
    planar();
    cambench();
    sleep(1);
    say("GB end");
    for (;;)
        sleep(100);
#endif
    setenv("SURNIA_GL", "1", 1);
    setenv("SURNIA_RIG", "1", 1);   /* no OpenGLES.framework here */
    int rc = gliInitializeLibrary(NULL, NULL, 0, 0, 0);
    say("GB engine: %d", rc);
    sprites();
    planar();
    show(1);
    show(0);
    one(0, 1, pic[0]);
    one(1, 1, pic[1]);
    compare(1);
    one(2, 1, pic[2]);
    compare(2);
    one(0, 6, NULL);
    one(1, 6, NULL);
    one(2, 6, NULL);
    sleep(1);
    say("GB end");
    for (;;)
        sleep(100);
}
