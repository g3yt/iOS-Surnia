/*
 * iosurftest: IOSurface-backed textures in surnia's GL engine (GPU plan
 * step 5, the part CoreAnimation needs), through OpenGLES's own
 * -[EAGLContext texImageIOSurface:target:internalFormat:width:height:
 * format:type:plane:invert:], as CoreAnimation calls it.
 *
 *   1. a 64x64 'BGRA' surface filled by the CPU (B = 4x, G = 4y, R = 0x80)
 *      backs texture A; another surface backs texture B, colour attachment
 *      of a framebuffer;
 *   2. a full-screen quad samples A into B; after glFlush, surface B's memory
 *      must equal surface A's (the engine reads B back into it);
 *   3. the CPU changes surface A (R = 0x20); binding A again must pick that
 *      up (IOSurfaceGetSeed), and the next draw + flush shows it in B;
 *   4. the same at 640x1136, 20 frames with A changed every frame: what one
 *      CoreAnimation frame through the engine costs.
 *
 * Log in /private/var/surnia-iosurftest.txt; the engine's messages in
 * /private/var/surnia-iosurftest-mesa.txt (org.surnia.iosurftest.plist, which
 * sets SURNIA_GL=1).
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

typedef struct objc_object *id;
typedef struct objc_selector *SEL;
id objc_getClass(const char *name);
SEL sel_registerName(const char *name);
void objc_msgSend(void);
void *objc_autoreleasePoolPush(void);

typedef const void *CFTypeRef;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef struct __CFDictionary *CFMutableDictionaryRef;
typedef struct __IOSurface *IOSurfaceRef;
extern const CFTypeRef kCFBooleanTrue;
extern const char kCFTypeDictionaryKeyCallBacks[], kCFTypeDictionaryValueCallBacks[];
CFMutableDictionaryRef CFDictionaryCreateMutable(const void *, long, const void *, const void *);
void CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
CFTypeRef CFNumberCreate(const void *, long type, const void *value);
void CFRelease(CFTypeRef);
extern const CFTypeRef kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat,
    kIOSurfaceIsGlobal;
IOSurfaceRef IOSurfaceCreate(CFDictionaryRef);
void *IOSurfaceGetBaseAddress(IOSurfaceRef);
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef);
int IOSurfaceLock(IOSurfaceRef, uint32_t, uint32_t *);
int IOSurfaceUnlock(IOSurfaceRef, uint32_t, uint32_t *);

#define LOGFILE "/private/var/surnia-iosurftest.txt"
#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)

static FILE *out;
static int failures;
static id ctx;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
    fsync(fileno(out));
}

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1e3 + tv.tv_usec / 1e3;
}

static void on_crash(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    void *bt[48];
    int n = backtrace(bt, 48);
    fprintf(out, "CRASH: signal %d at address %p:\n", sig, si ? si->si_addr : NULL);
    for (int i = 0; i < n; i++) {
        Dl_info di;
        if (dladdr(bt[i], &di) && di.dli_fname) {
            const char *base = strrchr(di.dli_fname, '/');
            fprintf(out, "  %2d %s+%#lx %s\n", i, base ? base + 1 : di.dli_fname,
                    (long)((char *)bt[i] - (char *)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
        }
    }
    fflush(out);
    _exit(128 + sig);
}

static void check_gl(const char *what)
{
    GLenum e = glGetError();
    if (e != GL_NO_ERROR) {
        say("FAIL: GL error %#x after %s", e, what);
        failures++;
    }
}

static IOSurfaceRef make_surface(int w, int h)
{
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, kCFTypeDictionaryKeyCallBacks,
                                                         kCFTypeDictionaryValueCallBacks);
    int32_t bpe = 4, fmt = 0x42475241; /* 'BGRA' */
    CFTypeRef nw = CFNumberCreate(NULL, 3, &w), nh = CFNumberCreate(NULL, 3, &h), nb = CFNumberCreate(NULL, 3, &bpe),
              nf = CFNumberCreate(NULL, 3, &fmt);
    CFDictionarySetValue(d, kIOSurfaceWidth, nw);
    CFDictionarySetValue(d, kIOSurfaceHeight, nh);
    CFDictionarySetValue(d, kIOSurfaceBytesPerElement, nb);
    CFDictionarySetValue(d, kIOSurfacePixelFormat, nf);
    CFDictionarySetValue(d, kIOSurfaceIsGlobal, kCFBooleanTrue);
    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(nw);
    CFRelease(nh);
    CFRelease(nb);
    CFRelease(nf);
    CFRelease(d);
    return s;
}

/* B = 4x, G = 4y (wrapping), R = r, A = 0xff */
static void fill(IOSurfaceRef s, int w, int h, uint8_t r)
{
    IOSurfaceLock(s, 0, NULL);
    uint8_t *p = IOSurfaceGetBaseAddress(s);
    size_t bpr = IOSurfaceGetBytesPerRow(s);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *q = p + (size_t)y * bpr + (size_t)x * 4;
            q[0] = (uint8_t)(x * 4);
            q[1] = (uint8_t)(y * 4);
            q[2] = r;
            q[3] = 0xff;
        }
    IOSurfaceUnlock(s, 0, NULL);
}

/* Surface b against a's pattern with R = r: the number of pixels off by more than 2. */
static int compare(IOSurfaceRef b, int w, int h, uint8_t r, int *first_x, int *first_y, uint32_t *got)
{
    int bad = 0;
    IOSurfaceLock(b, 1, NULL);
    const uint8_t *p = IOSurfaceGetBaseAddress(b);
    size_t bpr = IOSurfaceGetBytesPerRow(b);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *q = p + (size_t)y * bpr + (size_t)x * 4;
            int e[4] = { (uint8_t)(x * 4), (uint8_t)(y * 4), r, 0xff };
            int off = 0;
            for (int k = 0; k < 4; k++)
                if (q[k] > e[k] + 2 || q[k] + 2 < e[k])
                    off = 1;
            if (off && !bad++) {
                *first_x = x;
                *first_y = y;
                *got = (uint32_t)q[3] << 24 | (uint32_t)q[2] << 16 | (uint32_t)q[1] << 8 | q[0];
            }
        }
    IOSurfaceUnlock(b, 1, NULL);
    return bad;
}

static int tex_from_surface(GLuint tex, IOSurfaceRef s, int w, int h)
{
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    /* as attachImage:toCoreSurface: does for 'BGRA': RGBA, BGRA, 8888_REV */
    return MSG(int, id, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, int)(
        ctx, sel_registerName("texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:"),
        (id)s, GL_TEXTURE_2D, GL_RGBA, (unsigned)w, (unsigned)h, 0x80e1, 0x8367, 0, 0);
}

static GLuint prog;

static void draw(GLuint fb, GLuint src, int w, int h)
{
    static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glViewport(0, 0, w, h);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFlush();
}

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    return s;
}

/* One size: surfaces a (source) and b (target); returns 0 on success. */
static int round_trip(int w, int h, int frames)
{
    IOSurfaceRef a = make_surface(w, h), b = make_surface(w, h);
    if (!a || !b) {
        say("FAIL: IOSurfaceCreate %dx%d", w, h);
        failures++;
        return 1;
    }
    fill(a, w, h, 0x80);
    GLuint tex[2], fb;
    glGenTextures(2, tex);
    double t0 = now_ms();
    int ok_a = tex_from_surface(tex[0], a, w, h), ok_b = tex_from_surface(tex[1], b, w, h);
    say("%dx%d: texImageIOSurface %d, %d in %.1f ms", w, h, ok_a, ok_b, now_ms() - t0);
    if (!ok_a || !ok_b) {
        failures++;
        return 1;
    }
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[1], 0);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    say("   framebuffer on surface B: status %#x%s", st, st == GL_FRAMEBUFFER_COMPLETE ? "" : " (FAIL)");
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        failures++;
        return 1;
    }
    check_gl("setup");

    int fx = 0, fy = 0, bad;
    uint32_t got = 0;
    t0 = now_ms();
    draw(fb, tex[0], w, h);
    bad = compare(b, w, h, 0x80, &fx, &fy, &got);
    say("   A drawn into B, flushed: %d of %d pixels wrong%s (%.1f ms)", bad, w * h, bad ? "" : ", B = A", now_ms() - t0);
    if (bad) {
        say("   first wrong at %d,%d: %08x", fx, fy, got);
        failures++;
    }

    fill(a, w, h, 0x20);
    t0 = now_ms();
    draw(fb, tex[0], w, h);
    bad = compare(b, w, h, 0x20, &fx, &fy, &got);
    say("   A changed by the CPU, drawn again: %d wrong%s (%.1f ms)", bad, bad ? "" : ", B follows A", now_ms() - t0);
    if (bad) {
        say("   first wrong at %d,%d: %08x", fx, fy, got);
        failures++;
    }
    check_gl("draws");

    if (frames) {
        double tf = 0, td = 0;
        for (int i = 0; i < frames; i++) {
            double f0 = now_ms();
            fill(a, w, h, (uint8_t)(i * 8));
            double f1 = now_ms();
            draw(fb, tex[0], w, h);
            td += now_ms() - f1;
            tf += f1 - f0;
        }
        say("   %d frames: %.1f ms a frame through the engine (upload + draw + readback), +%.1f ms the CPU fill",
            frames, td / frames, tf / frames);
    }
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(2, tex);
    CFRelease(a);
    CFRelease(b);
    return 0;
}

/*
 * GPU throughput, no IOSurfaces (no copies): a 640x1136 RGBA texture as the
 * target, another as the source. Each test runs `n` times inside one frame,
 * then glFinish; the time per item and the pixel rate. CoreAnimation's
 * frames waited 20-30 ms for the GPU for 10-30 draws (runs C13-C18): is the
 * GPU that slow per pixel, or is that much drawn?
 */
static void bench_one(const char *what, int n, int w, int h, int blend, int clear, GLuint fb, GLuint src)
{
    static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glViewport(0, 0, w, h);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, src);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glEnableVertexAttribArray(0);
    if (blend) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glDisable(GL_BLEND);
    }
    glFinish();
    double best = 1e9, sum = 0;
    for (int rep = 0; rep < 5; rep++) {
        double t0 = now_ms();
        for (int i = 0; i < n; i++) {
            if (clear) {
                glClearColor(i & 1, 0, 0, 1);
                glClear(GL_COLOR_BUFFER_BIT);
            } else {
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
        }
        glFinish();
        double dt = now_ms() - t0;
        sum += dt;
        if (dt < best)
            best = dt;
    }
    glDisable(GL_BLEND);
    double per = n ? best / n : best;
    say("   %-34s %2d in a frame: %6.2f ms each (best of 5; average frame %.1f ms)%s%.0f Mpixel/s", what, n, per,
        sum / 5, n ? ", " : "", n ? (double)w * h / (per * 1000.0) : 0.0);
}

static void bench(void)
{
    const int w = 640, h = 1136;
    say("GPU benchmark, %dx%d RGBA, no IOSurfaces:", w, h);
    GLuint tex[2], fb;
    glGenTextures(2, tex);
    uint32_t *px = malloc((size_t)w * h * 4);
    for (int i = 0; px && i < w * h; i++)
        px[i] = 0x80402010u ^ (uint32_t)(i * 2654435761u);
    for (int k = 0; k < 2; k++) {
        glBindTexture(GL_TEXTURE_2D, tex[k]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, k ? NULL : px);
    }
    free(px);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[1], 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        say("   FAIL: benchmark framebuffer incomplete");
        failures++;
        return;
    }
    bench_one("empty frame (submit + wait)", 0, w, h, 0, 0, fb, tex[0]);
    bench_one("clear, full screen", 1, w, h, 0, 1, fb, tex[0]);
    bench_one("clear, full screen", 10, w, h, 0, 1, fb, tex[0]);
    bench_one("textured quad, full screen", 1, w, h, 0, 0, fb, tex[0]);
    bench_one("textured quad, full screen", 10, w, h, 0, 0, fb, tex[0]);
    bench_one("blended quad, full screen", 10, w, h, 1, 0, fb, tex[0]);
    bench_one("textured quad, 64x64", 10, 64, 64, 0, 0, fb, tex[0]);
    check_gl("benchmark");
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(2, tex);
}

int main(void)
{
    out = fopen(LOGFILE, "w");
    if (!out)
        return 1;
    say("iosurftest: IOSurface textures through texImageIOSurface: and surnia's engine (GPU plan step 5)");
    struct sigaction sa = { 0 };
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    objc_autoreleasePoolPush();

    id cls = objc_getClass("EAGLContext");
    ctx = MSG(id, unsigned)(MSG(id)(cls, sel_registerName("alloc")), sel_registerName("initWithAPI:"), 2);
    if (!ctx || !MSG(signed char, id)(cls, sel_registerName("setCurrentContext:"), ctx)) {
        say("FAIL: no EAGLContext");
        return 1;
    }
    prog = glCreateProgram();
    glAttachShader(prog, shader(GL_VERTEX_SHADER, "attribute vec2 pos;\nvarying vec2 uv;\n"
                                                  "void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n"));
    glAttachShader(prog, shader(GL_FRAGMENT_SHADER, "precision highp float;\nvarying vec2 uv;\nuniform sampler2D t;\n"
                                                    "void main() { gl_FragColor = texture2D(t, uv); }\n"));
    glBindAttribLocation(prog, 0, "pos");
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        say("FAIL: program");
        return 1;
    }

    round_trip(64, 64, 0);
    round_trip(640, 1136, 20);
    bench();
    say("iosurftest: %s (%d failures)", failures ? "FAILED" : "ALL OK", failures);
    return failures != 0;
}
