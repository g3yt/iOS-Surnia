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

static int run(int argc, char **argv, char **env)
{
    (void)argc; (void)argv; (void)env;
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
