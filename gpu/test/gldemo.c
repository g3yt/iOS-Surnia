/*
 * GL Demo: an app on the Home Screen that draws with GL ES 2.0 into a
 * CAEAGLLayer (GPU plan step 4, milestone B: drawables).
 *
 * The usual iOS GL app, in C on the Objective-C runtime: a UIWindow, a
 * UIView whose layer is a CAEAGLLayer, an EAGLContext, a framebuffer whose
 * colour renderbuffer gets its storage from the layer
 * (renderbufferStorage:fromDrawable:), and a CADisplayLink that draws a
 * spinning colour triangle and calls presentRenderbuffer: every frame.
 * Tapping the screen changes the background colour; tapping the bar at the
 * top runs the speed test (bench.h; tools/android/build-bench.sh is the same
 * for stock Android), about 20 s with the picture standing still.
 *
 * Log in /private/var/surnia-gldemo.txt (sd_update makes it writable for
 * mobile); the engine's messages go to the app's stderr (syslog). The engine
 * serves it because /private/var/surnia-gl-allow names "GLDemo".
 */
#include <stdlib.h>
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
typedef struct { float x, y; } CGPoint;
typedef struct { float w, h; } CGSize;
typedef signed char BOOL;

Class objc_getClass(const char *name);
Class objc_allocateClassPair(Class super, const char *name, size_t extra);
void objc_registerClassPair(Class cls);
Class object_getClass(id obj);
BOOL class_addMethod(Class cls, SEL name, IMP imp, const char *types);
SEL sel_registerName(const char *name);
void objc_msgSend(void);
void objc_msgSend_stret(void);
void objc_msgSendSuper(void);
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

/*
 * Touch recorder: when each touch event reaches the app's window and when
 * the scroll view at the bottom moves, to tell late events from late
 * drawing (Settings scrolls only once the finger lifts). Kept in memory;
 * written once nothing has happened for 0.7 s.
 */
static struct { double t, stamp; char what; float y; } rec[600];
static unsigned recs, rec_drags;
static id scroller;

static void note(char what, double stamp, float y)
{
    if (recs < sizeof rec / sizeof rec[0]) {
        rec[recs].t = now();
        rec[recs].stamp = stamp;
        rec[recs].what = what;
        rec[recs++].y = y;
    }
}

static void rec_flush(double t)
{
    if (!recs || t - rec[recs - 1].t < 0.7 || !out)
        return;
    unsigned n[128] = { 0 };
    for (unsigned i = 0; i < recs; i++)
        n[(int)rec[i].what & 127]++;
    if (n['M'] && rec_drags++ < 12) {
        fprintf(out, "drag %u: %u began, %u moved, %u ended; %u drag starts, %u scrolls "
                "(ms: B/M/E finger y, D drag start, S offset; [age of the event])\n",
                rec_drags, n['B'], n['M'], n['E'], n['D'], n['S']);
        for (unsigned i = 0; i < recs; i++) {
            fprintf(out, " %.0f%c%.0f", (rec[i].t - rec[0].t) * 1e3, rec[i].what, rec[i].y);
            if (rec[i].stamp > 0)
                fprintf(out, "[%.0f]", rec[i].stamp * 1e3);
        }
        fputc('\n', out);
        fflush(out);
        fsync(fileno(out));
    }
    recs = 0;
}

static CGPoint point_of(id obj, SEL sel)
{
    CGPoint p;
    ((void (*)(CGPoint *, id, SEL))objc_msgSend_stret)(&p, obj, sel);
    return p;
}

static void win_send_event(id self, SEL _cmd, id event)
{
    id touch = MSG(id)(MSG(id)(event, S("allTouches")), S("anyObject"));
    if (touch) {
        static const char names[] = "BMSEC";    /* UITouchPhase; stationary shown as '-' */
        int ph = MSG(int)(touch, S("phase"));
        CGPoint p;
        ((void (*)(CGPoint *, id, SEL, id))objc_msgSend_stret)(&p, touch, S("locationInView:"), (id)0);
        double up = MSG(double)(MSG(id)(CLS("NSProcessInfo"), S("processInfo")), S("systemUptime"));
        double age = up - MSG(double)(touch, S("timestamp"));
        note(ph == 2 ? '-' : ph >= 0 && ph < 5 ? names[ph] : '?', age, p.y);
    }
    struct { id self; Class super; } sup = { self, objc_getClass("UIWindow") };
    ((void (*)(void *, SEL, id))objc_msgSendSuper)(&sup, _cmd, event);
}

static void did_scroll(id self, SEL _cmd, id sv)
{
    (void)self; (void)_cmd;
    note('S', 0, point_of(sv, S("contentOffset")).y);
}

static void will_drag(id self, SEL _cmd, id sv)
{
    (void)self; (void)_cmd;
    note('D', 0, point_of(sv, S("contentOffset")).y);
}

/* A striped scroll view over the bottom third. */
static void add_scroller(id win, id delegate, CGRect b)
{
    CGRect f = { 0, b.h * 0.6f, b.w, b.h * 0.4f };
    scroller = MSG(id)(CLS("UIScrollView"), S("alloc"));
    scroller = MSG(id, CGRect)(scroller, S("initWithFrame:"), f);
    MSG(void, CGSize)(scroller, S("setContentSize:"), (CGSize){ b.w, 40 * 60 });
    MSG(void, id)(scroller, S("setDelegate:"), delegate);
    for (int i = 0; i < 60; i++) {
        id v = MSG(id)(CLS("UIView"), S("alloc"));
        v = MSG(id, CGRect)(v, S("initWithFrame:"), (CGRect){ 0, 40.0f * (float)i, b.w, 40 });
        id c = MSG(id, float, float, float, float)(CLS("UIColor"), S("colorWithHue:saturation:brightness:alpha:"),
                                                    (float)(i % 10) / 10.0f, 0.6f, 0.9f, 1.0f);
        MSG(void, id)(v, S("setBackgroundColor:"), c);
        MSG(void, id)(scroller, S("addSubview:"), v);
    }
    MSG(void, id)(win, S("addSubview:"), scroller);
}

#define BENCH_SAY(fmt, ...) say(fmt, ##__VA_ARGS__)
#define bench_now now
#include "bench.h"

static id label;                /* the bar at the top */
static int bench_wait;          /* frames until the test starts; 0 = not asked for */
#define BAR_H 60

static void set_label(const char *s)
{
    id t = MSG(id, const char *)(CLS("NSString"), S("stringWithUTF8String:"), s);
    MSG(void, id)(label, S("setText:"), t);
}

static void add_label(id win, CGRect b)
{
    label = MSG(id)(CLS("UILabel"), S("alloc"));
    label = MSG(id, CGRect)(label, S("initWithFrame:"), (CGRect){ 0, 20, b.w, BAR_H });
    MSG(void, int)(label, S("setTextAlignment:"), 1);
    MSG(void, int)(label, S("setNumberOfLines:"), 2);
    set_label("Tap here for the speed test\n(about 50 seconds)");
    MSG(void, id)(win, S("addSubview:"), label);
}

/* Twice: textures in plain rows (A), then in the GPU's tiles (B), if the order
 * of the tiles can be measured (gpu/gli/tiles.c). With the same pictures and
 * faster sprites, B is for all programs started from now on. */
static void run_bench(void)
{
    float a[BN_SCENES] = { 0 }, b[BN_SCENES] = { 0 };
    uint32_t sum[BN_SCENES];
    char s[120];
    GLint block = 0;
    glPixelStorei(0x53550003, 0);
    glGetIntegerv(0x53550003, &block);
    say("bench: tiles measured: blocks of %d (0: not found)", (int)block);
    say("bench: A, plain textures");
    glPixelStorei(0x53550002, 0);
    int bad = bench_run(a), differ = 0, sprites = 0;
    memcpy(sum, bn_sum, sizeof sum);
    if (block) {
        say("bench: B, tiled textures");
        glPixelStorei(0x53550002, 1);
        bad |= bench_run(b);
        glPixelStorei(0x53550002, 0);
    }
    for (int i = 0; i < BN_SCENES; i++) {
        if (block && sum[i] != bn_sum[i]) {
            differ++;
            say("bench: %s: %u plain, %u tiled", bn_scene[i].name, sum[i], bn_sum[i]);
        }
        if (bn_scene[i].draw == bn_sprites)
            sprites = i;
    }
    int on = block && !bad && !differ && b[sprites] > a[sprites] * 1.05f;
    glPixelStorei(0x53550004, on);
    say("bench: tiles %s (%d of %d pictures differ, sprites %.0f -> %.0f fps)", on ? "ON" : "off", differ,
        (int)BN_SCENES, a[sprites], b[sprites]);
    snprintf(s, sizeof s, "Test %s. Sprites %.0f, tiled %.0f fps\nTiles %s", bad ? "FAILED" : "done", a[sprites],
             b[sprites], on ? "ON: try the game again" : !block ? "off: order not found"
                         : differ ? "off: pictures differ" : "off");
    set_label(s);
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

static const GLfloat tri_pos[] = { 0.0f, 0.9f, -0.78f, -0.45f, 0.78f, -0.45f };
static const GLfloat tri_col[] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };

static void triangle_arrays(void)
{
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri_pos);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, tri_col);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
}

static void frame(id self, SEL _cmd, id link)
{
    (void)self; (void)_cmd; (void)link;
    double t = now();
    rec_flush(t);
    MSG(BOOL, id)(CLS("EAGLContext"), S("setCurrentContext:"), ctx);
    if (bench_wait && !--bench_wait) {  /* a few frames after the tap, so the bar's text is up */
        glDisableVertexAttribArray(1);
        run_bench();
        triangle_arrays();
        t_last = t = now();
        frames_last = frames;
    }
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
    (void)_cmd; (void)event;
    CGPoint p;
    ((void (*)(CGPoint *, id, SEL, id))objc_msgSend_stret)(&p, MSG(id)(touches, S("anyObject")), S("locationInView:"),
                                                           self);
    if (p.y < 20 + BAR_H) {
        if (!bench_wait) {
            bench_wait = 20;
            set_label("Speed test running...\nabout 50 seconds, please wait");
        }
        return;
    }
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

    id win = MSG(id)(CLS("GLDemoWindow"), S("alloc"));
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
    add_scroller(win, self, b);
    add_label(win, b);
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
    triangle_arrays();
    say("program ready in %.0f ms, GL error %#x", (now() - t0) * 1e3, glGetError());

    t_start = t_last = now();
    id link = MSG(id, id, SEL)(CLS("CADisplayLink"), S("displayLinkWithTarget:selector:"), self, S("frame:"));
    id loop = MSG(id)(CLS("NSRunLoop"), S("mainRunLoop"));
    MSG(void, id, id)(link, S("addToRunLoop:forMode:"), loop, NSDefaultRunLoopMode);
    /* Not the common modes: drawing on the main thread during a drag delayed
     * the finger's events, and no list coasted any more (2026-12-22). */
    return 1;
}

int main(int argc, char *argv[])
{
    Class view = objc_allocateClassPair(objc_getClass("UIView"), "GLDemoView", 0);
    class_addMethod(object_getClass((id)view), S("layerClass"), (IMP)layer_class, "#@:");
    class_addMethod(view, S("touchesBegan:withEvent:"), (IMP)tapped, "v@:@@");
    objc_registerClassPair(view);
    Class wc = objc_allocateClassPair(objc_getClass("UIWindow"), "GLDemoWindow", 0);
    class_addMethod(wc, S("sendEvent:"), (IMP)win_send_event, "v@:@");
    objc_registerClassPair(wc);
    Class del = objc_allocateClassPair(objc_getClass("NSObject"), "GLDemoDelegate", 0);
    class_addMethod(del, S("application:didFinishLaunchingWithOptions:"), (IMP)did_finish, "c@:@@");
    class_addMethod(del, S("frame:"), (IMP)frame, "v@:@");
    class_addMethod(del, S("scrollViewDidScroll:"), (IMP)did_scroll, "v@:@");
    class_addMethod(del, S("scrollViewWillBeginDragging:"), (IMP)will_drag, "v@:@");
    objc_registerClassPair(del);
    id name = (id)CFStringCreateWithCString(NULL, "GLDemoDelegate", 0x08000100u);
    return UIApplicationMain(argc, argv, NULL, name);
}
