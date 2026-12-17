/*
 * Persistent RAM log ("plog"): the no-UART log channel.
 *
 * A fixed DRAM region survives a warm reset (PS_HOLD drop with the PMIC
 * set to WARM_RESET, which is what the shim's own reboot path does), so
 * every boot can show what the previous one logged. The region holds two
 * slots; each boot writes the slot the previous boot did not use, so the
 * previous log stays intact for the whole session.
 *
 * Portable: the host tests run it on a malloc'd region.
 */
#ifndef SURNIA_PLOG_H
#define SURNIA_PLOG_H

#include <stddef.h>
#include <stdint.h>

#define PLOG_MAGIC   0x474C5053u   /* "SPLG" */
#define PLOG_VERSION 1u

#define PLOG_F_REBOOT   (1u << 0)  /* the shim rebooted on purpose */
#define PLOG_F_FAULT    (1u << 1)  /* a CPU exception was reported */
#define PLOG_F_DEADLINE (1u << 2)  /* the boot deadline expired */
#define PLOG_F_XNU      (1u << 3)  /* the shim jumped to the kernel */
#define PLOG_F_WDT_TEST (1u << 4)  /* watchdog armed on purpose and left to bite */

struct plog_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t boot_count;
    uint32_t capacity;   /* data bytes in this slot */
    uint32_t head;       /* total bytes ever written; data index = head % capacity */
    uint32_t flags;
    uint32_t reason;     /* restart reason written on a deliberate reboot */
    uint32_t magic_inv;  /* ~magic */
};

struct plog {
    volatile struct plog_hdr *cur;
    volatile uint8_t *cur_data;
    const volatile struct plog_hdr *prev;  /* NULL if no valid previous log */
    const volatile uint8_t *prev_data;
};

/* region must be 4-byte aligned; size is split into two equal slots. */
void plog_init(struct plog *p, void *region, uint32_t size);
void plog_write(struct plog *p, const char *s, size_t n);
void plog_set_flags(struct plog *p, uint32_t flags, uint32_t reason);

/* Copies the last `max` (or fewer) bytes of a log; returns bytes copied. */
uint32_t plog_tail(const volatile struct plog_hdr *h, const volatile uint8_t *data,
                   char *out, uint32_t max);

#endif
