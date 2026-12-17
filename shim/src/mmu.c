/* The shim's temporary identity mapping; see mmu.h. Portable (host-tested). */
#include "mmu.h"

#define SEC 0x100000ull

static int overlaps(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return a < b + bn && b < a + an;
}

/* Bytes of [s, s + SEC) covered by the reserved ranges (which may overlap each other). */
static uint64_t reserved_bytes(const struct dt_info *dt, uint64_t s)
{
    /* Walk the section in pieces, cut at every reserved range edge. */
    uint64_t covered = 0, at = s, end = s + SEC;
    while (at < end) {
        uint64_t next = end;
        int in = 0;
        for (int i = 0; i < dt->nrsv; i++) {
            uint64_t rb = dt->rsv[i].base, re = rb + dt->rsv[i].size;
            if (!dt->rsv[i].size)
                continue;
            if (rb <= at && at < re) {
                in = 1;
                if (re < next)
                    next = re;
            } else if (rb > at && rb < next) {
                next = rb;
            }
        }
        if (in)
            covered += next - at;
        at = next;
    }
    return covered;
}

static int in_ram(const struct dt_info *dt, uint64_t s)
{
    for (int i = 0; i < dt->nram; i++)
        if (dt->ram[i].base <= s && s + SEC <= dt->ram[i].base + dt->ram[i].size)
            return 1;
    return 0;
}

static int touches_ram(const struct dt_info *dt, uint64_t s)
{
    for (int i = 0; i < dt->nram; i++)
        if (overlaps(s, SEC, dt->ram[i].base, dt->ram[i].size))
            return 1;
    return 0;
}

uint32_t mmu_build(uint32_t *l1, const struct dt_info *dt, const struct mmu_range *uncached, int nuncached)
{
    uint32_t wb = 0;
    for (uint32_t i = 0; i < 4096; i++) {
        uint64_t s = (uint64_t)i << 20;
        uint32_t attr = MMU_SEC_DEV;
        int nc = 0;
        for (int k = 0; k < nuncached; k++)
            if (uncached[k].size && overlaps(s, SEC, uncached[k].base, uncached[k].size))
                nc = 1;
        if (in_ram(dt, s)) {
            uint64_t r = reserved_bytes(dt, s);
            if (nc)
                attr = MMU_SEC_NC;
            else if (r == SEC)
                attr = MMU_SEC_NONE;
            else if (r)
                attr = MMU_SEC_DEV;
            else
                attr = MMU_SEC_WB;
        } else if (touches_ram(dt, s)) {
            attr = MMU_SEC_DEV;
        }
        l1[i] = attr ? ((uint32_t)s | attr) : 0;
        if (attr == MMU_SEC_WB)
            wb++;
    }
    return wb;
}
