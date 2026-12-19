/*
 * Where a GL client's time goes, for the engine's log: the calls that can be
 * slow (draws, which compile shader variants on first use; shader compiles
 * and links; texture uploads; flushes and finishes, which wait for or kick
 * the GPU) are timed. A call over SLOW_MS is logged on its own; every 5 s a
 * summary gives each kind's count, total and longest time, and the share of
 * the wall clock spent in all of them.
 *
 * Installed last (gli_timing_fill), so it times what the other hooks
 * (iosurface.c) add too.
 */
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>

#include "gli_priv.h"

#define SLOW_MS 100.0

enum { K_DRAW, K_COMPILE, K_LINK, K_TEXIMAGE, K_READPIXELS, K_FLUSH, K_FINISH, K_N };
static const char *const kname[K_N] = { "draw", "compile", "link", "teximage", "readpixels", "flush", "finish" };

static struct {
    unsigned n;
    double ms, max;
} st[K_N];
static double t_start, t_last;
static unsigned slow_logged;

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1e3 + tv.tv_usec / 1e3;
}

static void account(int k, double t0)
{
    double t = now_ms(), dt = t - t0;
    st[k].n++;
    st[k].ms += dt;
    if (dt > st[k].max)
        st[k].max = dt;
    if (dt >= SLOW_MS && slow_logged++ < 200)
        gli_log("timing: slow %s: %.0f ms", kname[k], dt);
    if (!t_last)
        t_last = t;
    else if (t - t_last >= 5000) {
        double wall = t - t_last, sum = 0;
        char line[512];
        int o = 0;
        for (int i = 0; i < K_N; i++) {
            sum += st[i].ms;
            if (st[i].n && o < (int)sizeof line - 64)
                o += snprintf(line + o, sizeof line - (size_t)o, " %s %u/%.0f/%.0f", kname[i], st[i].n, st[i].ms,
                              st[i].max);
        }
        gli_log("timing: last %.1f s (count/total ms/max ms):%s; %.0f%% of the time in these", wall / 1e3, line,
                sum / wall * 100);
        for (int i = 0; i < K_N; i++)
            st[i].n = 0, st[i].ms = st[i].max = 0;
        t_last = t;
    }
}

static void (*o_draw_arrays)(GLIContext, GLenum, GLint, GLsizei);
static void (*o_draw_elements)(GLIContext, GLenum, GLsizei, GLenum, const void *);
static void (*o_compile)(GLIContext, GLuint);
static void (*o_link)(GLIContext, GLuint);
static void (*o_teximage)(GLIContext, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
static void (*o_texsubimage)(GLIContext, GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum,
                             const void *);
static void (*o_readpixels)(GLIContext, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
static void (*o_flush)(GLIContext);
static void (*o_finish)(GLIContext);

static void h_draw_arrays(GLIContext c, GLenum m, GLint f, GLsizei n)
{
    double t0 = now_ms();
    o_draw_arrays(c, m, f, n);
    account(K_DRAW, t0);
}

static void h_draw_elements(GLIContext c, GLenum m, GLsizei n, GLenum t, const void *i)
{
    double t0 = now_ms();
    o_draw_elements(c, m, n, t, i);
    account(K_DRAW, t0);
}

static void h_compile(GLIContext c, GLuint s)
{
    double t0 = now_ms();
    o_compile(c, s);
    account(K_COMPILE, t0);
}

static void h_link(GLIContext c, GLuint p)
{
    double t0 = now_ms();
    o_link(c, p);
    account(K_LINK, t0);
}

static void h_teximage(GLIContext c, GLenum tg, GLint l, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum f,
                       GLenum ty, const void *p)
{
    double t0 = now_ms();
    o_teximage(c, tg, l, ifmt, w, h, b, f, ty, p);
    account(K_TEXIMAGE, t0);
}

static void h_texsubimage(GLIContext c, GLenum tg, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f,
                          GLenum ty, const void *p)
{
    double t0 = now_ms();
    o_texsubimage(c, tg, l, x, y, w, h, f, ty, p);
    account(K_TEXIMAGE, t0);
}

static void h_readpixels(GLIContext c, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, void *p)
{
    double t0 = now_ms();
    o_readpixels(c, x, y, w, h, f, ty, p);
    account(K_READPIXELS, t0);
}

static void h_flush(GLIContext c)
{
    double t0 = now_ms();
    o_flush(c);
    account(K_FLUSH, t0);
}

static void h_finish(GLIContext c)
{
    double t0 = now_ms();
    o_finish(c);
    account(K_FINISH, t0);
}

void gli_timing_fill(void **d)
{
    if (!t_start)
        t_start = now_ms();
#define HOOK(slot, orig, hook)                                                                                         \
    do {                                                                                                               \
        if (!orig)                                                                                                     \
            orig = (__typeof__(orig))d[slot];                                                                          \
        d[slot] = (void *)hook;                                                                                        \
    } while (0)
    HOOK(65, o_draw_arrays, h_draw_arrays);
    HOOK(67, o_draw_elements, h_draw_elements);
    HOOK(596, o_compile, h_compile);
    HOOK(599, o_link, h_link);
    HOOK(301, o_teximage, h_teximage);
    HOOK(307, o_texsubimage, h_texsubimage);
    HOOK(237, o_readpixels, h_readpixels);
    HOOK(90, o_flush, h_flush);
    HOOK(89, o_finish, h_finish);
#undef HOOK
}
