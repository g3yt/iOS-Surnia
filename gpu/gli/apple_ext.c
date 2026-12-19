/*
 * The 16 entry points iOS 6's OpenGLES has that Mesa does not: Apple's own
 * extensions. Each is built from what Mesa does have, or is a harmless
 * no-op where the extension only helps tools (markers).
 *
 *  - APPLE_fence: a fence completes at glFinish; glFinishFenceAPPLE and
 *    glTestFenceAPPLE are a glFinish and "done".
 *  - APPLE_framebuffer_multisample: no multisampling yet; the multisample
 *    renderbuffer is a single-sample one, the resolve a no-op.
 *  - EXT_debug_marker: no-ops.
 *  - APPLE_copy_texture_levels, framebuffer parameters: no-ops for now.
 */
#include <string.h>

#include "gli_priv.h"

#define PROC(name) gli_proc(_mesa_glapi_get_proc_offset(name))

static void finish(GLIContext c)
{
    gli_enter(c);
    ((void (GLAPIENTRYP)(void))PROC("glFinish"))();
}

static void gen_fences(GLIContext c, GLsizei n, GLuint *fences)
{
    (void)c;
    static GLuint next = 1;
    for (GLsizei i = 0; i < n; i++)
        fences[i] = next++;
}

static void delete_fences(GLIContext c, GLsizei n, const GLuint *fences)
{
    (void)c; (void)n; (void)fences;
}

static void set_fence(GLIContext c, GLuint fence)
{
    (void)c; (void)fence;
}

static GLboolean is_fence(GLIContext c, GLuint fence)
{
    (void)c;
    return fence != 0;
}

static GLboolean test_fence(GLIContext c, GLuint fence)
{
    (void)fence;
    finish(c);
    return GL_TRUE;
}

static void finish_fence(GLIContext c, GLuint fence)
{
    (void)fence;
    finish(c);
}

static GLboolean test_object(GLIContext c, GLenum object, GLuint name)
{
    (void)object; (void)name;
    finish(c);
    return GL_TRUE;
}

static void finish_object(GLIContext c, GLenum object, GLint name)
{
    (void)object; (void)name;
    finish(c);
}

static void rb_storage_ms(GLIContext c, GLenum target, GLsizei samples, GLenum fmt, GLsizei w, GLsizei h)
{
    (void)samples;
    gli_enter(c);
    ((void (GLAPIENTRYP)(GLenum, GLenum, GLsizei, GLsizei))PROC("glRenderbufferStorage"))(target, fmt, w, h);
}

static void nop_marker(GLIContext c, GLsizei len, const GLchar *marker)
{
    (void)c; (void)len; (void)marker;
}

static void nop_pop(GLIContext c)
{
    (void)c;
}

static void nop_fb_param(GLIContext c, GLenum target, GLenum pname, GLint param)
{
    (void)c; (void)target; (void)pname; (void)param;
}

static void get_fb_param(GLIContext c, GLenum target, GLenum pname, GLint *params)
{
    (void)c; (void)target; (void)pname;
    if (params)
        *params = 0;
}

static void nop_resolve(GLIContext c)
{
    (void)c;
}

static void nop_copy_levels(GLIContext c, GLuint dst, GLuint src, GLint first, GLsizei count)
{
    (void)c; (void)dst; (void)src; (void)first; (void)count;
}

static const struct { const char *name; void *fn; } table[] = {
    { "glGenFencesAPPLE", (void *)gen_fences },
    { "glDeleteFencesAPPLE", (void *)delete_fences },
    { "glSetFenceAPPLE", (void *)set_fence },
    { "glIsFenceAPPLE", (void *)is_fence },
    { "glTestFenceAPPLE", (void *)test_fence },
    { "glFinishFenceAPPLE", (void *)finish_fence },
    { "glTestObjectAPPLE", (void *)test_object },
    { "glFinishObjectAPPLE", (void *)finish_object },
    { "glRenderbufferStorageMultisampleAPPLE", (void *)rb_storage_ms },
    { "glInsertEventMarkerEXT", (void *)nop_marker },
    { "glPushGroupMarkerEXT", (void *)nop_marker },
    { "glPopGroupMarkerEXT", (void *)nop_pop },
    { "glFramebufferParameteriAPPLE", (void *)nop_fb_param },
    { "glGetFramebufferParameteriAPPLE", (void *)get_fb_param },
    { "glResolveMultisampleFramebufferAPPLE", (void *)nop_resolve },
    { "glCopyTextureLevelsAPPLE", (void *)nop_copy_levels },
};

void gli_apple_fill(void **d)
{
    for (unsigned i = 0; i < sizeof table / sizeof table[0]; i++) {
        int s = gli_slot_of(table[i].name);
        if (s >= 0)
            d[s] = table[i].fn;
    }
}
