/*
 * Textures in the GPU's 4x4 tiles, arranged by the CPU (Mesa patch 0010).
 *
 * Tiled by the GPU itself, every textured scene of the speed test came out
 * different (2026-12-22), though 50% faster with turned sprites. So the order
 * in which the texture unit reads is measured: a tiled texture's memory gets
 * its word numbers as pixels, is drawn one to one into a plain target, and
 * each pixel read back names the word it came from. The order found in the
 * first block must explain every pixel of four sizes, or tiles stay off.
 *
 * GL Demo asks for this with glPixelStorei (rowbytes.c), compares pictures and
 * speed, and then has the order written to FILE_; other programs read it at
 * their start. tools/sd_update.sh sets the file back to "0".
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gli_priv.h"

#define FILE_ "/private/var/surnia-gl-tiled"
#define COPY_ "/Library/Surnia/gl-tiled"     /* for sandboxed apps: tools/sd_update.sh copies it */
#define MAX_BLOCK 32

static unsigned learned;                /* pixels a block's side; 0: nothing known */
int gli_tiles_wanted;

static _glapi_proc proc(const char *name) { return gli_proc(_mesa_glapi_get_proc_offset(name)); }
#define F(ret, name, args) ((ret (GLAPIENTRYP) args)proc(name))

static int is_order(const uint16_t *o, unsigned n)
{
    static uint8_t seen[MAX_BLOCK * MAX_BLOCK];
    memset(seen, 0, sizeof seen);
    for (unsigned i = 0; i < n * n; i++) {
        if (o[i] >= n * n || seen[o[i]])
            return 0;
        seen[o[i]] = 1;
    }
    return 1;
}

static GLuint texture(int w, int h, const void *px, int tiled)
{
    GLuint t = 0;
    F(void, "glGenTextures", (GLsizei, GLuint *))(1, &t);
    F(void, "glBindTexture", (GLenum, GLuint))(GL_TEXTURE_2D, t);
    static const GLenum k[] = { GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T };
    for (int i = 0; i < 4; i++)
        F(void, "glTexParameteri", (GLenum, GLenum, GLint))(GL_TEXTURE_2D, k[i], i < 2 ? GL_NEAREST : GL_CLAMP_TO_EDGE);
    surnia_tile = tiled != 0;
    F(void, "glTexImage2D", (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))(
        GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    surnia_tile = 0;
    return t;
}

static GLuint program(void)
{
    static const char *src[2] = {
        "attribute vec2 pos;\nvarying highp vec2 uv;\n"
        "void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n",
        "varying highp vec2 uv;\nuniform sampler2D s;\nvoid main() { gl_FragColor = texture2D(s, uv); }\n",
    };
    GLuint p = F(GLuint, "glCreateProgram", (void))();
    for (int i = 0; i < 2; i++) {
        GLuint s = F(GLuint, "glCreateShader", (GLenum))(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        const char *t = i ? "precision mediump float;\n" : "";
        const char *two[2] = { t, src[i] };
        F(void, "glShaderSource", (GLuint, GLsizei, const GLchar *const *, const GLint *))(s, 2, two, NULL);
        F(void, "glCompileShader", (GLuint))(s);
        F(void, "glAttachShader", (GLuint, GLuint))(p, s);
        F(void, "glDeleteShader", (GLuint))(s);
    }
    F(void, "glBindAttribLocation", (GLuint, GLuint, const GLchar *))(p, 0, "pos");
    F(void, "glLinkProgram", (GLuint))(p);
    GLint ok = 0;
    F(void, "glGetProgramiv", (GLuint, GLenum, GLint *))(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0;
}

/* got[y * w + x]: the word pixel (x, y) is read from; pitch in words. */
static uint32_t *numbers(int w, int h, unsigned *pitch)
{
    uint32_t *got = calloc((size_t)w * (size_t)h, 4);
    GLuint tex = 0, to = 0, fb = 0;
    int ok = 0;
    if (!got)
        return NULL;
    tex = texture(w, h, got, 1);
    F(void, "glFinish", (void))();
    unsigned bytes = 0, p = 0;
    struct pipe_resource *res = gli_direct_texture(tex);
    uint32_t *mem = res ? surnia_tiles_map(res, &p, &bytes) : NULL;
    if (mem) {
        for (unsigned i = 0; i < bytes / 4; i++)
            mem[i] = i;
        *pitch = p / 4;
        to = texture(w, h, NULL, 0);
        F(void, "glGenFramebuffers", (GLsizei, GLuint *))(1, &fb);
        F(void, "glBindFramebuffer", (GLenum, GLuint))(GL_FRAMEBUFFER, fb);
        F(void, "glFramebufferTexture2D", (GLenum, GLenum, GLenum, GLuint, GLint))(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                                                    GL_TEXTURE_2D, to, 0);
        F(void, "glViewport", (GLint, GLint, GLsizei, GLsizei))(0, 0, w, h);
        F(void, "glBindTexture", (GLenum, GLuint))(GL_TEXTURE_2D, tex);
        F(void, "glDrawArrays", (GLenum, GLint, GLsizei))(GL_TRIANGLE_STRIP, 0, 4);
        F(void, "glReadPixels", (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))(0, 0, w, h, GL_RGBA,
                                                                                          GL_UNSIGNED_BYTE, got);
        ok = F(GLenum, "glGetError", (void))() == 0;
        F(void, "glDeleteFramebuffers", (GLsizei, const GLuint *))(1, &fb);
        F(void, "glDeleteTextures", (GLsizei, const GLuint *))(1, &to);
    }
    F(void, "glDeleteTextures", (GLsizei, const GLuint *))(1, &tex);
    if (!ok) {
        gli_log("tiles: no measurement at %dx%d (%s)", w, h, mem ? "GL error" : "texture not tiled or not mapped");
        free(got);
        return NULL;
    }
    return got;
}

/* Pixels that order o (blocks of n) does not explain; the first one is logged. */
static unsigned wrong(const uint32_t *got, int w, int h, unsigned pitch, unsigned n, const uint16_t *o)
{
    unsigned bad = 0;
    for (unsigned y = 0; y < (unsigned)h; y++)
        for (unsigned x = 0; x < (unsigned)w; x++) {
            unsigned want = y / n * n * pitch + x / n * n * n + o[y % n * n + x % n];
            if (got[y * (unsigned)w + x] != want && !bad++)
                gli_log("tiles: blocks of %u, %dx%d (%u a row): pixel %u,%u comes from word %u, not %u", n, w, h, pitch,
                        x, y, got[y * (unsigned)w + x], want);
        }
    return bad;
}

enum { SIZES = 4 };
static const int size[SIZES][2] = { { 64, 64 }, { 128, 64 }, { 100, 60 }, { 640, 1136 } };

/* With the present surnia_tile_pitch: the block's side, or 0. */
static unsigned learn(void)
{
    uint32_t *got[SIZES] = { 0 };
    unsigned pitch[SIZES] = { 0 }, have = 0, found = 0;
    for (int i = 0; i < SIZES && (got[i] = numbers(size[i][0], size[i][1], &pitch[i])); i++) {
        const uint32_t *g = got[i];
        int w = size[i][0], h = size[i][1];
        gli_log("tiles: pitch x%u, %dx%d (%u a row): 1,0=%u 4,0=%u 16,0=%u 32,0=%u 0,1=%u 0,4=%u 0,16=%u 0,32=%u last=%u",
                surnia_tile_pitch, w, h, pitch[i], g[1], g[4], g[16], g[32], g[w], g[4 * w], g[16 * w], g[32 * w],
                g[w * h - 1]);
        have++;
    }
    for (unsigned n = 4; have == SIZES && n <= MAX_BLOCK && !found; n *= 2) {
        for (unsigned i = 0; i < n * n; i++) {
            uint32_t v = got[0][i / n * 64 + i % n];
            surnia_tile_order[i] = v < 65535 ? (uint16_t)v : 65535;
        }
        int ok = is_order(surnia_tile_order, n);
        for (int i = 0; ok && i < SIZES; i++)
            ok = !wrong(got[i], size[i][0], size[i][1], pitch[i], n, surnia_tile_order);
        if (ok)
            found = n;
    }
    for (int i = 0; i < SIZES; i++)
        free(got[i]);
    return found;
}

unsigned gli_tiles_learn(void)
{
    static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    /* x4 is what the first measurement (2026-12-22) says: at x1 a row of tiles
     * came out a quarter as long as it is. The others in case it is not. */
    static const unsigned times[] = { 4, 1, 2, 8, 16 };
    learned = surnia_tile_block = 0;
    GLuint p = program();
    F(void, "glUseProgram", (GLuint))(p);
    F(void, "glBindBuffer", (GLenum, GLuint))(GL_ARRAY_BUFFER, 0);
    F(void, "glVertexAttribPointer", (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))(0, 2, GL_FLOAT, 0, 0, quad);
    F(void, "glEnableVertexAttribArray", (GLuint))(0);
    static const GLenum off[] = { GL_BLEND, GL_DEPTH_TEST, GL_SCISSOR_TEST, GL_CULL_FACE, GL_DITHER };
    for (int i = 0; i < 5; i++)
        F(void, "glDisable", (GLenum))(off[i]);
    for (int i = 0; p && i < 5 && !learned; i++) {
        surnia_tile_pitch = times[i];
        learned = learn();
    }
    F(void, "glUseProgram", (GLuint))(0);
    F(void, "glDeleteProgram", (GLuint))(p);
    if (learned)
        gli_log("tiles: read in blocks of %u at pitch x%u, every pixel of %d sizes explained", learned, surnia_tile_pitch,
                SIZES);
    else
        gli_log("tiles: order not found");
    return learned;
}

/* New textures in tiles from now on, or not. */
void gli_tiles_use(int on)
{
    gli_tiles_wanted = on && learned;
    surnia_tile_block = learned;
}

/* For the programs started from now on. */
void gli_tiles_save(int on)
{
    FILE *f = fopen(FILE_, "r+");
    if (!f) {
        gli_log("tiles: %s: %s", FILE_, strerror(errno));
        return;
    }
    fprintf(f, "%d %u %u", on && learned, learned, surnia_tile_pitch);
    for (unsigned i = 0; i < learned * learned; i++)
        fprintf(f, " %u", surnia_tile_order[i]);
    fputs("\n", f);
    fflush(f);
    ftruncate(fileno(f), ftell(f));
    fsync(fileno(f));                   /* the phone is switched off with the Power key */
    fclose(f);
}

void gli_tiles_load(void)
{
    FILE *f = fopen(FILE_, "r");
    if (!f)
        f = fopen(COPY_, "r");
    int on = 0;
    unsigned n = 0, i = 0, times = 0;
    if (!f)
        return;
    if (fscanf(f, "%d %u %u", &on, &n, &times) == 3 && on == 1 && times >= 1 && times <= 16 && n >= 4 && n <= MAX_BLOCK && !(n & (n - 1)))
        for (unsigned v; i < n * n && fscanf(f, "%u", &v) == 1 && v < n * n; i++)
            surnia_tile_order[i] = (uint16_t)v;
    fclose(f);
    if (i && i == n * n && is_order(surnia_tile_order, n)) {
        learned = n;
        surnia_tile_pitch = times;
        gli_tiles_use(1);
    }
    gli_log("textures in %s", gli_tiles_wanted ? "the GPU's tiles" : "plain rows");
}
