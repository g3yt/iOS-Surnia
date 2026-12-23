/*
 * vsbench: is iOS's "new frame" signal in step with the panel? For tools/gpurig.sh
 * (no card, no iOS). Listens to AppleCLCD's vsync notifications as QuartzCore does
 * (selector 9, kext/msmfb/uc.c). Each carries the panel's own refresh count: one
 * more every time is right; 0 more or 2 more is a picture shown twice or left out.
 */
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "drm-uapi/msm_drm.h"
#include "xf86drm.h"

typedef mach_port_t io_object_t;
extern const mach_port_t kIOMasterPortDefault;
void *IOServiceMatching(const char *name);
io_object_t IOServiceGetMatchingService(mach_port_t master, void *matching);
kern_return_t IOServiceOpen(io_object_t s, task_port_t t, uint32_t type, mach_port_t *c);
kern_return_t IOConnectSetNotificationPort(mach_port_t c, uint32_t type, mach_port_t port, uintptr_t ref);
kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out,
                                        uint32_t *nout);

enum { TICKS = 600, ROUNDS = 2 };
static int fd = -1;

static void say(const char *fmt, ...)
{
    char l[121] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l, sizeof l - 1, fmt, ap);
    va_end(ap);
    l[strlen(l)] = '\n';
    for (unsigned i = 0; i < 120 && l[i]; i += 8) {
        struct drm_msm_param p = { .pipe = MSM_PIPE_3D0, .param = 0x53550010 };
        memcpy(&p.value, l + i, 8);
        drmCommandWriteRead(fd, DRM_MSM_GET_PARAM, &p, sizeof p);
    }
}

static void run(void)
{
    io_object_t s = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("AppleCLCD"));
    mach_port_t c = 0, port = 0;
    kern_return_t kr = s ? IOServiceOpen(s, mach_task_self(), 0, &c) : -1;
    if (kr) {
        say("VS no display service (%x %x)", s, kr);
        return;
    }
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    kr = IOConnectSetNotificationPort(c, 0, port, 0);
    uint64_t in[2] = { 1, 0 };
    kern_return_t k2 = IOConnectCallScalarMethod(c, 9, in, 2, NULL, NULL);
    say("VS listening (%x %x)", kr, k2);
    for (int r = 0; r < ROUNDS; r++) {
        unsigned step[4] = { 0 }, late = 0;
        uint64_t c0 = 0, t0 = 0, lc = 0, lt = 0, min = ~0ull, max = 0, per = 0;
        for (int n = 0; n < TICKS; n++) {
            struct { mach_msg_header_t h; uint8_t b[256]; } m;
            kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, port, 1000, 0);
            if (kr) {
                say("VS no signal (%x) after %d", kr, n);
                return;
            }
            uint32_t a[6];
            memcpy(a, (uint8_t *)&m + 68, sizeof a);        /* fb_async_msg */
            uint64_t now = mach_absolute_time(), cnt = a[0] | (uint64_t)a[1] << 32, when = a[2] | (uint64_t)a[3] << 32;
            per = a[4];
            late += now - when > 19200u;                    /* 19.2 MHz: 1 ms */
            if (!n) {
                c0 = cnt;
                t0 = when;
            } else {
                uint64_t d = cnt - lc, i = when - lt;
                step[d > 3 ? 3 : d]++;
                min = i < min ? i : min;
                max = i > max ? i : max;
            }
            lc = cnt;
            lt = when;
        }
        double us = (double)(lt - t0) / 19.2;
        say("VS %d signals: %u in step, %u repeated, %u skipped one, %u more; %u heard > 1 ms late", TICKS, step[1], step[0],
            step[2], step[3], late);
        say("VS   signal every %.1f us (%.1f - %.1f), panel every %.1f us, told %.1f us", us / (TICKS - 1),
            (double)min / 19.2, (double)max / 19.2, us / (double)(lc - c0), (double)per / 19.2);
    }
}

int main(void)
{
    for (int i = 0; fd < 0 && i < 300; i++, usleep(100000))
        fd = drmSurniaOpen();
    say("VS start");
    run();
    say("VS end");
    for (;;)
        sleep(100);
}
