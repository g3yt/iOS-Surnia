/* A vibration as a list of steps, and the voltage for each: no kernel calls (tests/host/test_vibcore.c). */
#ifndef VIBCORE_H
#define VIBCORE_H

#include <stdint.h>

#define VIB_STEPS 32u

struct vib_step { uint32_t on, ms; };       /* on: strength 1..100, 0 = pause */
struct vib_plan {
    struct vib_step step[VIB_STEPS];
    unsigned n;
    int repeat;
};

/* Adds a step; steps of no length are left out, long ones cut to 10 s. */
void vib_add(struct vib_plan *p, uint32_t on, uint32_t ms);
/* 1 when the plan moves the motor at all. */
int vib_moves(const struct vib_plan *p);
/* The motor's supply in units of 100 mV, 12..31 (PM8916 VIB_DRV). */
uint8_t vib_level(uint32_t strength, uint32_t ms);

#endif
