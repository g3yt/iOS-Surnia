/*
 * hidcore: what surnia_hidd makes of MSMTouch's reports, without IOKit, so
 * the host tests can run it (tests/host/test_hidcore.c).
 *
 * Touches: each report (struct mts_report) is compared with the fingers
 * already down. A finger new to its slot starts (range, touch, identity
 * and position change), one still down moves (position, when it moved),
 * one gone lifts (range, touch and identity change, touch now 0). Sensor
 * coordinates become 0..1 of the frame iOS draws: the panel shows columns
 * crop_x .. crop_x + panel_w of a disp_w-wide frame. Faint contacts at the
 * panel's side edges are grip, ignored.
 *
 * Buttons: which keys changed between two reports.
 */
#ifndef SURNIA_HIDCORE_H
#define SURNIA_HIDCORE_H

#include <stdint.h>

#include "../kext/msmfb/tsuser.h"

/* IOHIDEventTypes.h (iOS 6): digitizer event mask bits. */
#define HID_RANGE 0x01u
#define HID_TOUCH 0x02u
#define HID_POSITION 0x04u
#define HID_IDENTITY 0x20u

#define HID_SLOTS 32u
#define HID_GRIP_Z 60u /* a side-edge contact this faint or fainter is grip */

struct hid_geom {
    uint32_t disp_w, panel_w, crop_x;
};

struct hid_finger {
    uint8_t slot;
    uint8_t touching;   /* 1 while down; 0 in the event that lifts it */
    uint8_t started;    /* first event of this touch */
    uint32_t mask;      /* HID_* bits that changed */
    float x, y;         /* 0..1 of the frame */
    float pressure;     /* 0..1 */
    float radius;       /* major radius, a fraction of the panel */
    uint32_t moves;     /* position changes so far (for the log) */
};

struct hid_state {
    struct {
        uint8_t down;
        float x, y;
        uint32_t moves;
    } slot[HID_SLOTS];
};

/* The fingers to send for report r (at most HID_SLOTS, in out[]): fingers
 * down, in report order, then those that lifted, by slot. *hand_mask gets
 * the union of their masks and *touching whether any is down. Returns the
 * number of fingers; 0 when the report changes nothing. */
unsigned hid_touches(struct hid_state *st, const struct hid_geom *g, const struct mts_report *r,
                     struct hid_finger out[HID_SLOTS], uint32_t *hand_mask, int *touching);

/* Sensor x, y (0..max) as 0..1 of the frame. */
void hid_map(const struct hid_geom *g, uint32_t x, uint32_t y, uint32_t max_x, uint32_t max_y, float *fx,
             float *fy);

/* Whether a contact is grip at the panel's side edge. */
int hid_is_grip(const struct mts_report *r, const struct mts_contact *c);

#endif
