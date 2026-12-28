/* The cameras' raw pictures (kext/msmio/camuser.h) as 420f: a full-range Y plane and
 * an interleaved Cb Cr plane of half the size. No iOS calls: also built on the Mac
 * (tests/host/test_convert.c) and into the test without iOS (gpu/test/cambench.c). */
#ifndef CONVERT_H
#define CONVERT_H

#include <stdint.h>

struct expo { uint32_t lines, gain, frame; };   /* CAM_EXPOSE */

struct tone {
    uint8_t lut[4][1024];       /* raw value to picture value, per place in the 2 x 2 pattern */
    uint32_t wr, wb;            /* red's and blue's gain, 256 = 1 */
    struct expo now;
    uint32_t mean;              /* green, above black, 10 bits */
    uint32_t skip, steady;
    uint64_t sum[4];            /* this picture's samples per place */
    uint32_t n, slow;           /* slow: longest frame allowed, in lines */
};

/* `turned`: upside down, as a 4S's front camera sees it (this one is built in the other way
 * round; for photos). Otherwise mirrored left to right, which is what the preview shows once
 * the layer has turned it by the usual 90 degrees. */
void front_picture(const uint8_t *raw, uint8_t *y, unsigned ystep, uint8_t *uv, unsigned uvstep, int turned);
/* Average of some of the Y plane (for the log). */
unsigned brightness(const uint8_t *y, unsigned ystep, unsigned w, unsigned h);
void tone_start(struct tone *t, int full);
void rear_picture(struct tone *t, const uint8_t *raw, unsigned line, unsigned w, unsigned h, uint8_t *y, unsigned ystep,
                  uint8_t *uv, unsigned uvstep);
/* After a picture: 1 when the sensor is to get *e. White balance is changed in t itself. */
int tone_next(struct tone *t, struct expo *e);
/* Focus by contrast: the lens is moved through its range, then to where the detail
 * was greatest; again when the picture changes for good. `sharp`: detail relative to
 * brightness. 1 when the motor is to go to *pos (0 far to 1023 near). */
enum { F_START, F_COARSE, F_FINE, F_HOLD };
struct focus { int state, pos, best, step, to, wait, off; uint32_t top, low, ref; unsigned scans; };   /* low: least detail of the search */
int focus_next(struct focus *f, uint32_t sharp, int steady, uint32_t *pos);
/* How much fine detail the middle has, relative to the brightness (tone.mean). */
uint32_t rear_sharpness(const uint8_t *raw, unsigned line, unsigned w, unsigned h, uint32_t mean);
/* A picture of iOS's: 420f / 420v (two planes) or BGRA / 565 (one). */
struct pic { uint32_t format; unsigned w, h; uint8_t *p[2]; unsigned step[2]; };
#define PIC_420F 0x34323066u
#define PIC_420V 0x34323076u
#define PIC_BGRA 0x42475241u
#define PIC_L565 0x4c353635u
/* `x`, `y`, `w`, `h` of a 420 picture into all of another one, averaging where it gets smaller:
 * what the 4S's scaler chip does for photos. 0, or -1 when the formats are others. */
int pic_transfer(const struct pic *src, unsigned x, unsigned y, unsigned w, unsigned h, const struct pic *dst);
#endif
