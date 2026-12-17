/*
 * Host tests for hid/hidcore.c: how surnia_hidd turns MSMTouch's reports
 * into finger events (mapping into the frame iOS draws, grip, finger
 * start/move/lift and the hand's mask).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "hidcore.h"

static int checks, failures;

#define EQ(a, b)                                                                                    \
    do {                                                                                            \
        long long a_ = (long long)(a), b_ = (long long)(b);                                         \
        checks++;                                                                                   \
        if (a_ != b_) {                                                                             \
            failures++;                                                                             \
            fprintf(stderr, "%s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, a_, b_); \
        }                                                                                           \
    } while (0)

#define NEAR(a, b)                                                                                \
    do {                                                                                          \
        double a_ = (a), b_ = (b);                                                                \
        checks++;                                                                                 \
        if (fabs(a_ - b_) > 0.0005) {                                                             \
            failures++;                                                                           \
            fprintf(stderr, "%s:%d: %s = %.5f, expected %.5f\n", __FILE__, __LINE__, #a, a_, b_); \
        }                                                                                         \
    } while (0)

/* surnia: a 640-wide frame, of which the 540-column panel shows 48..587;
 * the S2316B reports 0..540 x 0..960. */
static const struct hid_geom G = { 640, 540, 48 };

static struct mts_report report(unsigned n)
{
    struct mts_report r;
    memset(&r, 0, sizeof(r));
    r.version = MTS_REPORT_VERSION;
    r.max_x = 540;
    r.max_y = 960;
    r.ready = 1;
    r.n = (uint8_t)n;
    return r;
}

static void finger(struct mts_report *r, unsigned i, unsigned slot, unsigned x, unsigned y, unsigned z)
{
    r->c[i] = (struct mts_contact){ .slot = (uint8_t)slot, .type = MTS_FINGER, .z = (uint8_t)z, .w = 4,
                                    .x = (uint16_t)x, .y = (uint16_t)y };
}

static void test_map(void)
{
    float x, y;
    hid_map(&G, 0, 0, 540, 960, &x, &y);            /* panel's left edge: frame column 48 */
    NEAR(x, 48.0 / 640);
    NEAR(y, 0);
    hid_map(&G, 540, 960, 540, 960, &x, &y);        /* right edge: column 588 */
    NEAR(x, 588.0 / 640);
    NEAR(y, 1);
    hid_map(&G, 270, 480, 540, 960, &x, &y);        /* centre of the panel: column 318 (crop 48, not 50) */
    NEAR(x, 318.0 / 640);
    NEAR(y, 0.5);
    hid_map(&G, 2000, 2000, 540, 960, &x, &y);      /* past the range: clamped */
    NEAR(x, 1);
    NEAR(y, 1);
    struct hid_geom full = { 540, 540, 0 };          /* no crop */
    hid_map(&full, 270, 0, 540, 960, &x, &y);
    NEAR(x, 0.5);
}

static void test_grip(void)
{
    struct mts_report r = report(1);
    finger(&r, 0, 0, 539, 300, 50);                  /* run 68: faint, at the right edge */
    EQ(hid_is_grip(&r, &r.c[0]), 1);
    finger(&r, 0, 0, 0, 300, 59);
    EQ(hid_is_grip(&r, &r.c[0]), 1);
    finger(&r, 0, 0, 539, 300, 60);                  /* firm enough: a tap */
    EQ(hid_is_grip(&r, &r.c[0]), 0);
    finger(&r, 0, 0, 300, 300, 45);                  /* faint but not at an edge (run 71: z 46-98 taps) */
    EQ(hid_is_grip(&r, &r.c[0]), 0);
}

static void test_tap(void)
{
    struct hid_state st;
    memset(&st, 0, sizeof(st));
    struct hid_finger f[HID_SLOTS];
    uint32_t mask;
    int touching;

    struct mts_report r = report(1);
    finger(&r, 0, 0, 270, 480, 150);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 1);
    EQ(f[0].slot, 0);
    EQ(f[0].started, 1);
    EQ(f[0].touching, 1);
    EQ(f[0].mask, HID_RANGE | HID_TOUCH | HID_IDENTITY | HID_POSITION);
    EQ(mask, HID_RANGE | HID_TOUCH | HID_IDENTITY | HID_POSITION);
    EQ(touching, 1);
    NEAR(f[0].x, 318.0 / 640);
    NEAR(f[0].pressure, 150.0 / 255);
    NEAR(f[0].radius, 5.0 / 50);

    /* The same report again: nothing to send. */
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 0);

    /* Moved: position only. */
    finger(&r, 0, 0, 300, 480, 150);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 1);
    EQ(f[0].started, 0);
    EQ(f[0].mask, HID_POSITION);
    EQ(f[0].moves, 1);
    EQ(touching, 1);

    /* Lifted: range, touch and identity end where it last was. */
    r = report(0);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 1);
    EQ(f[0].touching, 0);
    EQ(f[0].mask, HID_RANGE | HID_TOUCH | HID_IDENTITY);
    EQ(touching, 0);
    NEAR(f[0].x, (48.0 + 300) / 640);
    EQ(f[0].moves, 1);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 0);
}

/* The slider: one finger dragged left to right along the bottom. */
static void test_slide(void)
{
    struct hid_state st;
    memset(&st, 0, sizeof(st));
    struct hid_finger f[HID_SLOTS];
    uint32_t mask;
    int touching;
    struct mts_report r = report(1);
    float last = -1;
    for (unsigned x = 40; x <= 500; x += 20) {
        finger(&r, 0, 0, x, 880, 180);
        EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 1);
        EQ(f[0].started, x == 40);
        checks++;
        if (!(f[0].x > last))
            failures++, fprintf(stderr, "slide: x did not increase at sensor %u\n", x);
        last = f[0].x;
    }
    EQ(f[0].moves, 23);
    r = report(0);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 1);
    EQ(f[0].touching, 0);
}

static void test_multi(void)
{
    struct hid_state st;
    memset(&st, 0, sizeof(st));
    struct hid_finger f[HID_SLOTS];
    uint32_t mask;
    int touching;

    struct mts_report r = report(2);
    finger(&r, 0, 0, 100, 100, 150);
    finger(&r, 1, 3, 400, 700, 150);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 2);
    EQ(f[0].slot, 0);
    EQ(f[1].slot, 3);

    /* Slot 0 lifts while slot 3 stays still: slot 3 is sent unchanged (mask 0)
     * beside slot 0's lift, so the hand lists every finger it has. */
    r = report(1);
    finger(&r, 0, 3, 400, 700, 150);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 2);
    EQ(f[0].slot, 3);
    EQ(f[0].mask, 0);
    EQ(f[0].touching, 1);
    EQ(f[1].slot, 0);
    EQ(f[1].touching, 0);
    EQ(mask, HID_RANGE | HID_TOUCH | HID_IDENTITY);
    EQ(touching, 1);

    /* Grip contacts and slots out of range are left out; a duplicate slot counts once. */
    r = report(4);
    finger(&r, 0, 3, 400, 700, 150);
    finger(&r, 1, 5, 540, 200, 40);                  /* grip */
    finger(&r, 2, 40, 200, 200, 150);                /* slot past HID_SLOTS */
    finger(&r, 3, 3, 410, 700, 150);                 /* slot 3 again */
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 0);   /* nothing changed */

    /* A report without a range (touchscreen not ready) sends nothing but lifts. */
    r = report(1);
    r.max_x = r.max_y = 0;
    finger(&r, 0, 3, 400, 700, 150);
    EQ(hid_touches(&st, &G, &r, f, &mask, &touching), 1);
    EQ(f[0].touching, 0);
}

int main(void)
{
    test_map();
    test_grip();
    test_tap();
    test_slide();
    test_multi();
    printf("hidcore tests: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
