/* See tempcore.h. The arithmetic of Motorola's kernel (msm8974-tsens.c, tsens_calib_8916_sensors). */
#include "tempcore.h"

int temp_cal(uint32_t f0, uint32_t f1, uint32_t f2, struct temp_cal *c)
{
    const int mode = (int)(f2 >> 29);
    const uint32_t base0 = f0 & 0x7fu, base1 = f1 >> 25;
    const uint32_t p1[5] = { f0 >> 7 & 0x1fu, f0 >> 17 & 0x1fu, f0 >> 27 & 0x1fu, f1 >> 5 & 0x1fu, f1 >> 15 & 0x1fu };
    const uint32_t p2[5] = { f0 >> 12 & 0x1fu, f0 >> 22 & 0x1fu, f1 & 0x1fu, f1 >> 10 & 0x1fu, f1 >> 20 & 0x1fu };
    for (int i = 0; i < 5; i++) {
        int32_t at30 = 500, slope = 3200;
        if (mode == 2 || mode == 3)
            at30 = (int32_t)((base0 + p1[i]) << 3);
        if (mode == 3)
            slope = ((int32_t)((base1 + p2[i]) << 3) - at30) * 1000 / 90;       /* 30 and 120 degrees */
        c->slope[i] = slope > 0 ? slope : 3200;
        c->offset[i] = at30 * 1000 - 30 * c->slope[i];
    }
    return mode;
}

int temp_deg(const struct temp_cal *c, unsigned s, uint32_t code)
{
    int32_t n = (int32_t)(code & 0x3ffu) * 1000 - c->offset[s], d = c->slope[s];
    return n >= 0 ? (n + d / 2) / d : (n - d / 2) / d;
}
