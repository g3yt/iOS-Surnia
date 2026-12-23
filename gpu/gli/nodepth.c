/*
 * A depth buffer that decides nothing costs a third of the GPU's tile memory:
 * Geometry Dash's screen is drawn in 42 tiles with it, about 24 without.
 *
 * The game (cocos2d) clears depth to 1.0 and tests with GL_LEQUAL (seen in its
 * code at 0x10b76c), with every sprite at the same depth: every pixel passes.
 * So for the programs named below the test is left out: glEnable, glDisable
 * and glIsEnabled of GL_DEPTH_TEST only remember what was asked, and glClear
 * loses its depth bit.
 *
 * Measured in the game, on and off in turn for 480 frames each (2026-12-23):
 * 14.32 ms of GPU time a frame with it, 13.67 without. (That trial ran at the
 * start of every session, half of it with the slower way; it is gone.)
 * /private/var/surnia-gl-depth keeps the test on.
 */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gli_priv.h"

#define DEPTH_TEST 0x0B71
#define DEPTH_BIT  0x0100u

static void (*o_clear)(GLIContext, GLbitfield);
static void (*o_enable)(GLIContext, GLenum);
static void (*o_disable)(GLIContext, GLenum);
static GLboolean (*o_is_enabled)(GLIContext, GLenum);

static int allowed(void)
{
    static int yes = -1;
    if (yes < 0) {
        const char *me = getprogname();
        yes = me && !strcmp(me, "GeometryJump") && access("/private/var/surnia-gl-depth", F_OK);
    }
    return yes;
}

static void h_clear(GLIContext c, GLbitfield m)
{
    if (gli_nodepth_of(c)->off && !(m &= ~DEPTH_BIT))
        return;
    o_clear(c, m);
}

static void h_enable(GLIContext c, GLenum cap)
{
    struct gli_nodepth *n = gli_nodepth_of(c);
    if (n->off && cap == DEPTH_TEST)
        n->wanted = 1;
    else
        o_enable(c, cap);
}

static void h_disable(GLIContext c, GLenum cap)
{
    struct gli_nodepth *n = gli_nodepth_of(c);
    if (n->off && cap == DEPTH_TEST)
        n->wanted = 0;
    else
        o_disable(c, cap);
}

static GLboolean h_is_enabled(GLIContext c, GLenum cap)
{
    struct gli_nodepth *n = gli_nodepth_of(c);
    return n->off && cap == DEPTH_TEST ? (GLboolean)n->wanted : o_is_enabled(c, cap);
}

static void set(GLIContext c, int off)
{
    struct gli_nodepth *n = gli_nodepth_of(c);
    if (off && !n->off) {
        n->wanted = o_is_enabled(c, DEPTH_TEST);
        o_disable(c, DEPTH_TEST);
    } else if (!off && n->off && n->wanted) {
        o_enable(c, DEPTH_TEST);
    }
    n->off = off;
}

/* After each present, so depth goes away between frames only. */
void gli_nodepth_frame(GLIContext c)
{
    struct gli_nodepth *n = gli_nodepth_of(c);
    if (n->off || !allowed() || !o_enable)
        return;
    set(c, 1);
    gli_log("depth: left out from now on");
}

void gli_nodepth_fill(void **d)
{
    if (!allowed())
        return;
#define HOOK(slot, orig, hook)                                                                                         \
    do {                                                                                                               \
        if (!orig)                                                                                                     \
            orig = (__typeof__(orig))d[slot];                                                                          \
        d[slot] = (void *)hook;                                                                                        \
    } while (0)
    HOOK(10, o_clear, h_clear);
    HOOK(72, o_enable, h_enable);
    HOOK(63, o_disable, h_disable);
    HOOK(143, o_is_enabled, h_is_enabled);
#undef HOOK
}
