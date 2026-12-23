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
 * Not taken on trust: after WARM frames depth goes on and off every BLOCK
 * frames while the GPU's time is added up for each, and the faster way stays.
 * /private/var/surnia-gl-depth keeps the test on.
 */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gli_priv.h"

#define DEPTH_TEST 0x0B71
#define DEPTH_BIT  0x0100u
enum { WARM = 120, BLOCK = 30, PAIRS = 16 };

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

/* After each present, so depth changes between frames only. busy: the GPU's
 * busy cycles so far (0: unknown). */
void gli_nodepth_frame(GLIContext c, uint64_t (*busy)(void))
{
    struct gli_nodepth *n = gli_nodepth_of(c);
    if (!allowed() || n->done || !o_enable || ++n->frames < WARM || (n->frames - WARM) % BLOCK)
        return;
    uint64_t now = busy();
    if (!now) {
        n->done = 1;
        gli_log("depth: this kernel does not tell the GPU's time: left on");
        return;
    }
    if (n->frames > WARM) {
        n->busy[n->off] += now - n->last;
        n->draws[n->off] += surnia_fd.draws - n->fd.draws;
        n->tiles[n->off] += surnia_fd.tiles - n->fd.tiles;
        n->blocks++;
    }
    n->last = now;
    n->fd = surnia_fd;
    if (n->blocks && n->blocks % 8 == 0) {
        double f = n->blocks / 2 * BLOCK;
        gli_log("depth: over %u frames each, GPU ms a frame: %.2f with (%.0f tiles, %.0f draws), %.2f without (%.0f "
                "tiles, %.0f draws)",
                n->blocks / 2 * BLOCK, (double)n->busy[0] / 400e3 / f, n->tiles[0] / f, n->draws[0] / f,
                (double)n->busy[1] / 400e3 / f, n->tiles[1] / f, n->draws[1] / f);
    }
    if (n->blocks == 2 * PAIRS) {
        int off = n->busy[1] < n->busy[0];
        n->done = 1;
        set(c, off);
        gli_log("depth: %s from now on", off ? "left out" : "kept");
        return;
    }
    /* with, without, without, with: a level that gets heavier favours neither */
    set(c, (n->blocks + 1) / 2 % 2);
}

int gli_nodepth_settled(GLIContext c) { return !allowed() || gli_nodepth_of(c)->done; }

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
