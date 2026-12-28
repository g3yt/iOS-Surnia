/* The chip's temperature sensors (TSENS, MSM8916): fuses and codes to degrees. */
#ifndef TEMPCORE_H
#define TEMPCORE_H
#include <stdint.h>
struct temp_cal { int32_t offset[5], slope[5]; };
/* The three fuse words at QFPROM 0x5c000 + 0xd0, 0xd4, 0xec. Returns the mode (0 = never calibrated). */
int temp_cal(uint32_t f0, uint32_t f1, uint32_t f2, struct temp_cal *c);
int temp_deg(const struct temp_cal *c, unsigned sensor, uint32_t code);
#endif
