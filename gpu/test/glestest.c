/*
 * glestest: GL ES through iOS 6's own OpenGLES.framework and surnia's GL
 * engine (GPU plan step 4, milestone A: offscreen).
 *
 * Everything an app does, minus a layer: an EAGLContext (ES 2.0), made
 * current, a framebuffer with an RGBA8 renderbuffer, a clear, a shader
 * program compiled from GLSL ES, one triangle, glReadPixels and checks; then
 * 60 frames at 640x1136 for speed. Only public API: the calls go through
 * OpenGLES's dispatch into the engine (gpu/gli), Mesa and the Adreno 306.
 *
 * Log in /private/var/surnia-glestest.txt; the engine's and Mesa's messages
 * on stderr, /private/var/surnia-glestest-mesa.txt (org.surnia.glestest.plist,
 * which also sets SURNIA_GL=1: the engine serves only such processes).
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

typedef struct objc_object *id;
typedef struct objc_selector *SEL;
id objc_getClass(const char *name);
SEL sel_registerName(const char *name);
void objc_msgSend(void);
void *objc_autoreleasePoolPush(void);

#define LOGFILE "/private/var/surnia-glestest.txt"

static FILE *out;
static int failures;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
}

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1e3 + tv.tv_usec / 1e3;
}

static void on_crash(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    void *bt[48];
    int n = backtrace(bt, 48);
    fprintf(out, "CRASH: signal %d at address %p; backtrace (image, offset in it, nearest symbol):\n", sig,
            si ? si->si_addr : NULL);
    for (int i = 0; i < n; i++) {
        Dl_info di;
        if (dladdr(bt[i], &di) && di.dli_fname) {
            const char *base = strrchr(di.dli_fname, '/');
            fprintf(out, "  %2d %s+%#lx %s\n", i, base ? base + 1 : di.dli_fname,
                    (long)((char *)bt[i] - (char *)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
        } else {
            fprintf(out, "  %2d %p\n", i, bt[i]);
        }
    }
    fflush(out);
    _exit(128 + sig);
}

static void check_gl(const char *what)
{
    GLenum e = glGetError();
    if (e != GL_NO_ERROR) {
        say("FAIL: GL error %#x after %s", e, what);
        failures++;
    }
}

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        say("FAIL: %s shader: %s", type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        failures++;
    }
    return s;
}

/* A framebuffer with an RGBA8 colour renderbuffer of w x h. */
static GLuint target(GLsizei w, GLsizei h)
{
    GLuint fb, rb;
    glGenFramebuffers(1, &fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        say("FAIL: framebuffer %dx%d incomplete (%#x)", w, h, st);
        failures++;
    }
    glViewport(0, 0, w, h);
    return fb;
}

int main(void)
{
    out = fopen(LOGFILE, "w");
    if (!out)
        return 1;
    say("glestest: GL ES 2.0 through OpenGLES.framework and surnia's engine (GPU plan step 4)");
    struct sigaction sa = { 0 };
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    objc_autoreleasePoolPush();

    /* 1: the context */
    double t0 = now_ms();
    id cls = objc_getClass("EAGLContext");
    id ctx = ((id (*)(id, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
    ctx = ((id (*)(id, SEL, unsigned))objc_msgSend)(ctx, sel_registerName("initWithAPI:"), 2);
    if (!ctx) {
        say("FAIL: [[EAGLContext alloc] initWithAPI:2] is nil (see surnia-glestest-mesa.txt)");
        return 1;
    }
    signed char ok = ((signed char (*)(id, SEL, id))objc_msgSend)(cls, sel_registerName("setCurrentContext:"), ctx);
    say("1. EAGLContext %p in %.1f ms; setCurrentContext: %d", (void *)ctx, now_ms() - t0, ok);
    say("   GL_VENDOR   %s", (const char *)glGetString(GL_VENDOR));
    say("   GL_RENDERER %s", (const char *)glGetString(GL_RENDERER));
    say("   GL_VERSION  %s", (const char *)glGetString(GL_VERSION));
    say("   GLSL        %s", (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
    check_gl("glGetString");

    /* 2: a 64x64 target, a clear, a triangle */
    const int W = 64, H = 64;
    target(W, H);
    t0 = now_ms();
    GLuint prog = glCreateProgram();
    glAttachShader(prog, shader(GL_VERTEX_SHADER, "attribute vec4 pos;\n"
                                                  "void main() { gl_Position = pos; }\n"));
    glAttachShader(prog, shader(GL_FRAGMENT_SHADER, "precision mediump float;\n"
                                                    "uniform vec4 colour;\n"
                                                    "void main() { gl_FragColor = colour; }\n"));
    glBindAttribLocation(prog, 0, "pos");
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = "";
        glGetProgramInfoLog(prog, sizeof log, NULL, log);
        say("FAIL: link: %s", log);
        failures++;
    }
    glUseProgram(prog);
    glUniform4f(glGetUniformLocation(prog, "colour"), 1, 0, 0, 1);
    double shader_ms = now_ms() - t0;
    static const GLfloat tri[] = { -0.8f, -0.8f, 0.8f, -0.8f, 0.0f, 0.8f };
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
    glEnableVertexAttribArray(0);
    check_gl("setup");
    t0 = now_ms();
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    static uint32_t px[64 * 64];
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    double draw_ms = now_ms() - t0;
    check_gl("draw + glReadPixels");
    say("2. program linked %d in %.1f ms; clear + triangle + glReadPixels in %.1f ms", linked, shader_ms, draw_ms);

    /* 3: check it. glReadPixels's row 0 is the bottom; print top row first. */
    unsigned red = 0, blue = 0, other = 0;
    char row[33];
    say("3. the target, every other pixel (R red, . blue, ? other), top row first:");
    for (int y = H - 1; y >= 0; y--) {
        for (int x = 0; x < W; x++) {
            uint32_t p = px[y * W + x];         /* bytes R, G, B, A */
            char c = p == 0xff0000ffu ? 'R' : p == 0xffff0000u ? '.' : '?';
            red += c == 'R';
            blue += c == '.';
            other += c == '?';
            if (!(x & 1))
                row[x / 2] = c;
        }
        row[32] = 0;
        if (!(y & 1))
            say("   %s", row);
    }
    uint32_t corner = px[0], center = px[(H / 2) * W + W / 2];
    say("   corner %08x, center %08x; %u red, %u blue, %u other of %d", corner, center, red, blue, other, W * H);
    if (corner != 0xffff0000u || center != 0xff0000ffu || red < (unsigned)(W * H / 5) ||
        red > (unsigned)(W * H / 2) || other > (unsigned)(W * H / 50)) {
        say("FAIL: the image is not a red triangle on blue");
        failures++;
    }

    /* 4: speed, at the screen's size */
    target(640, 1136);
    t0 = now_ms();
    for (int i = 0; i < 60; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFlush();
    }
    glFinish();
    double ms = now_ms() - t0;
    check_gl("speed test");
    say("4. 60 frames of 640x1136 (clear + triangle) in %.1f ms: %.1f ms a frame, %.0f fps", ms, ms / 60,
        60000 / ms);

    ((signed char (*)(id, SEL, id))objc_msgSend)(cls, sel_registerName("setCurrentContext:"), NULL);
    ((void (*)(id, SEL))objc_msgSend)(ctx, sel_registerName("release"));
    say("glestest: %s (%d failures)", failures ? "FAILED" : "ALL OK", failures);
    fclose(out);
    return failures != 0;
}
