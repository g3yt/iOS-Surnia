/*
 * BLSP1 QUP I2C controllers, polled (qup.c). Used by the touchscreen
 * (QUP2, ts.c), the backlight (QUP1, bl.c) and, from the third kext, the
 * audio jack switch (QUP1, kext/msmio/jack.c). A transfer waits for the
 * one before it; not for use where sleeping is not allowed.
 */
#ifndef MSMFB_QUP_H
#define MSMFB_QUP_H

#include <stdint.h>

struct qup {
    const char *name;          /* for the log: "QUP2" */
    uint32_t base;             /* controller registers */
    uint32_t cmd_rcgr, cbcr;   /* its I2C core clock: RCG (CFG_RCGR follows CMD_RCGR) and branch */
    unsigned in_fifo;          /* input FIFO bytes, set by qup_open */
    uint32_t errors;           /* failed transfers, for log pacing */
    uint32_t busy;             /* a transfer is running */
};

/* Clocks on (the BLSP1 AHB vote, the core clock from 19.2 MHz XO), the
 * controller reset and its FIFO size read. The caller sets up the pins. */
int qup_open(struct qup *q);

/* One I2C message to the 7-bit address addr, ended with a STOP: a write of
 * wlen bytes from w, or (r non-null) a read of rlen bytes. 0 or -1. */
int qup_xfer(struct qup *q, uint8_t addr, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen);

/* Polls phys until (value & mask) == want, for up to us microseconds. */
int qup_poll(uint32_t phys, uint32_t mask, uint32_t want, uint32_t us);

#endif
