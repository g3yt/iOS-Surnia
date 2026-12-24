/*
 * A layer's renderbuffer drawn straight into the IOSurface CoreAnimation will
 * show, as Apple's engine does, instead of into storage of our own and copied
 * over at the present (a second full-screen pass: ~3.7 ms a frame, 2026-12-22).
 *
 * GL's first row is the bottom one and CoreAnimation's the top one, so every
 * framebuffer the renderbuffer is attached to is marked FlipY, what
 * GL_MESA_framebuffer_flip_y does: Mesa then turns viewport, scissor, winding,
 * gl_FragCoord, glReadPixels and copies over by itself.
 *
 * Mesa's own headers, so nothing of ours but gli_priv.h goes in here.
 */
#include <string.h>

#include "util/glheader.h"
#include "main/bufferobj.h"
#include "main/context.h"
#include "main/fbobject.h"
#include "main/hash.h"
#include "main/mtypes.h"
#include "main/texobj.h"
#include "state_tracker/st_atom.h"
#include "state_tracker/st_context.h"
#include "state_tracker/st_util.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"

#include "gli_priv.h"

struct walk {
    struct gl_context *ctx;
    struct gl_renderbuffer *rb;
    int flip;
    int turn;                   /* with flip: the storage lies turned */
    unsigned w, h;              /* with flip: the size the program believes in, 0: the real one */
    struct gl_renderbuffer *depth;
};

static void each_fb(void *data, void *user)
{
    struct gl_framebuffer *fb = data;
    struct walk *w = user;
    if (!fb || !_mesa_is_user_fbo(fb))
        return;
    const struct gl_renderbuffer_attachment *a = &fb->Attachment[BUFFER_COLOR0];
    if (a->Type != GL_RENDERBUFFER || a->Renderbuffer != w->rb)
        return;
    const struct gl_renderbuffer_attachment *z = &fb->Attachment[BUFFER_DEPTH];
    if (z->Type == GL_RENDERBUFFER && z->Renderbuffer)
        w->depth = z->Renderbuffer;
    if (w->flip >= 0 && (fb->FlipY != (w->flip != 0) || fb->SurniaW != w->w || fb->SurniaH != w->h ||
                         fb->SurniaTurn != (w->turn != 0))) {
        FLUSH_VERTICES(w->ctx, _NEW_BUFFERS, 0);
        fb->FlipY = w->flip != 0;
        fb->SurniaW = w->w;
        fb->SurniaH = w->h;
        fb->SurniaTurn = w->turn != 0;
        surnia_turned |= fb->SurniaTurn;
        fb->_Status = 0;
    }
}

/* The context is current. */
static int walk(struct walk *w, unsigned name, int flip)
{
    w->ctx = _mesa_get_current_context();
    w->flip = flip;
    w->depth = NULL;
    w->rb = w->ctx ? _mesa_lookup_renderbuffer(w->ctx, name) : NULL;
    if (!w->rb)
        return 0;
    _mesa_HashWalk(&w->ctx->Shared->FrameBuffers, each_fb, w);
    return 1;
}

/* w x h: what the program is to believe the size is, when the storage is
 * smaller (its viewport and scissor are scaled); 0: the storage's. */
void gli_direct_flip(unsigned rb, int flip, unsigned w, unsigned h, int turn)
{
    struct walk k = { .w = w, .h = h, .turn = turn };
    if (walk(&k, rb, flip)) {
        k.rb->SurniaW = w;
        k.rb->SurniaH = h;
    }
}

/* The depth buffer beside rb: its name (0: none), and what the program is to
 * believe its size is. A framebuffer is as large as its smallest part. */
unsigned gli_direct_depth(unsigned rb, unsigned w, unsigned h)
{
    struct walk k = { 0 };
    if (!walk(&k, rb, -1) || !k.depth)
        return 0;
    if (w) {
        k.depth->SurniaW = w;
        k.depth->SurniaH = h;
    }
    return k.depth->Name;
}

/* The texture bound to GL_TEXTURE_2D is a small picture shown larger: always
 * filtered (CoreAnimation asks for the nearest pixel at what it takes for 1:1). */
void gli_direct_smooth(int on, int turn)
{
    struct gl_context *ctx = _mesa_get_current_context();
    struct gl_texture_object *t = ctx ? _mesa_get_current_tex_object(ctx, GL_TEXTURE_2D) : NULL;
    if (t && (t->SurniaSmooth != (on != 0) || t->SurniaTurn != (turn != 0))) {
        FLUSH_VERTICES(ctx, _NEW_TEXTURE_OBJECT, 0);
        t->SurniaSmooth = on != 0;
        t->SurniaTurn = turn != 0;
        surnia_turned |= t->SurniaTurn;
        ctx->NewDriverState |= ST_NEW_SAMPLERS | ST_NEW_FS_STATE;
    }
}

/* Vertex attribute loc of vertex i, up to four numbers (the rest: 0 0 0 1). */
static int attribute(struct gl_context *ctx, int loc, unsigned i, float v[4])
{
    v[0] = v[1] = v[2] = 0;
    v[3] = 1;
    if (loc < 0 || loc > 15)
        return 0;
    const struct gl_vertex_array_object *vao = ctx->Array.VAO;
    unsigned at = VERT_ATTRIB_GENERIC(loc);
    if (!(vao->Enabled & (1u << at))) {
        memcpy(v, ctx->Current.Attrib[at], 4 * sizeof *v);
        return 1;
    }
    const struct gl_array_attributes *a = &vao->VertexAttrib[at];
    const struct gl_vertex_buffer_binding *b = &vao->BufferBinding[a->BufferBindingIndex];
    unsigned n = a->Format.User.Size, type = a->Format.User.Type;
    if (n > 4 || (type != GL_FLOAT && type != GL_UNSIGNED_BYTE))
        return 0;
    const uint8_t *p;
    if (b->BufferObj) {
        GLintptr off = b->Offset + a->RelativeOffset + (GLintptr)b->Stride * i;
        if (off < 0 || off + 16 > b->BufferObj->Size + 12 || _mesa_check_disallowed_mapping(b->BufferObj))
            return 0;
        size_t len = n * (type == GL_FLOAT ? 4 : 1);
        if (off + (GLintptr)len > b->BufferObj->Size)
            return 0;
        p = _mesa_bufferobj_map_range(ctx, off, len, GL_MAP_READ_BIT | GL_MAP_UNSYNCHRONIZED_BIT, b->BufferObj,
                                      MAP_INTERNAL);
        if (!p)
            return 0;
    } else {
        p = (const uint8_t *)a->Ptr + (size_t)b->Stride * i;
    }
    for (unsigned k = 0; k < n; k++)
        v[k] = type == GL_FLOAT ? ((const float *)(const void *)p)[k] : a->Format.User.Normalized ? p[k] / 255.0f : p[k];
    if (b->BufferObj)
        _mesa_bufferobj_unmap(ctx, b->BufferObj, MAP_INTERNAL);
    return 1;
}

/* Index i of a glDrawElements. */
static int element(struct gl_context *ctx, unsigned type, const void *idx, unsigned i, unsigned *v)
{
    unsigned size = type == GL_UNSIGNED_SHORT ? 2 : type == GL_UNSIGNED_BYTE ? 1 : 0;
    struct gl_buffer_object *o = ctx->Array.VAO->IndexBufferObj;
    const uint8_t *p = (const uint8_t *)idx + i * size;
    if (!size)
        return 0;
    if (o) {
        if ((GLintptr)p + (GLintptr)size > o->Size || _mesa_check_disallowed_mapping(o))
            return 0;
        p = _mesa_bufferobj_map_range(ctx, (GLintptr)p, size, GL_MAP_READ_BIT | GL_MAP_UNSYNCHRONIZED_BIT, o, MAP_INTERNAL);
        if (!p)
            return 0;
    }
    *v = size == 2 ? *(const uint16_t *)(const void *)p : *p;
    if (o)
        _mesa_bufferobj_unmap(ctx, o, MAP_INTERNAL);
    return 1;
}

static int is(float a, float b) { return a > b - 0.002f && a < b + 0.002f; }

/* Does this draw put the whole of its picture on the whole screen, a quarter turn
 * round, and nothing else? QuartzCore's shader (10B329): gl_Position =
 * vertex_matrix * vertex_position, texcoord = vertex_texcoord0 * texmat0.xy +
 * texmat0.zw. 0 it does, 1 and upside down, or why not (< 0). */
int gli_direct_whole(int pos, int tc, int colour, const float m[16], const float tm[4], unsigned first, unsigned count,
                     unsigned type, const void *idx)
{
    struct gl_context *ctx = _mesa_get_current_context();
    unsigned corners = 0, way[2] = { 0, 0 };
    if (!ctx || count < 4 || count > 6)
        return -1;
    for (unsigned i = 0; i < count; i++) {
        unsigned n = first + i;
        float p[4], t[4], c[4], q[4];
        if (type && !element(ctx, type, idx, i, &n))
            return -2;
        if (!attribute(ctx, pos, n, p) || !attribute(ctx, tc, n, t))
            return -3;
        if (colour >= 0 && (!attribute(ctx, colour, n, c) || c[0] < 0.99f || c[1] < 0.99f || c[2] < 0.99f || c[3] < 0.99f))
            return -4;
        for (int r = 0; r < 4; r++)
            q[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r] * p[3];
        if (q[3] <= 0)
            return -5;
        float x = (q[0] / q[3] + 1) / 2, y = (q[1] / q[3] + 1) / 2;
        float s = t[0] * tm[0] + tm[2], u = t[1] * tm[1] + tm[3];
        if (!(is(x, 0) || is(x, 1)) || !(is(y, 0) || is(y, 1)))
            return -6;
        corners |= 1u << ((x > 0.5f) + 2 * (y > 0.5f));
        way[0] += is(s, y) && is(u, 1 - x);
        way[1] += is(s, 1 - y) && is(u, x);
    }
    return corners != 15 ? -7 : way[0] == count ? 0 : way[1] == count ? 1 : -8;
}

/* Texture name's memory. */
struct pipe_resource *gli_direct_texture(unsigned name)
{
    struct gl_context *ctx = _mesa_get_current_context();
    struct gl_texture_object *t = ctx ? _mesa_lookup_texture(ctx, name) : NULL;
    return t ? t->pt : NULL;
}

/* Is res what renderbuffer rb draws into? */
int gli_direct_is(unsigned rb, struct pipe_resource *res)
{
    struct gl_context *ctx = _mesa_get_current_context();
    struct gl_renderbuffer *r = ctx ? _mesa_lookup_renderbuffer(ctx, rb) : NULL;
    return r && r->texture == res;
}

/* What res holds is not wanted any more: not loaded back before the next frame. */
void gli_direct_forget(struct pipe_resource *res)
{
    struct gl_context *ctx = _mesa_get_current_context();
    if (ctx && res && ctx->pipe->invalidate_resource)
        ctx->pipe->invalidate_resource(ctx->pipe, res);
}

/* The depth buffer beside rb need not be written out to memory. */
void gli_direct_drop_depth(unsigned rb)
{
    struct walk w = { 0 };
    if (walk(&w, rb, -1) && w.depth && w.depth->texture) {
        FLUSH_VERTICES(w.ctx, 0, 0);
        gli_direct_forget(w.depth->texture);
    }
}
