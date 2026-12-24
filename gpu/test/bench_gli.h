/* The GL calls of bench.h, made through the engine's own table (glbench.c: there is no
 * OpenGLES.framework in the test without iOS). Written by a script from gl2.h. */
static struct gl bn_gl;
static void bnx_glAttachShader(GLuint program, GLuint shader)
{
    ((void (*)(GLIContext, GLuint, GLuint))bn_gl.d[gli_slot_of("glAttachShader")])(bn_gl.c, program, shader);
}
#define glAttachShader bnx_glAttachShader
static void bnx_glBindAttribLocation(GLuint program, GLuint index, const GLchar *name)
{
    ((void (*)(GLIContext, GLuint, GLuint, const GLchar *))bn_gl.d[gli_slot_of("glBindAttribLocation")])(bn_gl.c, program, index, name);
}
#define glBindAttribLocation bnx_glBindAttribLocation
static void bnx_glBindBuffer(GLenum target, GLuint buffer)
{
    ((void (*)(GLIContext, GLenum, GLuint))bn_gl.d[gli_slot_of("glBindBuffer")])(bn_gl.c, target, buffer);
}
#define glBindBuffer bnx_glBindBuffer
static void bnx_glBindFramebuffer(GLenum target, GLuint framebuffer)
{
    ((void (*)(GLIContext, GLenum, GLuint))bn_gl.d[gli_slot_of("glBindFramebuffer")])(bn_gl.c, target, framebuffer);
}
#define glBindFramebuffer bnx_glBindFramebuffer
static void bnx_glBindTexture(GLenum target, GLuint texture)
{
    ((void (*)(GLIContext, GLenum, GLuint))bn_gl.d[gli_slot_of("glBindTexture")])(bn_gl.c, target, texture);
}
#define glBindTexture bnx_glBindTexture
static void bnx_glBlendFunc(GLenum sfactor, GLenum dfactor)
{
    ((void (*)(GLIContext, GLenum, GLenum))bn_gl.d[gli_slot_of("glBlendFunc")])(bn_gl.c, sfactor, dfactor);
}
#define glBlendFunc bnx_glBlendFunc
static void bnx_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    ((void (*)(GLIContext, GLenum, GLsizeiptr, const void *, GLenum))bn_gl.d[gli_slot_of("glBufferData")])(bn_gl.c, target, size, data, usage);
}
#define glBufferData bnx_glBufferData
static GLenum bnx_glCheckFramebufferStatus(GLenum target)
{
    return ((GLenum (*)(GLIContext, GLenum))bn_gl.d[gli_slot_of("glCheckFramebufferStatus")])(bn_gl.c, target);
}
#define glCheckFramebufferStatus bnx_glCheckFramebufferStatus
static void bnx_glClear(GLbitfield mask)
{
    ((void (*)(GLIContext, GLbitfield))bn_gl.d[gli_slot_of("glClear")])(bn_gl.c, mask);
}
#define glClear bnx_glClear
static void bnx_glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
{
    ((void (*)(GLIContext, GLfloat, GLfloat, GLfloat, GLfloat))bn_gl.d[gli_slot_of("glClearColor")])(bn_gl.c, red, green, blue, alpha);
}
#define glClearColor bnx_glClearColor
static void bnx_glCompileShader(GLuint shader)
{
    ((void (*)(GLIContext, GLuint))bn_gl.d[gli_slot_of("glCompileShader")])(bn_gl.c, shader);
}
#define glCompileShader bnx_glCompileShader
static GLuint bnx_glCreateProgram(void)
{
    return ((GLuint (*)(GLIContext))bn_gl.d[gli_slot_of("glCreateProgram")])(bn_gl.c);
}
#define glCreateProgram bnx_glCreateProgram
static GLuint bnx_glCreateShader(GLenum type)
{
    return ((GLuint (*)(GLIContext, GLenum))bn_gl.d[gli_slot_of("glCreateShader")])(bn_gl.c, type);
}
#define glCreateShader bnx_glCreateShader
static void bnx_glDeleteBuffers(GLsizei n, const GLuint *buffers)
{
    ((void (*)(GLIContext, GLsizei, const GLuint *))bn_gl.d[gli_slot_of("glDeleteBuffers")])(bn_gl.c, n, buffers);
}
#define glDeleteBuffers bnx_glDeleteBuffers
static void bnx_glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers)
{
    ((void (*)(GLIContext, GLsizei, const GLuint *))bn_gl.d[gli_slot_of("glDeleteFramebuffers")])(bn_gl.c, n, framebuffers);
}
#define glDeleteFramebuffers bnx_glDeleteFramebuffers
static void bnx_glDeleteProgram(GLuint program)
{
    ((void (*)(GLIContext, GLuint))bn_gl.d[gli_slot_of("glDeleteProgram")])(bn_gl.c, program);
}
#define glDeleteProgram bnx_glDeleteProgram
static void bnx_glDeleteTextures(GLsizei n, const GLuint *textures)
{
    ((void (*)(GLIContext, GLsizei, const GLuint *))bn_gl.d[gli_slot_of("glDeleteTextures")])(bn_gl.c, n, textures);
}
#define glDeleteTextures bnx_glDeleteTextures
static void bnx_glDisable(GLenum cap)
{
    ((void (*)(GLIContext, GLenum))bn_gl.d[gli_slot_of("glDisable")])(bn_gl.c, cap);
}
#define glDisable bnx_glDisable
static void bnx_glDisableVertexAttribArray(GLuint index)
{
    ((void (*)(GLIContext, GLuint))bn_gl.d[gli_slot_of("glDisableVertexAttribArray")])(bn_gl.c, index);
}
#define glDisableVertexAttribArray bnx_glDisableVertexAttribArray
static void bnx_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    ((void (*)(GLIContext, GLenum, GLint, GLsizei))bn_gl.d[gli_slot_of("glDrawArrays")])(bn_gl.c, mode, first, count);
}
#define glDrawArrays bnx_glDrawArrays
static void bnx_glEnable(GLenum cap)
{
    ((void (*)(GLIContext, GLenum))bn_gl.d[gli_slot_of("glEnable")])(bn_gl.c, cap);
}
#define glEnable bnx_glEnable
static void bnx_glEnableVertexAttribArray(GLuint index)
{
    ((void (*)(GLIContext, GLuint))bn_gl.d[gli_slot_of("glEnableVertexAttribArray")])(bn_gl.c, index);
}
#define glEnableVertexAttribArray bnx_glEnableVertexAttribArray
static void bnx_glFlush(void)
{
    ((void (*)(GLIContext))bn_gl.d[gli_slot_of("glFlush")])(bn_gl.c);
}
#define glFlush bnx_glFlush
static void bnx_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
{
    ((void (*)(GLIContext, GLenum, GLenum, GLenum, GLuint, GLint))bn_gl.d[gli_slot_of("glFramebufferTexture2D")])(bn_gl.c, target, attachment, textarget, texture, level);
}
#define glFramebufferTexture2D bnx_glFramebufferTexture2D
static void bnx_glGenBuffers(GLsizei n, GLuint *buffers)
{
    ((void (*)(GLIContext, GLsizei, GLuint *))bn_gl.d[gli_slot_of("glGenBuffers")])(bn_gl.c, n, buffers);
}
#define glGenBuffers bnx_glGenBuffers
static void bnx_glGenFramebuffers(GLsizei n, GLuint *framebuffers)
{
    ((void (*)(GLIContext, GLsizei, GLuint *))bn_gl.d[gli_slot_of("glGenFramebuffers")])(bn_gl.c, n, framebuffers);
}
#define glGenFramebuffers bnx_glGenFramebuffers
static void bnx_glGenTextures(GLsizei n, GLuint *textures)
{
    ((void (*)(GLIContext, GLsizei, GLuint *))bn_gl.d[gli_slot_of("glGenTextures")])(bn_gl.c, n, textures);
}
#define glGenTextures bnx_glGenTextures
static GLenum bnx_glGetError(void)
{
    return ((GLenum (*)(GLIContext))bn_gl.d[gli_slot_of("glGetError")])(bn_gl.c);
}
#define glGetError bnx_glGetError
static void bnx_glGetProgramiv(GLuint program, GLenum pname, GLint *params)
{
    ((void (*)(GLIContext, GLuint, GLenum, GLint *))bn_gl.d[gli_slot_of("glGetProgramiv")])(bn_gl.c, program, pname, params);
}
#define glGetProgramiv bnx_glGetProgramiv
static void bnx_glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog)
{
    ((void (*)(GLIContext, GLuint, GLsizei, GLsizei *, GLchar *))bn_gl.d[gli_slot_of("glGetShaderInfoLog")])(bn_gl.c, shader, bufSize, length, infoLog);
}
#define glGetShaderInfoLog bnx_glGetShaderInfoLog
static void bnx_glGetShaderiv(GLuint shader, GLenum pname, GLint *params)
{
    ((void (*)(GLIContext, GLuint, GLenum, GLint *))bn_gl.d[gli_slot_of("glGetShaderiv")])(bn_gl.c, shader, pname, params);
}
#define glGetShaderiv bnx_glGetShaderiv
static const GLubyte * bnx_glGetString(GLenum name)
{
    return ((const GLubyte * (*)(GLIContext, GLenum))bn_gl.d[gli_slot_of("glGetString")])(bn_gl.c, name);
}
#define glGetString bnx_glGetString
static GLint bnx_glGetUniformLocation(GLuint program, const GLchar *name)
{
    return ((GLint (*)(GLIContext, GLuint, const GLchar *))bn_gl.d[gli_slot_of("glGetUniformLocation")])(bn_gl.c, program, name);
}
#define glGetUniformLocation bnx_glGetUniformLocation
static void bnx_glLinkProgram(GLuint program)
{
    ((void (*)(GLIContext, GLuint))bn_gl.d[gli_slot_of("glLinkProgram")])(bn_gl.c, program);
}
#define glLinkProgram bnx_glLinkProgram
static void bnx_glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels)
{
    ((void (*)(GLIContext, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))bn_gl.d[gli_slot_of("glReadPixels")])(bn_gl.c, x, y, width, height, format, type, pixels);
}
#define glReadPixels bnx_glReadPixels
static void bnx_glShaderSource(GLuint shader, GLsizei count, const GLchar *const*string, const GLint *length)
{
    ((void (*)(GLIContext, GLuint, GLsizei, const GLchar *const*, const GLint *))bn_gl.d[gli_slot_of("glShaderSource")])(bn_gl.c, shader, count, string, length);
}
#define glShaderSource bnx_glShaderSource
static void bnx_glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels)
{
    ((void (*)(GLIContext, GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))bn_gl.d[gli_slot_of("glTexImage2D")])(bn_gl.c, target, level, internalformat, width, height, border, format, type, pixels);
}
#define glTexImage2D bnx_glTexImage2D
static void bnx_glTexParameteri(GLenum target, GLenum pname, GLint param)
{
    ((void (*)(GLIContext, GLenum, GLenum, GLint))bn_gl.d[gli_slot_of("glTexParameteri")])(bn_gl.c, target, pname, param);
}
#define glTexParameteri bnx_glTexParameteri
static void bnx_glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels)
{
    ((void (*)(GLIContext, GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))bn_gl.d[gli_slot_of("glTexSubImage2D")])(bn_gl.c, target, level, xoffset, yoffset, width, height, format, type, pixels);
}
#define glTexSubImage2D bnx_glTexSubImage2D
static void bnx_glUniform1f(GLint location, GLfloat v0)
{
    ((void (*)(GLIContext, GLint, GLfloat))bn_gl.d[gli_slot_of("glUniform1f")])(bn_gl.c, location, v0);
}
#define glUniform1f bnx_glUniform1f
static void bnx_glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3)
{
    ((void (*)(GLIContext, GLint, GLfloat, GLfloat, GLfloat, GLfloat))bn_gl.d[gli_slot_of("glUniform4f")])(bn_gl.c, location, v0, v1, v2, v3);
}
#define glUniform4f bnx_glUniform4f
static void bnx_glUseProgram(GLuint program)
{
    ((void (*)(GLIContext, GLuint))bn_gl.d[gli_slot_of("glUseProgram")])(bn_gl.c, program);
}
#define glUseProgram bnx_glUseProgram
static void bnx_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer)
{
    ((void (*)(GLIContext, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))bn_gl.d[gli_slot_of("glVertexAttribPointer")])(bn_gl.c, index, size, type, normalized, stride, pointer);
}
#define glVertexAttribPointer bnx_glVertexAttribPointer
static void bnx_glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
    ((void (*)(GLIContext, GLint, GLint, GLsizei, GLsizei))bn_gl.d[gli_slot_of("glViewport")])(bn_gl.c, x, y, width, height);
}
#define glViewport bnx_glViewport
