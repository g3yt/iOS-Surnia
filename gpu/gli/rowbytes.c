/*
 * GL_APPLE_row_bytes for Mesa: glPixelStorei(GL_UNPACK_ROW_BYTES_APPLE, n)
 * says a source row is n bytes long. iOS's own frameworks use it in apps
 * (Geometry Dash's launch, 2026-12-22); Mesa answered GL_INVALID_ENUM and read
 * padded rows as if they were packed. Kept here, and turned into
 * GL_UNPACK_ROW_LENGTH (pixels) around each upload. 0 = off.
 */
#include <stdint.h>

#include "gli_priv.h"

#define UNPACK_ROW_BYTES_APPLE 0x8A16
#define UNPACK_ROW_LENGTH      0x0CF2
#define UNPACK_ALIGNMENT       0x0CF5

static void (*o_pixel_store)(GLIContext, GLenum, GLint);
static void (*o_get_integer)(GLIContext, GLenum, GLint *);
static void (*o_teximage)(GLIContext, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
static void (*o_texsubimage)(GLIContext, GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum,
                             const void *);

static GLint pixel_bytes(GLenum fmt, GLenum type)
{
    switch (type) {
    case 0x8033: case 0x8034: case 0x8363: case 0x8365: case 0x8366:    /* 4444, 5551, 565, and the _REV pair */
        return 2;
    case 0x8367:                                                        /* 8888_REV */
        return 4;
    case 0x1401:                                                        /* UNSIGNED_BYTE */
        break;
    default:
        return 0;
    }
    switch (fmt) {
    case 0x1908: case 0x80E1: return 4;                                 /* RGBA, BGRA */
    case 0x1907: return 3;                                              /* RGB */
    case 0x190A: return 2;                                              /* LUMINANCE_ALPHA */
    case 0x1906: case 0x1909: case 0x1903: return 1;                    /* ALPHA, LUMINANCE, RED */
    }
    return 0;
}

struct unpack { GLint length, align; int on; };

static struct unpack begin(GLIContext c, GLenum fmt, GLenum type, const void *p)
{
    struct unpack u = { 0, 4, 0 };
    GLint n = *gli_row_bytes_of(c), b = n > 0 && p ? pixel_bytes(fmt, type) : 0;
    if (!b)
        return u;
    if (n % b) {
        static int said;
        if (said++ < 4)
            gli_log("row bytes %d with %d-byte pixels: not a whole number, rows taken as packed", n, b);
        return u;
    }
    o_get_integer(c, UNPACK_ROW_LENGTH, &u.length);
    o_get_integer(c, UNPACK_ALIGNMENT, &u.align);
    o_pixel_store(c, UNPACK_ROW_LENGTH, n / b);
    o_pixel_store(c, UNPACK_ALIGNMENT, 1);
    u.on = 1;
    return u;
}

static void end(GLIContext c, struct unpack u)
{
    if (!u.on)
        return;
    o_pixel_store(c, UNPACK_ROW_LENGTH, u.length);
    o_pixel_store(c, UNPACK_ALIGNMENT, u.align);
}

/* Ours, for GL Demo's speed test (tiles.c): glPixelStorei(TILES_USE, on),
 * (TILES_LEARN, 0), whose answer glGetIntegerv gives, and (TILES_SAVE, on). */
#define TILES_USE   0x53550002
#define TILES_LEARN 0x53550003
#define TILES_SAVE  0x53550004
static GLint tiles_answer;

static void h_pixel_store(GLIContext c, GLenum name, GLint v)
{
    switch (name) {
    case TILES_USE: gli_tiles_use(v); return;
    case TILES_LEARN: tiles_answer = (GLint)gli_tiles_learn(); return;
    case TILES_SAVE: gli_tiles_save(v); return;
    }
    if (name == UNPACK_ROW_BYTES_APPLE && v >= 0)
        *gli_row_bytes_of(c) = v;
    else
        o_pixel_store(c, name, v);
}

static void h_get_integer(GLIContext c, GLenum name, GLint *v)
{
    if (name == TILES_LEARN && v)
        *v = tiles_answer;
    else if (name == UNPACK_ROW_BYTES_APPLE && v)
        *v = *gli_row_bytes_of(c);
    else
        o_get_integer(c, name, v);
}

static void h_teximage(GLIContext c, GLenum tg, GLint l, GLint ifmt, GLsizei w, GLsizei h, GLint b, GLenum f,
                       GLenum ty, const void *p)
{
    GLint px = pixel_bytes(f, ty);
    if (p && !l && !b && tg == GL_TEXTURE_2D && px) {
        GLint n = *gli_row_bytes_of(c), len = 0, al = 4;
        if (!n) {
            o_get_integer(c, UNPACK_ROW_LENGTH, &len);
            o_get_integer(c, UNPACK_ALIGNMENT, &al);
            n = ((len ? len : w) * px + al - 1) / al * al;
        }
        if (n >= w * px && gli_squeeze(c, w, h, (size_t)n, f, ty, p))
            return;
    }
    struct unpack u = begin(c, f, ty, p);
    /* Without pixels it may become something the GPU draws into: plain. */
    surnia_tile = gli_tiles_wanted && p && !l;
    o_teximage(c, tg, l, ifmt, w, h, b, f, ty, p);
    surnia_tile = false;
    end(c, u);
}

static void h_texsubimage(GLIContext c, GLenum tg, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f,
                          GLenum ty, const void *p)
{
    struct unpack u = begin(c, f, ty, p);
    o_texsubimage(c, tg, l, x, y, w, h, f, ty, p);
    end(c, u);
}

void gli_rowbytes_fill(void **d)
{
#define HOOK(slot, orig, hook)                                                                                         \
    do {                                                                                                               \
        if (!orig)                                                                                                     \
            orig = (__typeof__(orig))d[slot];                                                                          \
        d[slot] = (void *)hook;                                                                                        \
    } while (0)
    gli_squeeze_fill(d);
    HOOK(104, o_get_integer, h_get_integer);
    HOOK(195, o_pixel_store, h_pixel_store);
    HOOK(301, o_teximage, h_teximage);
    HOOK(307, o_texsubimage, h_texsubimage);
#undef HOOK
}
