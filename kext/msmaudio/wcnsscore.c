/* Wi-Fi/Bluetooth processor start, hardware-free parts: see wcnsscore.h. */
#include "wcnsscore.h"

static uint32_t g16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return g16(p) | g16(p + 2) << 16; }
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v); p16(p + 2, v >> 16); }

#define PT_LOAD        1u
#define SEG_TYPE(fl)   ((fl) >> 24 & 7u)
#define SEG_HASH       2u
#define SEG_RELOC      (1u << 27)

int wcn_plan(const uint8_t *mdt, uint32_t len, uint32_t base, uint32_t room, struct wcn_plan *p)
{
    if (len < 52 || g32(mdt) != 0x464c457fu || mdt[4] != 1 || mdt[5] != 1 || g16(mdt + 42) != 32)
        return WCN_EFORMAT;
    uint32_t phoff = g32(mdt + 28), n = g16(mdt + 44), hash = 0, hdrs = 0, lo = ~0u, hi = 0, reloc = 0;
    if (!n || phoff > len || n * 32u > len - phoff)
        return WCN_EFORMAT;
    p->n = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *h = mdt + phoff + 32u * i;
        uint32_t type = g32(h), pa = g32(h + 12), fs = g32(h + 16), ms = g32(h + 20), fl = g32(h + 24);
        if (!i)
            hdrs = fs;
        if (SEG_TYPE(fl) == SEG_HASH) {
            hash = fs;
            continue;
        }
        if (type != PT_LOAD || !ms)
            continue;
        if (fs > ms || pa + ms < pa)
            return WCN_EFORMAT;
        if (p->n == WCN_MAX_SEGS)
            return WCN_EMANY;
        p->seg[p->n++] = (struct wcn_seg){ i, pa, fs, ms };
        reloc |= fl & SEG_RELOC;
        lo = pa < lo ? pa : lo;
        hi = pa + ms > hi ? pa + ms : hi;
    }
    if (!p->n)
        return WCN_EFORMAT;
    /* Split images carry the hash segment right behind the headers. */
    if (!hash || hdrs > len || hash != len - hdrs)
        return WCN_EHASH;
    p->lo = lo;
    p->size = hi - lo;
    if (p->size > room || (!reloc && lo != base))
        return WCN_EROOM;
    for (unsigned i = 0; i < p->n; i++)
        p->seg[i].phys += base - lo;
    p->entry = g32(mdt + 24) - lo + base;
    return p->entry - base < p->size ? 0 : WCN_EFORMAT;
}

#define PMU_XO_MODE     (3u << 1)
#define PMU_XO_CFG      (1u << 3)
#define PMU_XO_EN       (1u << 4)
#define PMU_BUS_MUX_TOP (1u << 5)
#define PMU_XO_CFG_STS  (1u << 6)
#define PMU_RESET       (1u << 7)
#define PMU_RESET_STS   (1u << 8)
#define SPARE_NV_DLND   (1u << 25)

static int pmu_wait(const struct wcn_bus *b, uint32_t busy, unsigned timeout_ms)
{
    for (unsigned t = 0; b->rd(WCN_PMU_CFG) & busy; t++) {
        if (t >= timeout_ms)
            return WCN_ETIMEOUT;
        b->sleep_ms(1);
    }
    return 0;
}

int wcn_iris(const struct wcn_bus *b, unsigned timeout_ms)
{
    int rc;
    b->wr(WCN_SPARE, b->rd(WCN_SPARE) | SPARE_NV_DLND);   /* the calibration file will be sent */
    b->wr(WCN_PMU_CFG, 0);
    uint32_t v = PMU_BUS_MUX_TOP | PMU_XO_EN;             /* XO_MODE 0: 19.2 MHz */
    b->wr(WCN_PMU_CFG, v);
    v &= ~PMU_XO_MODE;
    b->wr(WCN_PMU_CFG, v);
    b->wr(WCN_PMU_CFG, v | PMU_RESET);
    if ((rc = pmu_wait(b, PMU_RESET_STS, timeout_ms)))
        return rc;
    b->wr(WCN_PMU_CFG, v);
    b->wr(WCN_PMU_CFG, v | PMU_XO_CFG);
    if ((rc = pmu_wait(b, PMU_XO_CFG_STS, timeout_ms)))
        return rc;
    b->wr(WCN_PMU_CFG, v & ~PMU_BUS_MUX_TOP);
    b->sleep_ms(20);
    return 0;
}

uint32_t wcn_version_req(uint8_t *out)
{
    p32(out, WCN_VERSION_REQ);
    p32(out + 4, 8);
    return 8;
}

uint32_t wcn_nv_req(uint8_t *out, const uint8_t *nv, uint32_t len, uint32_t seq)
{
    if (seq > 0xffffu || seq * WCN_NV_FRAG >= len)
        return 0;
    uint32_t off = seq * WCN_NV_FRAG, n = len - off, last = n <= WCN_NV_FRAG;
    if (!last)
        n = WCN_NV_FRAG;
    p32(out, WCN_NV_REQ);
    p32(out + 4, 16 + n);
    p16(out + 8, seq);
    p16(out + 10, last);
    p32(out + 12, n);
    for (uint32_t i = 0; i < n; i++)
        out[16 + i] = nv[off + i];
    return 16 + n;
}

int wcn_parse(const uint8_t *pkt, uint32_t len, struct wcn_event *e)
{
    if (len < 8)
        return WCN_EFORMAT;
    *e = (struct wcn_event){ .type = g32(pkt) };
    if (e->type == WCN_VERSION_RESP) {
        if (len != 12)
            return WCN_EFORMAT;
        for (int i = 0; i < 4; i++)
            e->version[i] = pkt[8 + i];
    } else if (e->type == WCN_NV_RESP) {
        if (len != 9)
            return WCN_EFORMAT;
        e->status = pkt[8];
    }
    return 0;
}
