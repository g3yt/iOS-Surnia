/* MMIO accessors. Device-only (never built for the host tests). */
#ifndef SURNIA_IO_H
#define SURNIA_IO_H

#include <stdint.h>

static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void isb(void) { __asm__ volatile("isb" ::: "memory"); }

static inline uint32_t readl(uint32_t addr)
{
    uint32_t v = *(volatile uint32_t *)(uintptr_t)addr;
    dsb();
    return v;
}

static inline void writel(uint32_t v, uint32_t addr)
{
    dsb();
    *(volatile uint32_t *)(uintptr_t)addr = v;
    dsb();
}

#endif
