/* Register windows shared by the kext's drivers (iomap.c). */
#ifndef MSMFB_IOMAP_H
#define MSMFB_IOMAP_H

#include <stdint.h>

/* Maps every fixed window; 0 on success. Called once, from kmod_start. */
int iomap_init(void);

/* 32-bit register access by physical address (io.h maps readl/writel here). */
uint32_t msm_readl(uint32_t phys);
void msm_writel(uint32_t v, uint32_t phys);
uint16_t msm_readw(uint32_t phys);
uint8_t msm_readb(uint32_t phys);
void msm_writew(uint16_t v, uint32_t phys);
void msm_writeb(uint8_t v, uint32_t phys);

/* Virtual address of a writable register, for tight PIO loops. */
volatile uint32_t *iomap_va(uint32_t phys);

#endif
