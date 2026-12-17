#include "plog.h"

static int slot_valid(const volatile struct plog_hdr *h, uint32_t capacity)
{
    return h->magic == PLOG_MAGIC && h->magic_inv == ~PLOG_MAGIC &&
           h->version == PLOG_VERSION && h->capacity == capacity && h->boot_count != 0;
}

void plog_init(struct plog *p, void *region, uint32_t size)
{
    uint32_t slot = (size / 2) & ~3u;
    uint32_t cap = slot - (uint32_t)sizeof(struct plog_hdr);
    volatile struct plog_hdr *a = (volatile struct plog_hdr *)region;
    volatile struct plog_hdr *b = (volatile struct plog_hdr *)((uint8_t *)region + slot);
    int va = slot_valid(a, cap), vb = slot_valid(b, cap);

    const volatile struct plog_hdr *prev = 0;
    if (va && vb)
        prev = (b->boot_count > a->boot_count) ? b : a;
    else if (va)
        prev = a;
    else if (vb)
        prev = b;

    volatile struct plog_hdr *cur = (prev == a) ? b : a;
    uint32_t count = prev ? prev->boot_count + 1 : 1;

    /* Invalidate before rewriting, so a reset mid-init never leaves a half header. */
    cur->magic = 0;
    cur->version = PLOG_VERSION;
    cur->boot_count = count;
    cur->capacity = cap;
    cur->head = 0;
    cur->flags = 0;
    cur->reason = 0;
    cur->magic_inv = ~PLOG_MAGIC;
    cur->magic = PLOG_MAGIC;

    p->cur = cur;
    p->cur_data = (volatile uint8_t *)(cur + 1);
    p->prev = prev;
    p->prev_data = prev ? (const volatile uint8_t *)(prev + 1) : 0;
}

void plog_write(struct plog *p, const char *s, size_t n)
{
    if (!p->cur)
        return;
    uint32_t cap = p->cur->capacity;
    uint32_t head = p->cur->head;
    while (n--) {
        p->cur_data[head % cap] = (uint8_t)*s++;
        head++;
    }
    p->cur->head = head;
}

void plog_set_flags(struct plog *p, uint32_t flags, uint32_t reason)
{
    if (!p->cur)
        return;
    p->cur->flags |= flags;
    if (reason)
        p->cur->reason = reason;
}

uint32_t plog_tail(const volatile struct plog_hdr *h, const volatile uint8_t *data,
                   char *out, uint32_t max)
{
    if (!h || !data || !max)
        return 0;
    uint32_t cap = h->capacity, head = h->head;
    uint32_t avail = head < cap ? head : cap;
    uint32_t n = avail < max ? avail : max;
    uint32_t start = head - n;
    for (uint32_t i = 0; i < n; i++)
        out[i] = (char)data[(start + i) % cap];
    return n;
}
