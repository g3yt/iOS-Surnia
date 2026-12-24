/*
 * A game's textures compressed while they are loaded: 8 bits a pixel instead of 32.
 *
 * Measured on the phone (2026-12-23, 100 turned sprites of 71x71, blended, one texel a pixel):
 * 4.64 ms from plain rows, 3.13 from tiles, 1.79 from DXT5, of which 1.75 is not the texture's.
 * Reading textures from memory was what the GPU's time in Geometry Dash went into.
 *
 * Only for the program named below, which never changes a texture after loading it and has
 * no mipmaps (its imports). A texture that would lose too much (under MIN_DB) stays as it is.
 * /private/var/surnia-gl-plaintex turns it off.
 */
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bc3.h"
#include "gli_priv.h"
#include "widen.h"

#define DXT5 0x83F3
enum { LEAST = 64 * 64, BIG = 256 * 256 };
/* squared error a channel for 28 dB: 255^2 / 10^2.8 */
#define MOST_ERROR 103u

static void (*o_compressed)(GLIContext, GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *);
int gli_squeeze_on = -1;

struct part { uint8_t *out; const uint8_t *px; size_t stride; unsigned w, h, r0, r1, fmt, type; uint64_t err; int bad; };

static void *work(void *arg)
{
    struct part *p = arg;
    if (p->fmt == GL_RGBA && p->type == GL_UNSIGNED_BYTE) {
        p->err = bc3_rows(p->out, p->px, p->stride, p->w, p->h, p->r0, p->r1);
        return NULL;
    }
    uint8_t *four = malloc((size_t)p->w * 16);          /* a row of blocks, widened */
    p->bad = !four;
    for (unsigned r = p->r0; r < p->r1 && !p->bad; r++) {
        unsigned y0 = r * 4, n = p->h - y0 < 4 ? p->h - y0 : 4;
        for (unsigned y = 0; y < n; y++)
            p->bad |= !widen_row(four + (size_t)y * p->w * 4, p->px + (y0 + y) * p->stride, p->w, p->fmt, p->type);
        p->err += bc3_rows(p->out + (size_t)r * ((p->w + 3) / 4) * 16, four, (size_t)p->w * 4, p->w, n, 0, 1);
    }
    free(four);
    return NULL;
}

/* Pixels for level 0 of the bound 2D texture; 1 when it has them, compressed. The game's big
 * sheets are 16 bits a pixel (4444), which Mesa made plain 32 bit rows of (2026-12-23). */
int gli_squeeze(GLIContext c, GLsizei w, GLsizei h, size_t stride, GLenum fmt, GLenum type, const void *px)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (gli_squeeze_on < 0) {
        const char *me = getprogname();
        gli_squeeze_on = me && !strcmp(me, "GeometryJump") && access("/private/var/surnia-gl-plaintex", F_OK);
    }
    if (!gli_squeeze_on || !o_compressed || w < 4 || h < 4 || w > 4096 || h > 4096 || w * h < LEAST)
        return 0;
    pthread_once(&once, bc3_init);
    size_t n = bc3_size((unsigned)w, (unsigned)h);
    uint8_t *out = malloc(n);
    if (!out)
        return 0;
    uint64_t t0 = mach_absolute_time();
    unsigned rows = ((unsigned)h + 3) / 4;
    struct part p[2] = { { out, px, stride, (unsigned)w, (unsigned)h, 0, rows, fmt, type, 0, 0 } };
    pthread_t th;
    int two = 0;
    if (w * h >= BIG) {
        p[1] = p[0];
        p[0].r1 = p[1].r0 = rows / 2;
        two = !pthread_create(&th, NULL, work, &p[1]);
        if (!two)
            work(&p[1]);
    }
    work(&p[0]);
    if (two)
        pthread_join(th, NULL);
    unsigned err = (unsigned)((p[0].err + p[1].err) / ((uint64_t)w * (uint64_t)h * 4));
    int good = err <= MOST_ERROR && !p[0].bad && !p[1].bad;
    if (good)
        o_compressed(c, GL_TEXTURE_2D, 0, DXT5, w, h, 0, (GLsizei)n, out);
    free(out);
    static unsigned said, ms_all;
    unsigned ms = (unsigned)((mach_absolute_time() - t0) / 19200u);
    ms_all += ms;
    if (said++ < 60)
        gli_log("squeeze: %dx%d (%x/%x) in %u ms (%u in all), mean square error %u%s", w, h, fmt, type, ms, ms_all, err,
                good ? "" : ": left as it is");
    return good;
}

void gli_squeeze_fill(void **d)
{
    int s = gli_slot_of("glCompressedTexImage2D");
    if (!o_compressed && s >= 0)
        o_compressed = (__typeof__(o_compressed))d[s];
}
