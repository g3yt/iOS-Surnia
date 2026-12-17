/*
 * A temporary identity mapping with the D-cache on, for the shim's bulk work
 * (decoding the 530 MiB root filesystem: LZMA updates a probability for every
 * coded bit, and uncached that is a DRAM round trip each). The shim otherwise
 * runs with the MMU and D-cache off, as the kernel's entry wants them.
 *
 * One short-descriptor L1 table of 1 MiB sections, VA = PA:
 *   - RAM sections clear of the device tree's reserved ranges: normal memory,
 *     write-back write-allocate;
 *   - the "uncached" ranges given (the framebuffer the MDP scans out, the
 *     persistent log that must survive a warm reset): normal non-cacheable;
 *   - RAM sections wholly inside reserved ranges (modem, TrustZone, ...):
 *     no mapping at all, so not even a speculative access reaches them;
 *   - RAM sections only partly reserved, and everything outside RAM (MMIO):
 *     device memory, never accessed speculatively.
 */
#ifndef SURNIA_MMU_H
#define SURNIA_MMU_H

#include <stdint.h>
#include "fdt.h"

#define MMU_SEC_WB   0x00001C0Eu  /* section, TEX 001 C B (WB-WA), AP 11 */
#define MMU_SEC_NC   0x00001C02u  /* section, TEX 001 (normal non-cacheable), AP 11 */
#define MMU_SEC_DEV  0x00000C16u  /* section, B (shareable device), XN, AP 11 */
#define MMU_SEC_NONE 0u

struct mmu_range {
    uint32_t base, size;
};

/* Fill l1[4096]. Returns the number of write-back sections. */
uint32_t mmu_build(uint32_t *l1, const struct dt_info *dt, const struct mmu_range *uncached, int nuncached);

#ifndef SHIM_HOST
/* start.S. mmu_on: TTBR0 = l1 (16 KiB aligned), TTBCR 0, all domains manager, M|C on. */
void mmu_on(const uint32_t *l1);
/* Clean and invalidate the D-cache, then M|C off, TLB/I-cache/branch predictor invalidated. */
void mmu_off(void);
#endif

#endif
