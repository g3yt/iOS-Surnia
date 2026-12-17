#include "memmap.h"
#include "lib.h"

void memmap_init(struct memmap *m, const struct dt_info *dt)
{
    k_memset(m, 0, sizeof(*m));
    for (int i = 0; i < dt->nram && i < DT_MAX_RAM; i++) {
        if (dt->ram[i].size)
            m->ram[m->nram++] = dt->ram[i];
    }
    /*
     * LK describes surnia's 1 GiB as two 512 MiB banks (0x80000000 and
     * 0xA0000000, seen on hardware). Sort and merge touching or overlapping
     * banks so free ranges can cross the bank boundary.
     */
    for (int i = 1; i < m->nram; i++) {
        struct mem_range r = m->ram[i];
        int j = i - 1;
        for (; j >= 0 && m->ram[j].base > r.base; j--)
            m->ram[j + 1] = m->ram[j];
        m->ram[j + 1] = r;
    }
    int n = 0;
    for (int i = 0; i < m->nram; i++) {
        uint64_t end = m->ram[i].base + m->ram[i].size;
        if (n && m->ram[i].base <= m->ram[n - 1].base + m->ram[n - 1].size) {
            if (end > m->ram[n - 1].base + m->ram[n - 1].size)
                m->ram[n - 1].size = end - m->ram[n - 1].base;
        } else {
            m->ram[n++] = m->ram[i];
        }
    }
    m->nram = n;
    for (int i = 0; i < dt->nrsv; i++)
        memmap_add_busy(m, dt->rsv[i].base, dt->rsv[i].size, dt->rsv[i].label);
}

void memmap_add_busy(struct memmap *m, uint64_t base, uint64_t size, const char *what)
{
    if (!size)
        return;
    if (m->nbusy >= MEMMAP_MAX_BUSY) {
        m->overflow = 1;
        return;
    }
    m->busy[m->nbusy].base = base;
    m->busy[m->nbusy].size = size;
    m->busy[m->nbusy].what = what;
    m->nbusy++;
}

int memmap_in_ram(const struct memmap *m, uint64_t base, uint64_t size)
{
    for (int i = 0; i < m->nram; i++) {
        uint64_t rb = m->ram[i].base, re = rb + m->ram[i].size;
        if (base >= rb && base + size <= re && base + size >= base)
            return 1;
    }
    return 0;
}

int memmap_overlap(const struct memmap *m, uint64_t base, uint64_t size)
{
    for (int i = 0; i < m->nbusy; i++) {
        uint64_t bb = m->busy[i].base, be = bb + m->busy[i].size;
        if (base < be && bb < base + size)
            return i;
    }
    return -1;
}

void memmap_free_ranges(const struct memmap *m, uint64_t align,
                        void (*fn)(void *ctx, uint64_t base, uint64_t size), void *ctx)
{
    for (int r = 0; r < m->nram; r++) {
        uint64_t cur = m->ram[r].base;
        uint64_t end = m->ram[r].base + m->ram[r].size;

        while (cur < end) {
            /* Lowest busy range that intersects [cur, end). */
            uint64_t next_busy = end, busy_end = end;
            for (int i = 0; i < m->nbusy; i++) {
                uint64_t bb = m->busy[i].base, be = bb + m->busy[i].size;
                if (be <= cur || bb >= end)
                    continue;
                if (bb <= cur) {
                    /* cur is inside a busy range: jump past it. */
                    next_busy = cur;
                    busy_end = be;
                    break;
                }
                if (bb < next_busy) {
                    next_busy = bb;
                    busy_end = be;
                }
            }

            uint64_t a = (cur + align - 1) & ~(align - 1);
            uint64_t b = next_busy & ~(align - 1);
            if (b > a)
                fn(ctx, a, b - a);
            if (next_busy >= end)
                break;
            cur = busy_end > cur ? busy_end : cur + 1;
        }
    }
}

struct largest { uint64_t b, s; };

static void keep_largest(void *ctx, uint64_t base, uint64_t size)
{
    struct largest *l = ctx;
    if (size > l->s) {
        l->b = base;
        l->s = size;
    }
}

int memmap_largest_free(const struct memmap *m, uint64_t align, uint64_t *out_base, uint64_t *out_size)
{
    struct largest l = { 0, 0 };
    memmap_free_ranges(m, align, keep_largest, &l);
    *out_base = l.b;
    *out_size = l.s;
    return l.s != 0;
}
