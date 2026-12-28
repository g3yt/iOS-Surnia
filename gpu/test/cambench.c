/*
 * The cameras on the phone without iOS: each streams for a while, the rate, the
 * brightness and one small picture go into the crash-safe log ("CB ..." and, as
 * hex digits, "CAMF:" / "CAMR:" / "CAMS:" lines; tools/campic.py makes PNGs).
 * Built by `CAMBENCH=1 bash gpu/gli/build.sh glbench`; included by glbench.c.
 */
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../kext/msmio/camuser.h"
#include "../../user/h2isp/convert.h"

kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout);
kern_return_t IOConnectMapMemory(mach_port_t c, uint32_t type, task_port_t t, vm_address_t *at, vm_size_t *size, uint32_t options);

static mach_port_t cam;

static kern_return_t call(uint32_t sel, uint64_t a, uint64_t b, uint64_t c, uint32_t nin, uint64_t *o)
{
    uint64_t in[3] = { a, b, c };
    uint32_t n = 4;
    return IOConnectCallScalarMethod(cam, sel, in, nin, o, &n);
}

static double ms(uint64_t t) { return (double)t / 19200.0; }

/* A picture's 160 x 120 samples as hex digits: Y, then U and V at a quarter. */
static void cam_show(const char *tag, const uint8_t *y, const uint8_t *uv, unsigned w, unsigned h)
{
    static char s[340];
    unsigned sx = w / 160, sy = h / 120;
    for (unsigned j = 0; j < 120; j++) {
        char *p = s + sprintf(s, "%s:%03u:", tag, j);
        for (unsigned i = 0; i < 160; i++)
            p += sprintf(p, "%x", y[(j * sy + sy / 2) * w + i * sx + sx / 2] >> 4);
        if (!(j & 1))
            for (unsigned i = 0; i < 80; i++) {
                const uint8_t *c = uv + (j * sy / 2) * w + (i * sx) * 2;
                p += sprintf(p, "%x%x", c[0] >> 4, c[1] >> 4);
            }
        say("%s", s);
    }
}

static void cam_run(int which, int mode, const char *tag, unsigned pictures)
{
    static uint8_t *yy, *uv;
    static struct tone tone;
    uint64_t o[4] = { 0 }, seq = 0;
    kern_return_t kr = call(CAM_START, which, mode, 0, 2, o);
    unsigned w = o[0], h = o[1], line = o[2], step = o[3];
    say("CB %s: start %#x, %ux%u, %u bytes a line", tag, kr, w, h, line);
    if (kr)
        return;
    vm_address_t at = 0;
    vm_size_t size = 0;
    kr = IOConnectMapMemory(cam, 0, mach_task_self(), &at, &size, CAM_MAP_OPTIONS);
    if (kr) {
        say("CB no memory %#x", kr);
        return;
    }
    if (which == CAM_REAR) {
        static uint8_t copy[1600 * 960];
        uint64_t a = mach_absolute_time();
        memcpy(copy, (void *)at, sizeof copy);
        uint64_t b = mach_absolute_time();
        volatile unsigned sum = 0;
        for (unsigned i = 0; i < sizeof copy; i++)
            sum += ((volatile uint8_t *)at)[i];
        uint64_t d = mach_absolute_time();
        static struct tone tt;
        static uint8_t y2[1280 * 960], uv2[1280 * 480];
        tone_start(&tt, 0);
        rear_picture(&tt, copy, 1600, 1280, 960, y2, 1280, uv2, 1280);
        uint64_t e = mach_absolute_time();
        rear_picture(&tt, copy, 1600, 1280, 960, y2, 1280, uv2, 1280);
        say("CB %s: 1.5 MB copied out in %.1f ms, read by bytes %.1f ms; a picture from the copy %.1f, %.1f ms", tag, ms(b - a), ms(d - b),
            ms(e - d), ms(mach_absolute_time() - e));
    }
    yy = realloc(yy, w * h);
    uv = realloc(uv, w * h / 2);
    if (which == CAM_REAR) {
        tone_start(&tone, mode);
        if (!mode)                      /* the phone lies on its back: the sensor's own colour bars */
            say("CB colour bars: %#x", call(CAM_PATTERN, 2, 0, 0, 1, o + 3));
    }
    uint64_t t0 = 0, spent = 0, first = 0;
    for (unsigned n = 0; n < pictures; n++) {
        kr = call(CAM_WAIT, seq, 1500, 0, 2, o);
        if (kr) {
            say("CB %s: picture %u: %#x", tag, n, kr);
            break;
        }
        seq = o[1];
        if (!t0)
            t0 = mach_absolute_time(), first = seq;
        const uint8_t *raw = (const uint8_t *)at + o[0] * step;
        uint64_t a = mach_absolute_time();
        if (which == CAM_FRONT) {
            front_picture(raw, yy, w, uv, w, 0);
        } else {
            struct expo e;
            rear_picture(&tone, raw, line, w, h, yy, w, uv, w);
            if (tone_next(&tone, &e))
                call(CAM_EXPOSE, e.lines, e.gain, e.frame, 3, o + 3);
        }
        spent += mach_absolute_time() - a;
        if (n % 15 == 14 || n + 1 == pictures) {
            unsigned long sum = 0, u = 0, v = 0;
            for (unsigned i = 0; i < w * h; i += 97)
                sum += yy[i];
            for (unsigned i = 0; i < w * h / 2; i += 98)
                u += uv[i], v += uv[i + 1];
            say("CB %s: %u pictures (%u came), one every %.1f ms, %.1f ms of work each; mean Y %lu U %lu V %lu; %u lines, gain %u/32, "
                "white %u %u; raw mean %u", tag, n + 1, (unsigned)(seq - first + 1), ms(mach_absolute_time() - t0) / (n ? n : 1),
                ms(spent) / (n + 1), sum / (w * h / 97), u / (w * h / 2 / 98), v / (w * h / 2 / 98), tone.now.lines, tone.now.gain,
                tone.wr, tone.wb, tone.mean);
        }
    }
    if (which == CAM_REAR && seq)       /* the front camera sees whoever stands there: numbers only */
        cam_show(tag, yy, uv, w, h);
    if (which == CAM_REAR && !mode && seq)
        for (unsigned p = 0; p <= 900; p += 300) {
            kr = call(CAM_FOCUS, p, 0, 0, 1, o);
            usleep(200000);
            for (int i = 0; i < 3 && !call(CAM_WAIT, seq, 1500, 0, 2, o); i++)
                seq = o[1];
            say("CB focus %u: %#x, sharpness %u", p, kr, rear_sharpness((const uint8_t *)at + o[0] * step, line, w, h, tone.mean));
        }
    kr = call(CAM_STOP, 0, 0, 0, 0, o);
    say("CB %s: stop %#x", tag, kr);
}

/* CAMBENCH=2: the scene in front of the rear camera. Its brightness at Android's settings for the
 * same scene, detail over the lens's whole way, where the search ends, and pieces pixel by pixel. */
static uint32_t scene_wait(uint64_t *seq, unsigned pictures, uint64_t *o)
{
    kern_return_t kr = 0;
    while (pictures-- && !(kr = call(CAM_WAIT, *seq, 1500, 0, 2, o)))
        *seq = o[1];
    return kr;
}

/* 128 x 96 places of the Y plane, eight bits each: "CAMP<tag>:row:hex" */
static void scene_piece(char tag, const uint8_t *y, unsigned w, unsigned x0, unsigned y0)
{
    static char s[300];
    for (unsigned j = 0; j < 96; j++) {
        char *p = s + sprintf(s, "CAMP%c:%03u:", tag, j);
        for (unsigned i = 0; i < 128; i++)
            p += sprintf(p, "%02x", y[(y0 + j) * w + x0 + i]);
        say("%s", s);
    }
}

static void cam_scene(int mode)
{
    static uint8_t yy[2560 * 1920], uv[2560 * 960];
    static struct tone tone;
    static const struct expo fixed[] = { { 2010, 32, 2025 }, { 2010, 160, 2025 }, { 2010, 320, 2025 }, { 1005, 320, 2025 }, { 4035, 160, 4050 } };
    uint64_t o[4] = { 0 }, seq = 0;
    kern_return_t kr = call(CAM_START, CAM_REAR, mode, 0, 2, o);
    unsigned w = o[0], h = o[1], line = o[2], step = o[3];
    vm_address_t at = 0;
    vm_size_t size = 0;
    if (kr || (kr = IOConnectMapMemory(cam, 0, mach_task_self(), &at, &size, CAM_MAP_OPTIONS))) {
        say("CS mode %d: %#x", mode, kr);
        return;
    }
    static unsigned best;
    for (unsigned i = 0; i < (mode == CAM_HALF ? sizeof fixed / sizeof fixed[0] : 1); i++) {
        struct expo e;
        tone_start(&tone, mode);
        kr = call(CAM_EXPOSE, fixed[i].lines, fixed[i].gain, fixed[i].frame, 3, o + 3);
        kr |= scene_wait(&seq, 5, o);
        tone.now = fixed[i];
        tone.skip = 0;
        rear_picture(&tone, (const uint8_t *)at + o[0] * step, line, w, h, yy, w, uv, w);
        tone_next(&tone, &e);
        say("CS mode %d (%ux%u): %u lines, gain %u/32: raw mean %u, mean Y %u (%#x)", mode, w, h, fixed[i].lines, fixed[i].gain, tone.mean,
            brightness(yy, w, w, h), kr);
    }
    tone_start(&tone, mode);
    call(CAM_EXPOSE, tone.now.lines, tone.now.gain, tone.now.frame, 3, o + 3);
    static struct focus f;
    memset(&f, 0, sizeof f);
    int moved = 0, held = 0;
    for (unsigned n = 0; n < (mode == CAM_HALF ? 150 : 25) && held < 6; n++) {        /* as h2isp.c does it */
        struct expo e;
        uint32_t pos;
        if ((kr = scene_wait(&seq, 1, o)))
            break;
        const uint8_t *raw = (const uint8_t *)at + o[0] * step;
        rear_picture(&tone, raw, line, w, h, yy, w, uv, w);
        if (tone_next(&tone, &e))
            call(CAM_EXPOSE, e.lines, e.gain, e.frame, 3, o + 3);
        uint32_t d = rear_sharpness(raw, line, w, h, tone.mean);
        if (mode == CAM_HALF && focus_next(&f, d, tone.steady > 0, &pos))
            call(CAM_FOCUS, pos, 0, 0, 1, o + 3), moved++;
        held = f.state == F_HOLD ? held + 1 : 0;
    }
    say("CS mode %d: settled at %u lines, gain %u/32, frame %u, raw mean %u, Y %u, white %u %u; search ended at %d after %d moves, state %d, "
        "detail %u, least %u (%#x)", mode, tone.now.lines, tone.now.gain, tone.now.frame, tone.mean, brightness(yy, w, w, h), tone.wr, tone.wb,
        f.pos, moved, f.state, f.top, f.low, kr);
    unsigned k = w / 1280, px = 860 * k, py = 300 * k;
    if (mode == CAM_HALF)
        cam_show("CAMR", yy, uv, w, h);
    if (mode == CAM_HALF)
        scene_piece('a', yy, w, px, py);
    uint32_t top = 0;
    for (unsigned p = 0; mode == CAM_HALF && p <= 1000; p += p < 500 ? 25 : 100) {
        kern_return_t mk = call(CAM_FOCUS, p, 0, 0, 1, o + 3);
        kr = mk | scene_wait(&seq, 4, o);
        uint32_t d[3];
        for (int i = 0; i < 3; i++) {
            kr |= scene_wait(&seq, 1, o);
            d[i] = rear_sharpness((const uint8_t *)at + o[0] * step, line, w, h, tone.mean);
        }
        say("CS mode %d: lens %4u: detail %u %u %u (%#x)", mode, p, d[0], d[1], d[2], kr);
        if (d[0] + d[1] + d[2] > top)
            top = d[0] + d[1] + d[2], best = p;
    }
    call(CAM_FOCUS, best, 0, 0, 1, o + 3);
    scene_wait(&seq, 6, o);
    rear_picture(&tone, (const uint8_t *)at + o[0] * step, line, w, h, yy, w, uv, w);
    say("CS mode %d: pieces below with the lens at %u", mode, best);
    scene_piece(mode == CAM_HALF ? 'b' : 'd', yy, w, px, py);
    say("CS mode %d: stop %#x", mode, call(CAM_STOP, 0, 0, 0, 0, o));
}

void *IOServiceNameMatching(const char *);
CFTypeRef IORegistryEntryCreateCFProperty(io_object_t, CFTypeRef key, CFTypeRef, uint32_t);
CFTypeRef CFStringCreateWithCString(CFTypeRef, const char *, uint32_t);
const uint8_t *CFDataGetBytePtr(CFTypeRef);

void cambench(void)
{
    uint64_t o[4] = { 0 };
    /* what libMobileGestalt looks for (docs/BOOT-TIME.md) */
    io_object_t wl = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceNameMatching("wlan"));
    CFTypeRef mac = wl ? IORegistryEntryCreateCFProperty(wl, CFStringCreateWithCString(NULL, "local-mac-address", 0x600), NULL, 0) : NULL;
    const uint8_t *mb = mac ? CFDataGetBytePtr(mac) : NULL;
    say("CB wlan entry: %s, address %s", wl ? "found" : "MISSING", mb && mb[0] == 2 && mb[5] == 1 ? "right" : "MISSING");
    kern_return_t kr = IOServiceOpen(IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching(CAM_CLASS)),
                                     mach_task_self(), 0, &cam);
    say("CB open %#x", kr);
    if (kr)
        return;
    kr = call(CAM_INFO, 0, 0, 0, 0, o);
    say("CB sensors %04x %04x, motor %02x (%#x)", (unsigned)o[0], (unsigned)o[1], (unsigned)o[2], kr);
#if CAMBENCH == 2
    cam_scene(CAM_HALF);
    cam_scene(CAM_FULL);
    return;
#endif
    cam_run(CAM_FRONT, 0, "CAMF", 30);
    cam_run(CAM_REAR, CAM_HALF, "CAMR", 45);
    cam_run(CAM_REAR, CAM_FULL, "CAMS", 4);
}
