/*
 * What MSMTouch's user client (MSMTouchClient, kext/msmfb/tsuc.c) hands to
 * user space, shared with the HID daemon (hid/surnia_hidd.c): the latest
 * touch report and the buttons, read with IOConnectCallStructMethod
 * (selector MTS_SEL_READ, no input, this struct as output).
 *
 * Plain C with fixed-size fields: the kext and the daemon are built by
 * different compilers (arm-none-eabi-gcc, Apple clang), both armv7
 * little-endian with natural alignment.
 */
#ifndef MSMFB_TSUSER_H
#define MSMFB_TSUSER_H

#include <stdint.h>

#define MTS_SEL_READ      0u
/* 2: MTS_SEL_READ returns the reports in order, each once (16 queued),
 * and waits for the next when none is new (an interrupted wait returns the
 * latest state again) */
#define MTS_REPORT_VERSION 2u
#define MTS_MAX_CONTACTS  10u

/* buttons */
#define MTS_BTN_POWER  (1u << 0)   /* PMIC KPDPWR */
#define MTS_BTN_VOLDN  (1u << 1)   /* PMIC RESIN */
#define MTS_BTN_VOLUP  (1u << 2)   /* GPIO 107, active low */

/* contact types (tscore.h TS_*) */
#define MTS_FINGER 1u

struct mts_contact {
    uint8_t slot, type, z, w;      /* slot: the controller's finger index, stable while touching */
    uint16_t x, y;                 /* sensor units, 0 .. max_x / max_y */
};

struct mts_report {
    uint32_t version;              /* MTS_REPORT_VERSION */
    uint32_t seq;                  /* changes with every touch report and button change */
    uint16_t max_x, max_y;         /* sensor range; 0 while the touchscreen is not ready */
    uint8_t n, buttons, ready;
    uint8_t pending;               /* version 2: reports queued after this one */
    struct mts_contact c[MTS_MAX_CONTACTS];
};

#endif
