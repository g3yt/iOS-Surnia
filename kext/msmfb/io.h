/*
 * MMIO accessors for the shim's code (shim/src/mdp.c, spmi.c) built into
 * the kernel drivers. The shim runs with the MMU identity-mapping
 * registers; the kernel does not, so physical register addresses go
 * through the windows iomap.c maps with ml_io_map. This header shadows
 * shim/include/io.h (kext/msmfb comes first on the include path).
 */
#ifndef SURNIA_IO_H
#define SURNIA_IO_H

#include <stdint.h>
#include "iomap.h"

static inline uint32_t readl(uint32_t addr) { return msm_readl(addr); }
static inline void writel(uint32_t v, uint32_t addr) { msm_writel(v, addr); }

#endif
