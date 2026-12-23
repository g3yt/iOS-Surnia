/*
 * Sensor Test: a Home Screen app that shows the light and proximity sensors
 * live. For each it shows what the driver reads (the numbers kext/msmio
 * leaves on its MSMSensor services) and what iOS makes of it (the screen's
 * automatic brightness; UIDevice's proximityState), so a failure tells which
 * half is at fault.
 *
 * iOS runs the proximity sensor only while an app asks for it, as this one
 * does, and turns the screen off while something is near: the app vibrates at
 * each "near" and counts them, so the result is there once the hand is gone.
 *
 * Log: /private/var/mobile/Documents/surnia-sensortest.txt
 */
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>

typedef struct objc_object *id;
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef id (*IMP)(id, SEL, ...);
typedef struct { float x, y, w, h; } CGRect;
typedef signed char BOOL;

Class objc_getClass(const char *name);
Class objc_allocateClassPair(Class super, const char *name, size_t extra);
void objc_registerClassPair(Class cls);
BOOL class_addMethod(Class cls, SEL name, IMP imp, const char *types);
SEL sel_registerName(const char *name);
void objc_msgSend(void);
void objc_msgSend_stret(void);
int UIApplicationMain(int argc, char *argv[], id principal, id delegate);
const void *CFStringCreateWithCString(const void *alloc, const char *s, uint32_t enc);
unsigned char CFNumberGetValue(const void *n, int type, void *out);
void CFRelease(const void *o);

#define S(name) sel_registerName(name)
#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define CLS(name) ((id)objc_getClass(name))
#define UTF8 0x08000100u

static FILE *out;
static id light_label, light_note, prox_label, prox_note, prox_box, light_bar;
static float width;
static uint32_t als, prox;              /* the two services */
static int32_t lux_min = -1, lux_max = -1, lux_was = -1;
static int near_was, ios_was, ios_count;

static void say(const char *fmt, ...)
{
    if (!out)
        return;
    struct timeval tv;
    gettimeofday(&tv, 0);
    fprintf(out, "%ld.%d ", (long)tv.tv_sec % 100000, (int)(tv.tv_usec / 100000));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(out, fmt, ap);
    va_end(ap);
    fputc('\n', out);
    fflush(out);
}

/* ---- the driver's side: IOKit, looked up at run time ---- */
static uint32_t (*io_next)(uint32_t);
static const void *(*io_prop)(uint32_t, const void *, const void *, uint32_t);

static int32_t number(uint32_t service, const char *key)
{
    int32_t v = -1;
    if (!service || !io_prop)
        return v;
    const void *k = CFStringCreateWithCString(0, key, UTF8), *n = io_prop(service, k, 0, 0);
    if (n) {
        CFNumberGetValue(n, 3 /* SInt32 */, &v);
        CFRelease(n);
    }
    CFRelease(k);
    return v;
}

static void find_sensors(void)
{
    void *k = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    void *(*matching)(const char *) = k ? (void *(*)(const char *))dlsym(k, "IOServiceMatching") : 0;
    int (*get)(uint32_t, void *, uint32_t *) = k ? (int (*)(uint32_t, void *, uint32_t *))dlsym(k, "IOServiceGetMatchingServices") : 0;
    uint32_t it = 0, s;
    if (k) {
        io_next = (uint32_t (*)(uint32_t))dlsym(k, "IOIteratorNext");
        io_prop = (const void *(*)(uint32_t, const void *, const void *, uint32_t))dlsym(k, "IORegistryEntryCreateCFProperty");
    }
    if (!matching || !get || !io_next || !io_prop || get(0, matching("MSMSensor"), &it)) {
        say("no IOKit");
        return;
    }
    while ((s = io_next(it))) {
        int32_t kind = number(s, "msm-sensor");
        if (kind == 2)
            als = s;
        if (kind == 3)
            prox = s;
    }
    say("light sensor service %x, proximity %x", als, prox);
}

static void vibrate(void)
{
    static void (*play)(uint32_t);
    if (!play) {
        void *t = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY);
        play = t ? (void (*)(uint32_t))dlsym(t, "AudioServicesPlaySystemSound") : 0;
    }
    if (play)
        play(0xfffu);                   /* kSystemSoundID_Vibrate */
}

/* ---- the screen ---- */
static void text(id label, const char *fmt, ...)
{
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    const void *s = CFStringCreateWithCString(0, b, UTF8);
    MSG(void, const void *)(label, S("setText:"), s);
    CFRelease(s);
}

static id color(const char *name) { return MSG(id)(CLS("UIColor"), S(name)); }

static id add(id parent, const char *cls, float x, float y, float w, float h)
{
    CGRect r = { x, y, w, h };
    id v = MSG(id, CGRect)(MSG(id)(CLS(cls), S("alloc")), S("initWithFrame:"), r);
    MSG(void, id)(parent, S("addSubview:"), v);
    return v;
}

static id label(id parent, float y, float h, float size, const char *col)
{
    id l = add(parent, "UILabel", 16, y, width - 32, h);
    MSG(void, id)(l, S("setFont:"), MSG(id, float)(CLS("UIFont"), S("boldSystemFontOfSize:"), size));
    MSG(void, id)(l, S("setTextColor:"), color(col));
    MSG(void, id)(l, S("setBackgroundColor:"), color("clearColor"));
    MSG(void, int)(l, S("setNumberOfLines:"), 0);
    return l;
}

static void tick(id self, SEL cmd, id timer)
{
    int32_t lux = number(als, "msm-lux"), near = number(prox, "msm-near"), count = number(prox, "msm-near-count");
    id dev = MSG(id)(CLS("UIDevice"), S("currentDevice"));
    int ios = MSG(BOOL)(dev, S("proximityState")) != 0, asked = MSG(BOOL)(dev, S("isProximityMonitoringEnabled")) != 0;
    float bright = MSG(float)(MSG(id)(CLS("UIScreen"), S("mainScreen")), S("brightness"));

    if (lux >= 0) {
        if (lux_min < 0 || lux < lux_min)
            lux_min = lux;
        if (lux > lux_max)
            lux_max = lux;
    }
    if (lux != lux_was)
        say("light %d lux, screen brightness %d%%", lux, (int)(bright * 100));
    lux_was = lux;
    int pass = lux_min >= 0 && lux_max >= 50 && lux_max > 4 * lux_min;
    if (lux < 0)
        text(light_label, "no reading");
    else
        text(light_label, "%d lux", lux);
    text(light_note, "Lowest %d, highest %d.   %s\nScreen brightness %d%%", lux_min, lux_max,
         pass ? "WORKS" : "Cover the top of the phone, then shine a light on it.", (int)(bright * 100));
    CGRect r = { 16, 128, 0, 10 };
    int32_t v = lux < 0 ? 0 : lux;
    int bits = 0;                       /* the bar is logarithmic: one tenth for each doubling */
    while (bits < 10 && v >> bits)
        bits++;
    r.w = (width - 32) * (float)bits / 10.0f;
    MSG(void, CGRect)(light_bar, S("setFrame:"), r);

    if ((near == 1) != near_was || ios != ios_was) {
        say("proximity: driver %d (%d so far), iOS %d", near, count, ios);
        if ((near == 1 && !near_was) || (ios && !ios_was))
            vibrate();
        if (ios && !ios_was)
            ios_count++;
    }
    near_was = near == 1;
    ios_was = ios;
    MSG(void, id)(prox_box, S("setBackgroundColor:"), color(near == 1 ? "redColor" : "darkGrayColor"));
    text(prox_label, near == 1 ? "NEAR" : near == 0 ? "far" : "no reading yet");
    text(prox_note, "Seen near: driver %d times, iOS %d times.   %s", count < 0 ? 0 : count, ios_count,
         !asked ? "iOS refuses to run the sensor!" : count > 0 && ios_count > 0 ? "WORKS"
         : "Hold your hand over the earpiece: the phone buzzes and the screen goes dark. Take it away and look here.");
}

static BOOL did_finish(id self, SEL cmd, id app, id options)
{
    out = fopen("/private/var/mobile/Documents/surnia-sensortest.txt", "w");
    CGRect full;
    ((void (*)(CGRect *, id, SEL))objc_msgSend_stret)(&full, MSG(id)(CLS("UIScreen"), S("mainScreen")), S("bounds"));
    width = full.w;
    id win = MSG(id, CGRect)(MSG(id)(CLS("UIWindow"), S("alloc")), S("initWithFrame:"), full);
    id vc = MSG(id)(MSG(id)(CLS("UIViewController"), S("alloc")), S("init"));
    id view = MSG(id)(vc, S("view"));
    MSG(void, id)(view, S("setBackgroundColor:"), color("blackColor"));

    text(label(view, 24, 24, 18, "yellowColor"), "Light sensor");
    light_label = label(view, 52, 66, 52, "whiteColor");
    light_bar = add(view, "UIView", 16, 128, 0, 10);
    MSG(void, id)(light_bar, S("setBackgroundColor:"), color("yellowColor"));
    light_note = label(view, 144, 72, 15, "lightGrayColor");

    text(label(view, 236, 24, 18, "cyanColor"), "Proximity sensor");
    prox_box = add(view, "UIView", 16, 266, width - 32, 72);
    prox_label = label(view, 266, 72, 44, "whiteColor");
    MSG(void, int)(prox_label, S("setTextAlignment:"), 1);
    prox_note = label(view, 344, 92, 15, "lightGrayColor");

    MSG(void, id)(win, S("setRootViewController:"), vc);
    MSG(void)(win, S("makeKeyAndVisible"));

    find_sensors();
    MSG(void, BOOL)(app, S("setIdleTimerDisabled:"), 1);
    id dev = MSG(id)(CLS("UIDevice"), S("currentDevice"));
    MSG(void, BOOL)(dev, S("setProximityMonitoringEnabled:"), 1);
    say("proximity monitoring %s", MSG(BOOL)(dev, S("isProximityMonitoringEnabled")) ? "on" : "refused");
    MSG(id, double, id, SEL, id, BOOL)(CLS("NSTimer"), S("scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:"),
                                       0.2, self, S("tick:"), 0, 1);
    tick(self, cmd, 0);
    return 1;
}

int main(int argc, char *argv[])
{
    Class del = objc_allocateClassPair(objc_getClass("NSObject"), "SensorTestDelegate", 0);
    class_addMethod(del, S("application:didFinishLaunchingWithOptions:"), (IMP)did_finish, "c@:@@");
    class_addMethod(del, S("tick:"), (IMP)tick, "v@:@");
    objc_registerClassPair(del);
    return UIApplicationMain(argc, argv, 0, (id)CFStringCreateWithCString(0, "SensorTestDelegate", UTF8));
}
