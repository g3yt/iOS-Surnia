#include "hubcore.h"

uint16_t hub_crc(const uint8_t *p, unsigned n)      /* CRC-16, polynomial 0x1021, from 0 */
{
    uint32_t c = 0;
    while (n--) {
        c ^= (uint32_t)*p++ << 8;
        for (int i = 0; i < 8; i++)
            c = (c & 0x8000u) ? (c << 1) ^ 0x1021u : c << 1;
        c &= 0xFFFFu;
    }
    return (uint16_t)c;
}

static void swap(uint8_t *p)
{
    for (unsigned i = 0; i < HUB_BODY; i += 2) {
        uint8_t t = p[i];
        p[i] = p[i + 1];
        p[i + 1] = t;
    }
}

void hub_message(uint8_t out[HUB_MSG], uint8_t type, uint8_t reg, const uint8_t *data, unsigned n)
{
    for (unsigned i = 0; i < HUB_MSG; i++)
        out[i] = 0;
    out[0] = 0xF9;
    out[1] = 0xAE;
    out[2] = type;
    out[3] = reg;
    out[4] = 0;             /* offset of the data in the register */
    out[5] = (uint8_t)n;
    for (unsigned i = 0; data && i < n && i < HUB_TX_MAX; i++)
        out[6 + i] = data[i];
    swap(out);
    uint16_t c = hub_crc(out, HUB_BODY);
    out[HUB_BODY] = (uint8_t)(c >> 8);
    out[HUB_BODY + 1] = (uint8_t)c;
}

int hub_reply(uint8_t msg[HUB_MSG])
{
    if (hub_crc(msg, HUB_BODY) != (msg[HUB_BODY] << 8 | msg[HUB_BODY + 1]))
        return -1;
    /* All zero has a good CRC too: a line that is dead, not an answer. */
    uint8_t any = 0;
    for (unsigned i = 0; i < HUB_MSG; i++)
        any |= msg[i];
    if (!any)
        return 1;
    swap(msg);
    return 0;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t status(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16; }

void hub_parse_irq(const uint8_t msg[HUB_MSG], struct hub_event *e)
{
    const uint8_t *q = msg + 3;         /* four 7-byte entries, head at 28, tail at 32 */
    e->status = status(msg);
    e->accels = 0;
    e->lux = be16(msg + 42);
    if (!(e->status & HUB_M_ACCEL))
        return;
    unsigned head = q[28] & 3u, tail = q[32] & 3u;
    while (tail != head) {
        for (int k = 0; k < 3; k++)
            e->accel[e->accels][k] = (int16_t)be16(q + 7 * tail + 2 * k);
        e->accels++;
        tail = (tail + 1u) & 3u;
    }
}

void hub_parse_wake(const uint8_t msg[HUB_MSG], struct hub_wake *w)
{
    w->status = status(msg);
    w->prox = msg[6];
    w->headset = msg[8];
}

#define SCALE_STREAK 12u

int hub_scale_add(struct hub_scale *s, const int16_t v[3])
{
    uint64_t sq = 0;
    for (int k = 0; k < 3; k++)
        sq += (uint64_t)((int64_t)v[k] * v[k]);
    /* nearest power of two of the length: the first p with length < p * sqrt(2) */
    uint32_t p = 64;
    while (p < 32768u && sq >= 2u * (uint64_t)p * p)
        p <<= 1;
    /* Only a length within 12 % of p counts: a phone at rest. */
    uint64_t len2 = sq * 100u, p2 = (uint64_t)p * p;
    if (sq < 32u * 32u || len2 < p2 * 77u || len2 > p2 * 126u) {
        s->streak = 0;
        return 0;
    }
    if (p != s->candidate) {
        s->candidate = p;
        s->streak = 0;
    }
    if (++s->streak < SCALE_STREAK || p == s->lsb)
        return 0;
    s->lsb = p;
    return 1;
}

void hub_to_ios(const struct hub_scale *s, const int16_t v[3], int32_t out[3])
{
    int32_t lsb = (int32_t)(s->lsb ? s->lsb : 1024u);
    for (int k = 0; k < 3; k++)
        out[k] = -((int32_t)v[k] * (65536 / 64) / (lsb / 64));
}
