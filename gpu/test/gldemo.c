/*
 * GL Demo: an app on the Home Screen that draws with GL ES 2.0 into a
 * CAEAGLLayer (GPU plan step 4, milestone B: drawables).
 *
 * The usual iOS GL app, in C on the Objective-C runtime: a UIWindow, a
 * UIView whose layer is a CAEAGLLayer, an EAGLContext, a framebuffer whose
 * colour renderbuffer gets its storage from the layer
 * (renderbufferStorage:fromDrawable:), and a CADisplayLink that draws a
 * spinning colour triangle and calls presentRenderbuffer: every frame.
 * Tapping the screen changes the background colour.
 *
 * Log in /private/var/surnia-gldemo.txt (sd_update makes it writable for
 * mobile); the engine's messages go to the app's stderr (syslog). The engine
 * serves it because /private/var/surnia-gl-allow names "GLDemo".
 */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

typedef struct objc_object *id;
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef id (*IMP)(id, SEL, ...);
typedef struct { float x, y, w, h; } CGRect;
typedef signed char BOOL;

Class objc_getClass(const char *name);
Class objc_allocateClassPair(Class super, const char *name, size_t extra);
void objc_registerClassPair(Class cls);
Class object_getClass(id obj);
BOOL class_addMethod(Class cls, SEL name, IMP imp, const char *types);
SEL sel_registerName(const char *name);
void objc_msgSend(void);
void objc_msgSend_stret(void);
int UIApplicationMain(int argc, char *argv[], id principal, id delegate);
const void *CFStringCreateWithCString(const void *alloc, const char *s, uint32_t enc);
extern id NSDefaultRunLoopMode;

#define S(name) sel_registerName(name)
#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define CLS(name) ((id)objc_getClass(name))

#define LOGFILE "/private/var/surnia-gldemo.txt"

static FILE *out;
static id ctx, layer;
static GLuint fb, rb, prog;
static GLint width, height, u_angle;
static unsigned frames, frames_last;
static double t_start, t_last;
static float bg = 0.15f;

static void say(const char *fmt, ...)
{
    if (!out)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
    fsync(fileno(out));     /* on the card now: the phone may be switched off soon after */
}

static double now(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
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
        say("shader failed: %s", log);
    }
    return s;
}

static void frame(id self, SEL _cmd, id link)
{
    (void)self; (void)_cmd; (void)link;
    double t = now();
    MSG(BOOL, id)(CLS("EAGLContext"), S("setCurrentContext:"), ctx);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glViewport(0, 0, width, height);
    glClearColor(bg, bg, 0.3f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);
    glUniform1f(u_angle, (float)(t - t_start));
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    BOOL ok = MSG(BOOL, unsigned)(ctx, S("presentRenderbuffer:"), GL_RENDERBUFFER);
    frames++;
    if (frames == 1)
        say("first frame presented: %d", ok);
    if (t - t_last >= 5) {
        say("%u frames, %.1f fps over the last %.0f s, GL error %#x", frames, (frames - frames_last) / (t - t_last),
            t - t_last, glGetError());
        t_last = t;
        frames_last = frames;
    }
}

static void tapped(id self, SEL _cmd, id touches, id event)
{
    (void)self; (void)_cmd; (void)touches; (void)event;
    bg = bg > 0.5f ? 0.15f : 0.6f;
    say("tap: background %.2f", bg);
}

static Class layer_class(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return objc_getClass("CAEAGLLayer");
}

static BOOL did_finish(id self, SEL _cmd, id app, id opts)
{
    (void)_cmd; (void)app; (void)opts;
    out = fopen(LOGFILE, "w");
    say("GL Demo: GL ES 2.0 into a CAEAGLLayer (GPU plan step 4, milestone B)");
    CGRect b;
    id screen = MSG(id)(CLS("UIScreen"), S("mainScreen"));
    ((void (*)(CGRect *, id, SEL))objc_msgSend_stret)(&b, screen, S("bounds"));
    float scale = ((float (*)(id, SEL))objc_msgSend)(screen, S("scale"));
    say("screen %.0fx%.0f points, scale %.1f", b.w, b.h, scale);

    id win = MSG(id)(CLS("UIWindow"), S("alloc"));
    win = MSG(id, CGRect)(win, S("initWithFrame:"), b);
    id view = MSG(id)(CLS("GLDemoView"), S("alloc"));
    view = MSG(id, CGRect)(view, S("initWithFrame:"), b);
    MSG(void, float)(view, S("setContentScaleFactor:"), scale);
    /* Magenta behind the GL frames: on screen it means CoreAnimation draws
     * the app's window but not the frames GL hands the layer. */
    MSG(void, id)(view, S("setBackgroundColor:"), MSG(id)(CLS("UIColor"), S("magentaColor")));
    layer = MSG(id)(view, S("layer"));
    MSG(void, BOOL)(layer, S("setOpaque:"), 1);
    MSG(void, id)(win, S("addSubview:"), view);
    MSG(void)(win, S("makeKeyAndVisible"));

    double t0 = now();
    ctx = MSG(id)(CLS("EAGLContext"), S("alloc"));
    ctx = MSG(id, unsigned)(ctx, S("initWithAPI:"), 2);
    say("EAGLContext %p in %.0f ms", (void *)ctx, (now() - t0) * 1e3);
    if (!ctx)
        return 1;
    MSG(BOOL, id)(CLS("EAGLContext"), S("setCurrentContext:"), ctx);
    say("GL_RENDERER %s, GL_VERSION %s", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));

    glGenFramebuffers(1, &fb);
    glGenRenderbuffers(1, &rb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    BOOL ok = MSG(BOOL, unsigned, id)(ctx, S("renderbufferStorage:fromDrawable:"), GL_RENDERBUFFER, layer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &width);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &height);
    say("renderbufferStorage:fromDrawable: %d, %dx%d, framebuffer status %#x", ok, width, height,
        glCheckFramebufferStatus(GL_FRAMEBUFFER));

    t0 = now();
    prog = glCreateProgram();
    glAttachShader(prog, shader(GL_VERTEX_SHADER,
                                "attribute vec2 pos;\n"
                                "attribute vec3 col;\n"
                                "uniform float angle;\n"
                                "varying vec3 v_col;\n"
                                "void main() {\n"
                                "  float c = cos(angle), s = sin(angle);\n"
                                "  gl_Position = vec4(c * pos.x - s * pos.y, (s * pos.x + c * pos.y) * 0.5625, 0.0, 1.0);\n"
                                "  v_col = col;\n"
                                "}\n"));
    glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
                                "precision mediump float;\n"
                                "varying vec3 v_col;\n"
                                "void main() { gl_FragColor = vec4(v_col, 1.0); }\n"));
    glBindAttribLocation(prog, 0, "pos");
    glBindAttribLocation(prog, 1, "col");
    glLinkProgram(prog);
    u_angle = glGetUniformLocation(prog, "angle");
    static const GLfloat pos[] = { 0.0f, 0.9f, -0.78f, -0.45f, 0.78f, -0.45f };
    static const GLfloat col[] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, col);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    say("program ready in %.0f ms, GL error %#x", (now() - t0) * 1e3, glGetError());

    t_start = t_last = now();
    id link = MSG(id, id, SEL)(CLS("CADisplayLink"), S("displayLinkWithTarget:selector:"), self, S("frame:"));
    id loop = MSG(id)(CLS("NSRunLoop"), S("mainRunLoop"));
    MSG(void, id, id)(link, S("addToRunLoop:forMode:"), loop, NSDefaultRunLoopMode);
    return 1;
}

int main(int argc, char *argv[])
{
    Class view = objc_allocateClassPair(objc_getClass("UIView"), "GLDemoView", 0);
    class_addMethod(object_getClass((id)view), S("layerClass"), (IMP)layer_class, "#@:");
    class_addMethod(view, S("touchesBegan:withEvent:"), (IMP)tapped, "v@:@@");
    objc_registerClassPair(view);
    Class del = objc_allocateClassPair(objc_getClass("NSObject"), "GLDemoDelegate", 0);
    class_addMethod(del, S("application:didFinishLaunchingWithOptions:"), (IMP)did_finish, "c@:@@");
    class_addMethod(del, S("frame:"), (IMP)frame, "v@:@");
    objc_registerClassPair(del);
    id name = (id)CFStringCreateWithCString(NULL, "GLDemoDelegate", 0x08000100u);
    return UIApplicationMain(argc, argv, NULL, name);
}
