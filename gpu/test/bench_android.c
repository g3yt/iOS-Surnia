/*
 * The speed test (bench.h) on the phone's stock Android, against the vendor's
 * own Adreno driver: a plain program for adb shell, off screen through an EGL
 * pbuffer context. No NDK: zig's compiler, and stub libraries that only name
 * the symbols (tools/android/build-bench.sh), so the phone's own libEGL,
 * libGLESv2 and bionic are used.
 */
#include <stdint.h>
#include <stddef.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

int printf(const char *fmt, ...);
int fflush(void *f);
void exit(int);
struct timespec_ { long s, ns; };
int clock_gettime(int id, struct timespec_ *t);
void __libc_init(void *raw, void (*onexit)(void), int (*main)(int, char **, char **), void *const *structors);

static double bench_now(void)
{
    struct timespec_ t;
    clock_gettime(1, &t);
    return (double)t.s + (double)t.ns / 1e9;
}
#define BENCH_SAY(fmt, ...) (printf(fmt "\n", ##__VA_ARGS__), fflush(NULL))
#include "bench.h"
#ifdef CAPTURE
#include "../../tools/android/gpucap.h"
#endif

static int run(int argc, char **argv, char **env)
{
    (void)argc; (void)argv; (void)env;
#ifdef CAPTURE
    for (int i = 1; i < argc && cap_npoke < 8; i++) {
        const char *a = argv[i];
        cap_poke[cap_npoke].reg = cap_hex(&a);
        cap_poke[cap_npoke++].val = cap_hex(&a);
    }
#endif
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    static const EGLint want[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                   EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    static const EGLint size[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    static const EGLint ver[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLConfig c;
    EGLint n = 0;
    if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, want, &c, 1, &n) || n < 1) {
        printf("no EGL config (%x)\n", eglGetError());
        return 1;
    }
    EGLSurface s = eglCreatePbufferSurface(d, c, size);
    EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, ver);
    if (!eglMakeCurrent(d, s, s, x)) {
        printf("no context (%x)\n", eglGetError());
        return 1;
    }
#if defined CAPTURE && CAPTURE == -2    /* A/B: each scene with and without the change in turn, in one
                                           process: single runs differ by up to 20% on their own */
    enum { ROUNDS = 10 };
    static uint32_t px;
    static double ms[2][ROUNDS];
    bn_setup();
    for (int s = 0; s < BN_SCENES; s++) {
        for (int r = 0; r < 2 * ROUNDS; r++) {
            cap_poke_on = (r ^ r >> 1) & 1;             /* A B B A */
            for (int f = 0; f < 3; f++)
                bn_frame(s, f);
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
            double t0 = bench_now();
            int n = 0;
            for (; bench_now() - t0 < 0.2; n++) {
                bn_frame(s, n);
                glFlush();
            }
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
            double v = (bench_now() - t0) * 1e3 / n;
            int k = r / 2;                              /* sorted in */
            for (; k > 0 && ms[cap_poke_on][k - 1] > v; k--)
                ms[cap_poke_on][k] = ms[cap_poke_on][k - 1];
            ms[cap_poke_on][k] = v;
        }
        printf("%-24s vendor %6.2f ms (%.2f-%.2f)  changed %6.2f ms (%.2f-%.2f)  %+.1f%%\n", bn_scene[s].name,
               ms[0][ROUNDS / 2], ms[0][0], ms[0][ROUNDS - 1], ms[1][ROUNDS / 2], ms[1][0], ms[1][ROUNDS - 1],
               (ms[1][ROUNDS / 2] / ms[0][ROUNDS / 2] - 1) * 100);
    }
    return 0;
#elif defined CAPTURE && CAPTURE < 0       /* the whole test, with registers changed */
    float fps_[BN_SCENES];
    int rc = bench_run(fps_);
    for (int i = 0; i < cap_npoke; i++)
        printf("poke %04x = %x: %d times\n", cap_poke[i].reg, cap_poke[i].val, cap_poke[i].hits);
    return rc;
#elif defined CAPTURE          /* one frame of scene CAPTURE, its commands written out */
    static uint32_t px;
    bn_setup();
    for (int i = 0; i < 6; i++)
        bn_frame(CAPTURE, i);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
    bn_frame(CAPTURE, 6);
    cap_now = CAPTURE_SUBMIT;       /* 1: the binning pass, 2: the tiles */
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
    printf("cap: %d submits, %d buffers, error %x\n", cap_submits, cap_n, glGetError());
    return 0;
#endif
    float fps[BN_SCENES];
    return bench_run(fps);
}

__attribute__((used)) static void start_c(void *raw)
{
    static void *const none[2] = { (void *)-1, 0 };
    static void *const *const structors[3] = { none, none, none };
    __libc_init(raw, 0, run, (void *const *)structors);
    exit(1);
}
__attribute__((naked, used, visibility("default"))) void _start(void)
{
    __asm__("mov r0, sp\n bic sp, sp, #15\n bl start_c\n");
}
