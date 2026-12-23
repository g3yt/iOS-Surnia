#include "vibcore.h"

void vib_add(struct vib_plan *p, uint32_t on, uint32_t ms)
{
    if (!ms || p->n >= VIB_STEPS)
        return;
    p->step[p->n].on = on > 100u ? 100u : on;
    p->step[p->n].ms = ms > 10000u ? 10000u : ms;
    p->n++;
}

int vib_moves(const struct vib_plan *p)
{
    for (unsigned i = 0; i < p->n; i++)
        if (p->step[i].on)
            return 1;
    return 0;
}

/* The stock device tree runs the motor at 1.8 V, and at 2.8 V for short
 * pulses, which would end before it is up to speed. */
uint8_t vib_level(uint32_t strength, uint32_t ms)
{
    uint32_t top = ms <= 100u ? 28u : 18u;
    if (strength > 100u)
        strength = 100u;
    return (uint8_t)(12u + (top - 12u) * strength / 100u);
}
