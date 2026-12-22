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
#include "util/glheader.h"
#include "main/context.h"
#include "main/fbobject.h"
#include "main/hash.h"
#include "main/mtypes.h"
#include "main/texobj.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"

#include "gli_priv.h"

struct walk {
    struct gl_context *ctx;
    struct gl_renderbuffer *rb;
    int flip;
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
    if (w->flip >= 0 && fb->FlipY != (w->flip != 0)) {
        FLUSH_VERTICES(w->ctx, _NEW_BUFFERS, 0);
        fb->FlipY = w->flip != 0;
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

void gli_direct_flip(unsigned rb, int flip)
{
    struct walk w;
    walk(&w, rb, flip);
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
    struct walk w;
    if (walk(&w, rb, -1) && w.depth && w.depth->texture) {
        FLUSH_VERTICES(w.ctx, 0, 0);
        gli_direct_forget(w.depth->texture);
    }
}
