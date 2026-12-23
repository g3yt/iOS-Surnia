/*
 * How wide the GPU's tiles should be, measured in the program itself.
 *
 * The screen's picture is ordinary iOS memory in plain rows, mapped for the GPU in
 * 4 KB pages, and a row is 4608 bytes: writing out a tile touches a new page every
 * row, and a screen 6 tiles wide visits every page 6 times. A simple frame
 * costs 3.7 ms on the screen but at most 2.1 ms into the GPU's own (1 MB pages)
 * memory (2026-12-22). Wider, flatter tiles visit fewer pages, but there are more of
 * them (1136x640: 6x4 = 24, 4x7 = 28, 3x10 = 30, 2x20 = 40).
 *
 * As in nodepth.c, not taken on trust: each layout gets BLOCK frames in turn, there
 * and back again, the GPU's time is added up, and the best stays.
 * /private/var/surnia-gl-bins keeps Mesa's own.
 */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gli_priv.h"

enum { WARM = 120, BLOCK = 20, WAYS = 4, ROUNDS = 8 };
static const unsigned cols[WAYS] = { 0, 4, 3, 2 };
extern unsigned surnia_bins;            /* Mesa patch 0011 */

static int allowed(void)
{
    static int yes = -1;
    if (yes < 0) {
        const char *me = getprogname();
        yes = me && (!strcmp(me, "GeometryJump") || !strcmp(me, "GLDemo")) &&
              access("/private/var/surnia-gl-bins", F_OK);
    }
    return yes;
}

/* After each present. One screen a program: the state is the program's, not a context's. */
void gli_bins_frame(uint64_t (*busy)(void))
{
    static uint64_t sum[WAYS], last;
    static unsigned frames, blocks, tiles[WAYS], tiles0, done;
    if (!allowed() || done || ++frames < WARM || (frames - WARM) % BLOCK)
        return;
    uint64_t now = busy();
    if (!now) {
        done = 1;
        return;
    }
    if (frames > WARM) {
        unsigned w = blocks / WAYS % 2 ? WAYS - 1 - blocks % WAYS : blocks % WAYS;
        sum[w] += now - last;
        tiles[w] += surnia_fd.tiles - tiles0;
        blocks++;
    }
    last = now;
    tiles0 = surnia_fd.tiles;
    if (blocks == WAYS * ROUNDS) {
        unsigned best = 0;
        double f = ROUNDS * BLOCK * 400e3;
        for (unsigned w = 0; w < WAYS; w++) {
            gli_log("bins: %u across: GPU %.2f ms a frame, %.1f tiles", cols[w], (double)sum[w] / f,
                    (double)tiles[w] / (ROUNDS * BLOCK));
            if (sum[w] < sum[best])
                best = w;
        }
        surnia_bins = cols[best];
        done = 1;
        gli_log("bins: %u across from now on (0: Mesa's own)", surnia_bins);
        return;
    }
    surnia_bins = cols[blocks / WAYS % 2 ? WAYS - 1 - blocks % WAYS : blocks % WAYS];
}
