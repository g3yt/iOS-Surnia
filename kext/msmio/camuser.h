/* What the camera service (kext/msmio/camsvc.c) and its clients agree on: the
 * iOS plug-in (user/h2isp) and the test (gpu/test/cambench.c). Scalars only. */
#ifndef CAMUSER_H
#define CAMUSER_H

#define CAM_CLASS "AppleH2CamIn"        /* Celestial loads H2ISP.mediacapture when a service has this class */

enum { CAM_REAR = 0, CAM_FRONT = 1 };
enum { CAM_HALF = 0, CAM_FULL = 1 };    /* rear: 1280 x 960 at up to 60 a second, 2560 x 1920 at up to 30 */

enum {
    CAM_START,          /* in: camera, mode; out: width, height, bytes a line, bytes from one buffer to the next */
    CAM_STOP,
    CAM_WAIT,           /* in: last sequence number seen, milliseconds; out: buffer, sequence number, mach time low, high.
                         * The buffer is the caller's until its next CAM_WAIT. */
    CAM_EXPOSE,         /* rear: exposure in lines, gain in 1/32 (32 to 512), lines a frame */
    CAM_FOCUS,          /* rear: 0 (far) to 1023 */
    CAM_INFO,           /* out: chip ID rear, front; focus motor found */
    CAM_PATTERN,        /* rear, for tests: 0 the picture, 2 the sensor's own colour bars */
    CAM_NSEL
};

/* Memory type 0: all buffers, one after another. Front: UYVY. Rear: raw Bayer,
 * ten bits: four high bytes, then their low bits in a fifth. */
#define CAM_MAP_OPTIONS 0x301u          /* IOConnectMapMemory: anywhere, cached (the caller's cache mode counts) */
#define CAM_LINES_PER_S 60612u          /* rear: a line is 16.5 us */
#endif
