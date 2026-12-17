/*
 * surnia_hidd: surnia's touchscreen and buttons, as iOS input events.
 *
 * The kernel's MSMTouch (kext/msmfb/ts.c) reads the Synaptics controller and
 * the buttons; its user client (tsuc.c) hands the latest state to this
 * daemon (struct mts_report, tsuser.h). iOS takes input from the HID event
 * system in backboardd, so each change becomes an IOHIDEvent dispatched to
 * it through an event system client, the design m0xnu uses on iOS 9
 * (touchd.c), here with iOS 6.1.3's API:
 *
 *   IOHIDEventSystemClientCreate(allocator)  (10B329: one argument)
 *   IOHIDEventSystemClientDispatchEvent(client, event)
 *
 * Touches: one "hand" digitizer event carrying a finger event per contact
 * that is down, or that just lifted, with x and y normalized to the 640x960
 * frame iOS draws. The panel shows columns crop-x .. crop-x + panel-width of
 * that frame (AppleCLCD's properties), so sensor x maps into that window.
 * backboardd (10B329) reads index, identity, event mask, range, touch,
 * pressure and major radius of these events (digitizer fields 5-10, 0x14).
 *
 * Buttons, as consumer-page keys (what backboardd takes from the iPhone's
 * own buttons): Power -> Power (0x30), Volume Up -> Menu, i.e. Home (0x40)
 * (surnia has no Home button), Volume Down -> Volume Decrement (0xea).
 *
 * Polls the user client every 8 ms (TODO(tsuc): a blocking read). Logs to
 * the console and to LOG_PATH on the root file system (the SD card).
 *
 * Built like surnia_keybag: the Mac's clang and ld against text stubs (the
 * .tbd files beside this one), for iOS 6 armv7.
 */
#include <stddef.h>
#include <stdint.h>

#include "../kext/msmfb/tsuser.h"
#include "hidcore.h"

typedef uint32_t mach_port_t;
typedef int kern_return_t;
typedef const void *CFTypeRef;
typedef const void *CFAllocatorRef;
typedef const void *CFStringRef;
typedef void *CFMutableDictionaryRef;
typedef const void *CFNumberRef;
typedef unsigned long CFTypeID;
typedef void *IOHIDEventRef;
typedef void *IOHIDEventSystemClientRef;
typedef float IOHIDFloat; /* 32-bit: float */
typedef unsigned char Boolean;
typedef uint64_t AbsoluteTime;

extern mach_port_t kIOMasterPortDefault;
extern mach_port_t mach_task_self_;
extern CFAllocatorRef kCFAllocatorDefault;

CFMutableDictionaryRef IOServiceMatching(const char *name);
mach_port_t IOServiceGetMatchingService(mach_port_t master, CFMutableDictionaryRef matching);
kern_return_t IOServiceOpen(mach_port_t service, mach_port_t task, uint32_t type, mach_port_t *conn);
kern_return_t IOObjectRelease(mach_port_t o);
kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t selector, const void *in, size_t in_size,
                                        void *out, size_t *out_size);
CFTypeRef IORegistryEntryCreateCFProperty(mach_port_t entry, CFStringRef key, CFAllocatorRef a, uint32_t options);
CFStringRef __CFStringMakeConstantString(const char *s);
#define CFSTR(s) __CFStringMakeConstantString(s)
Boolean CFNumberGetValue(CFNumberRef n, long type, void *out);
CFTypeID CFGetTypeID(CFTypeRef o);
CFTypeID CFNumberGetTypeID(void);
void CFRelease(CFTypeRef o);
#define kCFNumberSInt32Type 3

IOHIDEventSystemClientRef IOHIDEventSystemClientCreate(CFAllocatorRef a);
void IOHIDEventSystemClientDispatchEvent(IOHIDEventSystemClientRef c, IOHIDEventRef e);
IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef a, AbsoluteTime t, uint32_t transducer, uint32_t index,
                                             uint32_t identity, uint32_t event_mask, uint32_t button_mask,
                                             IOHIDFloat x, IOHIDFloat y, IOHIDFloat z, IOHIDFloat tip_pressure,
                                             IOHIDFloat barrel_pressure, Boolean range, Boolean touch,
                                             uint32_t options);
IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef a, AbsoluteTime t, uint32_t index,
                                                   uint32_t identity, uint32_t event_mask, IOHIDFloat x,
                                                   IOHIDFloat y, IOHIDFloat z, IOHIDFloat tip_pressure,
                                                   IOHIDFloat twist, Boolean range, Boolean touch,
                                                   uint32_t options);
IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef a, AbsoluteTime t, uint32_t page, uint32_t usage,
                                            Boolean down, uint32_t flags);
void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child);
void IOHIDEventSetFloatValue(IOHIDEventRef e, uint32_t field, IOHIDFloat v);

uint64_t mach_absolute_time(void);
struct mach_timebase_info { uint32_t numer, denom; };
kern_return_t mach_timebase_info(struct mach_timebase_info *info);
mach_port_t mach_thread_self(void);
kern_return_t thread_policy_set(mach_port_t thread, uint32_t flavor, const int32_t *policy, uint32_t count);
#define THREAD_TIME_CONSTRAINT_POLICY 2u
int usleep(uint32_t us);
int open(const char *path, int flags, ...);
long write(int fd, const void *buf, size_t n);
int fsync(int fd);
int snprintf(char *buf, size_t n, const char *fmt, ...);

#define O_WRONLY 0x1
#define O_APPEND 0x8
#define O_CREAT 0x200
#define LOG_PATH "/private/var/surnia-hidd.txt"

/* IOHIDEventTypes.h (iOS 6) */
#define TRANSDUCER_HAND 3u
#define FIELD_DIGITIZER_MAJOR_RADIUS 0x000b0014u
#define PAGE_CONSUMER 0x0cu

/* ---- log ---- */

static int log_fd = -1;
static unsigned logged;
static struct mach_timebase_info tb;

/* Milliseconds since boot (mach_absolute_time counts from boot). */
static unsigned uptime_ms(void)
{
    if (!tb.denom && (mach_timebase_info(&tb) || !tb.denom)) {
        tb.numer = 1;
        tb.denom = 1;
    }
    return (unsigned)(mach_absolute_time() * tb.numer / tb.denom / 1000000u);
}

/* One line, prefixed with the time since boot, to the console and LOG_PATH. */
static void say(const char *s)
{
    char line[224];
    unsigned ms = uptime_ms();
    int n = snprintf(line, sizeof(line), "%u.%03u %s", ms / 1000u, ms % 1000u, s);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line))
        n = sizeof(line) - 1;
    write(2, line, (size_t)n);
    if (log_fd >= 0) {
        write(log_fd, line, (size_t)n);
        fsync(log_fd);
    }
}

#define SAY(...)                                     \
    do {                                             \
        char line_[192];                             \
        snprintf(line_, sizeof(line_), __VA_ARGS__); \
        say(line_);                                  \
    } while (0)

/* Dispatch one event to backboardd, timing the call: the send blocks when
 * backboardd is not taking events off its port (its queue holds only a
 * few messages), which the log should show. */
static unsigned dispatched, slow;

static void dispatch(IOHIDEventSystemClientRef sys, IOHIDEventRef e, const char *what)
{
    unsigned t0 = uptime_ms();
    IOHIDEventSystemClientDispatchEvent(sys, e);
    unsigned dt = uptime_ms() - t0;
    dispatched++;
    if (dispatched == 1)
        SAY("surnia_hidd: first event (%s) dispatched in %u ms\n", what, dt);
    if (dt >= 50 && slow < 40) {
        SAY("surnia_hidd: %s took %u ms to dispatch (backboardd not taking events)\n", what, dt);
        slow++;
    }
}

/* ---- geometry ---- */

static struct hid_geom geom = { 640, 540, 48 };

static uint32_t clcd_prop(mach_port_t clcd, const char *key, uint32_t dflt)
{
    CFTypeRef v = IORegistryEntryCreateCFProperty(clcd, CFSTR(key), kCFAllocatorDefault, 0);
    int32_t n = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberSInt32Type, &n) && n > 0) {
        CFRelease(v);
        return (uint32_t)n;
    }
    if (v)
        CFRelease(v);
    return dflt;
}

static void read_geometry(void)
{
    mach_port_t clcd = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("AppleCLCD"));
    if (!clcd) {
        SAY("surnia_hidd: no AppleCLCD; assuming %u of %u columns shown from column %u\n", geom.panel_w,
            geom.disp_w, geom.crop_x);
        return;
    }
    geom.disp_w = clcd_prop(clcd, "display-width", geom.disp_w);
    geom.panel_w = clcd_prop(clcd, "panel-width", geom.panel_w);
    geom.crop_x = clcd_prop(clcd, "crop-x", 0);
    IOObjectRelease(clcd);
    SAY("surnia_hidd: frame %u wide, panel shows columns %u-%u\n", geom.disp_w, geom.crop_x,
        geom.crop_x + geom.panel_w - 1);
}

/* ---- touches ---- */

static struct hid_state touch_state;

static void send_touches(IOHIDEventSystemClientRef sys, const struct mts_report *r)
{
    struct hid_finger f[HID_SLOTS];
    uint32_t hand_mask;
    int touching;
    unsigned n = hid_touches(&touch_state, &geom, r, f, &hand_mask, &touching);
    if (!n)
        return;
    AbsoluteTime now = mach_absolute_time();
    IOHIDEventRef hand = IOHIDEventCreateDigitizerEvent(kCFAllocatorDefault, now, TRANSDUCER_HAND, 0, 0, hand_mask,
                                                        0, 0, 0, 0, 0, 0, touching, touching, 0);
    if (!hand)
        return;
    for (unsigned i = 0; i < n; i++) {
        IOHIDEventRef e = IOHIDEventCreateDigitizerFingerEvent(kCFAllocatorDefault, now, f[i].slot, f[i].slot + 2u,
                                                               f[i].mask, f[i].x, f[i].y, 0, f[i].pressure, 0,
                                                               f[i].touching, f[i].touching, 0);
        if (e) {
            if (f[i].touching)
                IOHIDEventSetFloatValue(e, FIELD_DIGITIZER_MAJOR_RADIUS, f[i].radius);
            IOHIDEventAppendEvent(hand, e);
            CFRelease(e);
        }
        if ((f[i].started || !f[i].touching) && logged < 200) {
            SAY("surnia_hidd: %s %u at %d,%d of 1000 (%u moves)\n", f[i].started ? "down" : "up", f[i].slot,
                (int)(f[i].x * 1000.0f), (int)(f[i].y * 1000.0f), f[i].moves);
            logged++;
        }
    }
    dispatch(sys, hand, "touch");
    CFRelease(hand);
}

/* ---- buttons ---- */

static const struct {
    uint8_t bit;
    uint16_t usage;
    const char *name;
} keys[] = {
    { MTS_BTN_POWER, 0x30, "power" },
    { MTS_BTN_VOLUP, 0x40, "home (volume up)" },
    { MTS_BTN_VOLDN, 0xea, "volume down" },
};

static void send_buttons(IOHIDEventSystemClientRef sys, uint8_t before, uint8_t now_b)
{
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!((before ^ now_b) & keys[i].bit))
            continue;
        Boolean down = (now_b & keys[i].bit) != 0;
        IOHIDEventRef e =
            IOHIDEventCreateKeyboardEvent(kCFAllocatorDefault, mach_absolute_time(), PAGE_CONSUMER, keys[i].usage,
                                          down, 0);
        if (e) {
            dispatch(sys, e, keys[i].name);
            CFRelease(e);
        }
        SAY("surnia_hidd: %s %s\n", keys[i].name, down ? "down" : "up");
    }
}

/* ---- scheduling ---- */

/* backboardd draws the screen on the CPU (there is no GPU driver), in a
 * priority-54 thread, and only one core runs: while the Lock Screen is
 * shown that thread takes all of it, and an ordinary-priority daemon does
 * not run at all (run 71: 71 kernel reports read late, none sent while the
 * screen was on). A time-constraint (real-time) thread, as iOS gives its
 * own HID and audio threads, preempts it: every 8 ms this one wants at
 * most 1 ms, so it costs drawing little. */
static void go_realtime(void)
{
    if (!tb.denom)
        (void)uptime_ms(); /* reads the timebase */
    uint64_t ms = 1000000ull * tb.denom / tb.numer; /* mach time units per ms */
    int32_t policy[4] = {
        (int32_t)(8 * ms), /* period */
        (int32_t)(1 * ms), /* computation */
        (int32_t)(4 * ms), /* constraint */
        1,                 /* preemptible */
    };
    kern_return_t kr = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, policy, 4);
    SAY("surnia_hidd: real-time scheduling %s (%d), %u time units per ms\n", kr ? "refused" : "on", kr,
        (unsigned)ms);
}

/* ---- main ---- */

static mach_port_t open_touch(void)
{
    for (unsigned tries = 0;; tries++) {
        mach_port_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MSMTouch"));
        mach_port_t conn = 0;
        kern_return_t kr = svc ? IOServiceOpen(svc, mach_task_self_, 0, &conn) : -1;
        if (svc)
            IOObjectRelease(svc);
        if (!kr)
            return conn;
        if (tries == 0 || tries == 30)
            SAY("surnia_hidd: MSMTouch %s (%x); retrying every second\n", svc ? "will not open" : "not found",
                (unsigned)kr);
        usleep(1000000);
    }
}

static IOHIDEventSystemClientRef open_events(void)
{
    for (unsigned tries = 0;; tries++) {
        IOHIDEventSystemClientRef c = IOHIDEventSystemClientCreate(kCFAllocatorDefault);
        if (c)
            return c;
        if (tries == 0 || tries == 30)
            SAY("surnia_hidd: no HID event system yet (backboardd); retrying every second\n");
        usleep(1000000);
    }
}

int main(void)
{
    log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    say("surnia_hidd: start\n");
    go_realtime();
    mach_port_t conn = open_touch();
    read_geometry();
    IOHIDEventSystemClientRef sys = open_events();
    say("surnia_hidd: dispatching touches and buttons\n");

    struct mts_report r, last;
    last.seq = 0;
    last.buttons = 0;
    int have = 0, ready = 0;
    unsigned missed = 0;
    for (;;) {
        size_t size = sizeof(r);
        kern_return_t kr = IOConnectCallStructMethod(conn, MTS_SEL_READ, 0, 0, &r, &size);
        if (kr || size < sizeof(r) || r.version != MTS_REPORT_VERSION) {
            SAY("surnia_hidd: read failed (%x, %u bytes, version %u); stopping\n", (unsigned)kr, (unsigned)size,
                r.version);
            return 1; /* launchd restarts it (KeepAlive) */
        }
        if (have && r.seq - last.seq > 1u && missed < 20) {
            SAY("surnia_hidd: %u kernel reports went by unread\n", (unsigned)(r.seq - last.seq - 1u));
            missed++;
        }
        if (r.ready && !ready) {
            SAY("surnia_hidd: touchscreen %ux%u\n", r.max_x, r.max_y);
            ready = 1;
        }
        if (!have || r.seq != last.seq) {
            if (have)
                send_buttons(sys, last.buttons, r.buttons);
            if (ready && r.max_x && r.max_y)
                send_touches(sys, &r);
            last = r;
            have = 1;
        }
        usleep(8000);
    }
}
