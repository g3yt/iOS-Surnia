/* ARMv7 / AArch32 CP15 accessors (device only). */
#ifndef SURNIA_ARCH_H
#define SURNIA_ARCH_H

#include <stdint.h>

#define CP15_READ(name, op1, crn, crm, op2)                                   \
    static inline uint32_t name(void)                                         \
    {                                                                         \
        uint32_t v;                                                           \
        __asm__ volatile("mrc p15, " #op1 ", %0, " #crn ", " #crm ", " #op2   \
                         : "=r"(v));                                          \
        return v;                                                             \
    }

CP15_READ(read_midr, 0, c0, c0, 0)
CP15_READ(read_mpidr, 0, c0, c0, 5)
CP15_READ(read_sctlr, 0, c1, c0, 0)
CP15_READ(read_actlr, 0, c1, c0, 1)
CP15_READ(read_dfsr, 0, c5, c0, 0)
CP15_READ(read_ifsr, 0, c5, c0, 1)
CP15_READ(read_dfar, 0, c6, c0, 0)
CP15_READ(read_ifar, 0, c6, c0, 2)
CP15_READ(read_vbar, 0, c12, c0, 0)
CP15_READ(read_cntfrq, 0, c14, c0, 0)
CP15_READ(read_id_pfr1, 0, c0, c1, 1)

static inline uint32_t read_cpsr(void)
{
    uint32_t v;
    __asm__ volatile("mrs %0, cpsr" : "=r"(v));
    return v;
}

/* Virtual counter: readable at PL1 whatever EL2 sets in CNTHCTL. */
/* Stop the EL1 physical and virtual timers LK may have left running. */
static inline void arch_timers_off(void)
{
    __asm__ volatile("mcr p15, 0, %0, c14, c2, 1\n\t"
                     "mcr p15, 0, %0, c14, c3, 1\n\t"
                     "isb" :: "r"(0u) : "memory");
}

static inline uint64_t read_cntvct(void)
{
    uint32_t lo, hi;
    __asm__ volatile("isb\n\tmrrc p15, 1, %0, %1, c14" : "=r"(lo), "=r"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

#endif
