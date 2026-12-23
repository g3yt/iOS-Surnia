/*
 * glbench: surnia's whole GL engine on tools/gpurig.sh (no card, no iOS). A game
 * draws through gliBindViewES / gliPresentViewES into IOSurfaces, a second context
 * samples them turned onto the screen as CoreAnimation does (gliSetInteger 0x38e),
 * and the screens are compared: drawn at the full 1136 x 640 and at the panel's
 * 960 x 540 (SURNIA_SMALL). Built by `bash gpu/gli/build.sh glbench`.
 */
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

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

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
    char l[161] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l, sizeof l - 1, fmt, ap);
    va_end(ap);
    size_t n = strlen(l);
    if (!n || l[n - 1] != '\n')
        l[n] = '\n';
    pthread_mutex_lock(&say_lock);
    for (unsigned i = 0; i < 160 && l[i]; i += 8) {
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

static uint8_t pic[2][SW * SH * 4];

static int by_value(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void one(int small, int layers, uint8_t *to)
{
    static struct gl app, scr;
    memset(&app, 0, sizeof app);
    memset(&scr, 0, sizeof scr);
    setenv("SURNIA_SMALL", small ? "1" : "0", 1);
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
        small ? "small" : "full ", layers, ms[0][ROUNDS / 2], ms[0][0], ms[0][ROUNDS - 1], ms[1][ROUNDS / 2], ms[1][0],
        ms[1][ROUNDS - 1], rw, GR(GLenum, &app, glGetError, (C)), GR(GLenum, &scr, glGetError, (C)));
}

/* mean difference a channel, and pixels off by more than 24; turned over in y as a control */
static void compare(void)
{
    for (int over = 0; over < 2; over++) {
        uint64_t sum = 0;
        unsigned far = 0;
        for (int y = 0; y < SH; y++)
            for (int x = 0; x < SW; x++) {
                const uint8_t *p = pic[0] + (y * SW + x) * 4, *q = pic[1] + ((over ? SH - 1 - y : y) * SW + x) * 4;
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
    for (int i = 0; i < 2; i++) {       /* a few pixels: corners, the red sprite, the yellow clear */
        static const int at[6][2] = { { 2, 2 }, { 637, 2 }, { 2, 1133 }, { 637, 1133 }, { 448, 284 }, { 70, 1068 } };
        char l[128] = "";
        for (int k = 0; k < 6; k++) {
            const uint8_t *p = pic[i] + (at[k][1] * SW + at[k][0]) * 4;
            snprintf(l + strlen(l), sizeof l - strlen(l), " %02x%02x%02x", p[0], p[1], p[2]);
        }
        say("GB   %s:%s", i ? "small" : "full ", l);
    }
}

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
    setenv("SURNIA_GL", "1", 1);
    setenv("SURNIA_RIG", "1", 1);   /* no OpenGLES.framework here */
    int rc = gliInitializeLibrary(NULL, NULL, 0, 0, 0);
    say("GB engine: %d", rc);
    one(0, 1, pic[0]);
    one(1, 1, pic[1]);
    compare();
    one(0, 6, NULL);
    one(1, 6, NULL);
    sleep(1);
    say("GB end");
    for (;;)
        sleep(100);
}
