/* Synaptics RMI4 protocol parsing (see tscore.h). No hardware access. */
#include "tscore.h"

int rmi_pdt_entry(const uint8_t e[RMI_PDT_ENTRY_SIZE], uint8_t page, struct rmi_fn *f)
{
    if (e[5] == 0x00u || e[5] == 0xFFu)
        return 0;
    uint16_t p = (uint16_t)(page << 8);
    f->query = p | e[0];
    f->command = p | e[1];
    f->control = p | e[2];
    f->data = p | e[3];
    f->irqs = e[4] & 0x7u;
    f->version = (e[4] >> 5) & 0x3u;
    f->fn = e[5];
    f->irq_first = 0;
    return 1;
}

int rmi_desc_presence(const uint8_t *p, unsigned len, struct rmi_desc *d)
{
    unsigned first;
    d->n = 0;
    if (len < 2)
        return -1;
    if (p[0] == 0) {
        if (len < 4)
            return -1;
        d->struct_size = (uint16_t)(p[1] | p[2] << 8);
        first = 3;
    } else {
        d->struct_size = p[0];
        first = 1;
    }
    for (unsigned i = first; i < len; i++)
        for (unsigned b = 0; b < 8; b++)
            if (p[i] & (1u << b)) {
                unsigned reg = (i - first) * 8 + b;
                if (d->n == RMI_DESC_REGS || reg > 0xFFu)
                    return -1;
                d->r[d->n].reg = (uint8_t)reg;
                d->r[d->n].size = 0;
                d->r[d->n].subpackets = 0;
                d->n++;
            }
    return 0;
}

int rmi_desc_structure(const uint8_t *s, unsigned len, struct rmi_desc *d)
{
    unsigned o = 0;
    for (unsigned i = 0; i < d->n; i++) {
        if (o >= len)
            return -1;
        uint32_t size = s[o++];
        if (size == 0) {
            if (o + 2 > len)
                return -1;
            size = (uint32_t)(s[o] | s[o + 1] << 8);
            o += 2;
            if (size == 0) {
                if (o + 4 > len)
                    return -1;
                size = (uint32_t)s[o] | (uint32_t)s[o + 1] << 8 | (uint32_t)s[o + 2] << 16 |
                       (uint32_t)s[o + 3] << 24;
                o += 4;
            }
        }
        d->r[i].size = size;
        unsigned sub = 0;
        uint8_t b;
        do {
            if (o >= len)
                return -1;
            b = s[o++];
            for (unsigned k = 0; k < 7; k++)
                sub += (b >> k) & 1u;
        } while (b & 0x80u);
        d->r[i].subpackets = (uint8_t)(sub > 0xFFu ? 0xFFu : sub);
    }
    return 0;
}

int rmi_desc_index(const struct rmi_desc *d, uint8_t reg)
{
    for (unsigned i = 0; i < d->n; i++)
        if (d->r[i].reg == reg)
            return (int)i;
    return -1;
}

int rmi_desc_offset(const struct rmi_desc *d, uint8_t reg)
{
    uint32_t off = 0;
    for (unsigned i = 0; i < d->n; i++) {
        if (d->r[i].reg == reg)
            return off > 0x7FFFFFFFu ? -1 : (int)off;
        off += d->r[i].size;
    }
    return -1;
}

uint32_t rmi_desc_size(const struct rmi_desc *d, uint8_t reg)
{
    int i = rmi_desc_index(d, reg);
    return i < 0 ? 0 : d->r[i].size;
}

/* F12 object types (rmi_f12.c, Synaptics DSX): hovering (5) and cover (10)
 * objects are not touching the glass. */
static uint8_t f12_type(uint8_t t)
{
    switch (t) {
    case 0x01: case 0x06: case 0x07: case 0x0D:   /* finger, gloved, narrow, small */
        return TS_FINGER;
    case 0x02: case 0x0B:                         /* stylus, eraser */
        return TS_STYLUS;
    case 0x03: case 0x08:                         /* palm, hand edge */
        return TS_PALM;
    case 0x00: case 0x05: case 0x0A:
        return TS_NONE;
    default:
        return TS_OTHER;
    }
}

unsigned rmi_f12_contacts(const uint8_t *d1, unsigned size, struct ts_contact *out, unsigned max)
{
    unsigned n = 0;
    for (unsigned i = 0; i + 8 <= size && n < max; i += 8) {
        const uint8_t *f = d1 + i;
        uint8_t type = f12_type(f[0]);
        if (type == TS_NONE)
            continue;
        out[n].slot = (uint8_t)(i / 8);
        out[n].type = type;
        out[n].x = (uint16_t)(f[1] | f[2] << 8);
        out[n].y = (uint16_t)(f[3] | f[4] << 8);
        out[n].z = f[5];
        out[n].w = f[6] > f[7] ? f[6] : f[7];
        n++;
    }
    return n;
}

unsigned rmi_f11_size(unsigned fingers)
{
    return (fingers + 3) / 4 + 5 * fingers;
}

unsigned rmi_f11_contacts(const uint8_t *d, unsigned fingers, struct ts_contact *out, unsigned max)
{
    unsigned n = 0, status = (fingers + 3) / 4;
    for (unsigned i = 0; i < fingers && n < max; i++) {
        unsigned st = (d[i / 4] >> (2 * (i % 4))) & 3u;
        if (st != 1 && st != 2)
            continue;
        const uint8_t *f = d + status + 5 * i;
        out[n].slot = (uint8_t)i;
        out[n].type = TS_FINGER;
        out[n].x = (uint16_t)(f[0] << 4 | (f[2] & 0xFu));
        out[n].y = (uint16_t)(f[1] << 4 | f[2] >> 4);
        uint8_t wx = f[3] & 0xFu, wy = f[3] >> 4;
        out[n].w = wx > wy ? wx : wy;
        out[n].z = f[4];
        n++;
    }
    return n;
}

unsigned rmi_f11_fingers(uint8_t query1)
{
    unsigned v = query1 & 0x7u;
    return v <= 4 ? v + 1 : v == 5 ? 10 : 0;
}
