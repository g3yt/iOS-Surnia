/*
 * Motorola's sensor hub (an STM32L0 running Motorola's firmware, "stm,stml0xx"
 * in the stock device tree), its message format: no hardware access here, so
 * tests/host/test_hubcore.c runs it on the Mac. From Motorola's own driver
 * (drivers/misc/stml0xx, GPL).
 */
#ifndef HUBCORE_H
#define HUBCORE_H

#include <stdint.h>

#define HUB_MSG      96u     /* every transfer, either way */
#define HUB_BODY     94u     /* all but the CRC */
#define HUB_TX_MAX   88u     /* register bytes one write message holds */

enum { HUB_READ_REG = 1, HUB_WRITE_REG = 2, HUB_READ_IRQ = 3, HUB_READ_WAKE = 4 };

/* registers */
#define HUB_REV_ID          0x01u
#define HUB_LOWPOWER        0x03u
#define HUB_INIT_COMPLETE   0x04u
#define HUB_ACCEL_RATE      0x16u   /* 1 byte, ms */
#define HUB_NONWAKE_CONFIG  0x1Au   /* 3 bytes, low first */
#define HUB_WAKE_CONFIG     0x1Bu
#define HUB_HEADSET_HW_VER  0x2Bu
#define HUB_HEADSET_CONTROL 0x2Cu
#define HUB_HEADSET_SETTINGS 0x2Eu
#define HUB_PROX_SETTINGS   0x33u
#define HUB_ALS_RATE        0x6Fu   /* 2 bytes, high first, ms */

/* HUB_NONWAKE_CONFIG and the status of HUB_READ_IRQ */
#define HUB_M_ACCEL         0x000001u
#define HUB_M_ALS           0x000020u
/* HUB_WAKE_CONFIG and the status of HUB_READ_WAKE */
#define HUB_M_PROX          0x000002u
#define HUB_M_HEADSET       0x000020u
#define HUB_M_INIT_COMPLETE 0x000040u
#define HUB_M_HUB_RESET     0x000080u

/* headset state bits */
#define HUB_HS_DETECTED     0x02u
#define HUB_HS_BUTTONS      0x3Cu

uint16_t hub_crc(const uint8_t *p, unsigned n);

/* Builds a message; data (n <= HUB_TX_MAX bytes) for writes, or null. */
void hub_message(uint8_t out[HUB_MSG], uint8_t type, uint8_t reg, const uint8_t *data, unsigned n);

/* Checks a reply's CRC and puts its bytes in order in place. 0 or -1. */
int hub_reply(uint8_t msg[HUB_MSG]);

struct hub_event {
    uint32_t status;
    unsigned accels;             /* samples in accel[], oldest first */
    int16_t accel[4][3];
    uint16_t lux;                /* with HUB_M_ALS */
};
void hub_parse_irq(const uint8_t msg[HUB_MSG], struct hub_event *e);

struct hub_wake {
    uint32_t status;
    uint8_t prox;                /* with HUB_M_PROX: 0 nothing near, else near */
    uint8_t headset;             /* with HUB_M_HEADSET */
};
void hub_parse_wake(const uint8_t msg[HUB_MSG], struct hub_wake *w);

/*
 * The accelerometer's raw units per g are not in the kernel source (they are
 * in Android's closed library), but they are a power of two, and a phone at
 * rest measures 1 g: the power of two nearest the vector's length, once many
 * samples in a row agree.
 */
struct hub_scale {
    uint32_t lsb;                /* units per g; 0 until known */
    uint32_t candidate, streak;
};
int hub_scale_add(struct hub_scale *s, const int16_t v[3]);     /* 1 when lsb changed */

/* A sample as iOS wants it: g in 16.16 fixed point, iOS's axes (Android's negated). */
void hub_to_ios(const struct hub_scale *s, const int16_t v[3], int32_t out[3]);

#endif
