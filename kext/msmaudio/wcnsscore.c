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
    p->size = ((hi - lo) + 4095u) & ~4095u;     /* whole pages, or TZ's mem_setup says -2 */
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

#ifndef WCN_NO_SMD      /* the shim has no use for it */
#include "rpmcore.h"
#define SMD_HDR 20u

#define APPS_AND_WCNSS 0x00040000u       /* host0 0, host1 4 */

static int partition(const struct rpm_bus *b, uint32_t *at, uint32_t *size)
{
    uint32_t toc = b->smem + b->smem_size - 4096u;
    if (b->rd(toc) != 0x434f5424u)                                  /* "$TOC" */
        return WCN_ENOITEM;
    uint32_t n = b->rd(toc + 8u);
    for (uint32_t i = 0; i < n && i < 84u; i++) {
        uint32_t e = toc + 32u + 48u * i, off = b->rd(e), sz = b->rd(e + 4u);
        if (b->rd(e + 12u) != APPS_AND_WCNSS && b->rd(e + 12u) != 4u)
            continue;
        if ((off & 3u) || off > b->smem_size || sz > b->smem_size - off || sz < 32u)
            return WCN_EFORMAT;
        if (b->rd(b->smem + off) != 0x54525024u)                    /* "$PRT" */
            return WCN_ENOITEM;
        *at = b->smem + off;
        *size = sz;
        return 0;
    }
    return WCN_ENOITEM;
}

int wcn_item(const struct rpm_bus *b, uint32_t item, uint32_t *phys, uint32_t *size)
{
    uint32_t part, psize;
    int rc = partition(b, &part, &psize);
    if (rc)
        return rc;
    uint32_t end = b->rd(part + 12u);                               /* the first free byte */
    if (end > psize)
        return WCN_EFORMAT;
    for (uint32_t o = 32; o + 16u <= end;) {
        uint32_t w0 = b->rd(part + o), len = b->rd(part + o + 4u), pad = b->rd(part + o + 8u);
        uint32_t head = 16u + (pad >> 16), tail = pad & 0xffffu;
        if ((w0 & 0xffffu) != 0xa5a5u || (o & 3u) || head > end - o || len > end - o - head || tail > len)
            return WCN_EFORMAT;
        if (w0 >> 16 == item) {
            *phys = part + o + head;
            *size = len - tail;
            return 0;
        }
        o += head + len;
    }
    return WCN_ENOITEM;
}

static uint8_t fifo_get(const struct rpm_bus *b, uint32_t at)
{
    return (uint8_t)(b->rd(at & ~3u) >> 8u * (at & 3u));
}

/* Whole words where possible; the ends by read-modify-write (the reader does
 * not look at bytes past the head). */
static uint32_t fifo_put(const struct rpm_bus *b, const struct smd_chan *c, uint32_t head, const uint8_t *d, uint32_t n)
{
    uint32_t mask = c->fifo_size - 1u;
    while (n) {
        uint32_t at = c->tx_fifo + head, k = 4u - (at & 3u), v;
        if (k > n)
            k = n;
        v = k == 4u ? 0 : b->rd(at & ~3u);
        for (uint32_t i = 0; i < k; i++) {
            unsigned sh = 8u * ((at + i) & 3u);
            v = (v & ~(0xffu << sh)) | (uint32_t)d[i] << sh;
        }
        b->wr(at & ~3u, v);
        head = (head + k) & mask;
        d += k;
        n -= k;
    }
    return head;
}

int wcn_find(const struct rpm_bus *b, const char *name, struct smd_chan *c)
{
    uint32_t tbl, size, info, isz, fifo, fsz;
    int rc = wcn_item(b, 13, &tbl, &size);
    if (rc)
        return rc;
    for (uint32_t e = tbl; e + 32u <= tbl + size; e += 32u) {
        uint32_t i = 0;
        while (i < 20u && name[i] && fifo_get(b, e + i) == (uint8_t)name[i])
            i++;
        if (i == 20u || name[i] || fifo_get(b, e + i) || (b->rd(e + 24u) & 0xffu) != WCN_SMD_EDGE || !b->rd(e + 28u))
            continue;
        uint32_t cid = b->rd(e + 20u);
        if (cid >= 64u)
            return WCN_EFORMAT;
        if ((rc = wcn_item(b, 14u + cid, &info, &isz)) || (rc = wcn_item(b, 338u + cid, &fifo, &fsz)))
            return rc;
        uint32_t half = fsz / 2u;
        if (isz != 40u || half < 64u || (half & (half - 1u)) || (fifo & 3u) || (info & 3u))
            return WCN_EFORMAT;
        c->word = 0;
        c->tx_info = info;
        c->rx_info = info + 20u;
        c->tx_fifo = fifo;
        c->rx_fifo = fifo + half;
        c->fifo_size = half;
        return 0;
    }
    return WCN_ENOITEM;
}

int wcn_send(const struct rpm_bus *b, const struct smd_chan *c, const uint8_t *data, uint32_t len, unsigned timeout_ms)
{
    uint32_t mask = c->fifo_size - 1u, head = smd_get(b, c, 0, SMD_HEAD) & mask;
    if (len + SMD_HDR >= c->fifo_size)
        return WCN_EROOM;
    for (unsigned t = 0; mask - ((head - smd_get(b, c, 0, SMD_TAIL)) & mask) < len + SMD_HDR; t++) {
        if (t >= timeout_ms)
            return WCN_ETIMEOUT;
        b->sleep_ms(1);
    }
    uint8_t h[SMD_HDR] = { 0 };
    p32(h, len);
    head = fifo_put(b, c, head, h, SMD_HDR);
    head = fifo_put(b, c, head, data, len);
    smd_set(b, c, 0, SMD_HEAD, head);
    smd_set(b, c, 0, SMD_FHEAD, 1);
    b->ring();
    return 0;
}

int wcn_recv(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *buf, uint32_t max, unsigned timeout_ms)
{
    uint32_t mask = c->fifo_size - 1u, tail = smd_get(b, c, 1, SMD_TAIL) & mask, len = 0;
    for (unsigned t = 0;; t++) {
        uint32_t avail = (smd_get(b, c, 1, SMD_HEAD) - tail) & mask;
        if (avail >= SMD_HDR) {
            uint8_t h[4];
            for (uint32_t i = 0; i < 4u; i++)
                h[i] = fifo_get(b, c->rx_fifo + ((tail + i) & mask));
            len = g32(h);
            if (len >= c->fifo_size - SMD_HDR)
                return WCN_EFORMAT;
            if (avail >= SMD_HDR + len)
                break;
        }
        if (t >= timeout_ms)
            return WCN_ETIMEOUT;
        b->sleep_ms(1);
    }
    smd_set(b, c, 1, SMD_FHEAD, 0);
    for (uint32_t i = 0; i < len && i < max; i++)
        buf[i] = fifo_get(b, c->rx_fifo + ((tail + SMD_HDR + i) & mask));
    smd_set(b, c, 1, SMD_TAIL, (tail + SMD_HDR + len) & mask);
    smd_set(b, c, 1, SMD_FTAIL, 1);
    b->ring();
    return len > max ? WCN_EROOM : (int)len;
}
#endif
