/* Physical memory bookkeeping (portable). */
#ifndef SURNIA_MEMMAP_H
#define SURNIA_MEMMAP_H

#include <stdint.h>
#include "fdt.h"

#define MEMMAP_MAX_BUSY 64

/* A physical range in use: [base, base+size). */
struct busy {
    uint64_t base, size;
    const char *what;
};

struct memmap {
    struct mem_range ram[DT_MAX_RAM];
    int nram;
    struct busy busy[MEMMAP_MAX_BUSY];
    int nbusy;
    int overflow;
};

void memmap_init(struct memmap *m, const struct dt_info *dt);
void memmap_add_busy(struct memmap *m, uint64_t base, uint64_t size, const char *what);
/* 1 if [base,base+size) lies inside one RAM range. */
int memmap_in_ram(const struct memmap *m, uint64_t base, uint64_t size);
/* Index of the first busy range overlapping [base,base+size), or -1. */
int memmap_overlap(const struct memmap *m, uint64_t base, uint64_t size);
/*
 * Largest RAM range free of every busy range, with its start rounded up
 * and its end rounded down to `align` (a power of two). This is the
 * candidate [physBase, physBase+memSize) that the XNU stage will hand to
 * the kernel, which needs one contiguous block. Returns 0 if none.
 */
int memmap_largest_free(const struct memmap *m, uint64_t align, uint64_t *base, uint64_t *size);

/* Calls fn for every RAM range free of busy ranges, both ends rounded inward to align. */
void memmap_free_ranges(const struct memmap *m, uint64_t align,
                        void (*fn)(void *ctx, uint64_t base, uint64_t size), void *ctx);

#endif
