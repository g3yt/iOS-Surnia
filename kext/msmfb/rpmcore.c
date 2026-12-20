/* RPM requests over SMEM/SMD: see rpmcore.h. */
#include "rpmcore.h"

#define SMEM_INITIALIZED  0xc0u
#define SMEM_TOC          0xd0u
#define SMEM_ITEMS        512u
#define SMD_HDR_BYTES     20u
#define RPM_SERVICE_REQ   0x00716572u  /* "req" */
#define RPM_MSG_ID        0x2367736du  /* "msg#" */
#define RPM_MSG_ERR       0x00727265u  /* "err" */

const char *rpm_strerror(int rc)
{
    switch (rc) {
    case 0: return "ok";
    case RPM_ERR_NOITEM: return "SMEM item missing";
    case RPM_ERR_NOCHAN: return "no such SMD channel";
    case RPM_ERR_LAYOUT: return "unknown SMD channel layout";
    case RPM_ERR_TIMEOUT: return "timeout";
    case RPM_ERR_TOOBIG: return "packet too big";
    case RPM_ERR_REPLY: return "bad reply";
    case RPM_ERR_REFUSED: return "refused by the RPM";
    case RPM_ERR_STATE: return "channel closed by the RPM";
    default: return "?";
    }
}

int smem_item(const struct rpm_bus *b, unsigned item, uint32_t *phys, uint32_t *size)
{
    if (item >= SMEM_ITEMS || b->rd(b->smem + SMEM_INITIALIZED) != 1u)
        return RPM_ERR_NOITEM;
    uint32_t e = b->smem + SMEM_TOC + 16u * item;
    uint32_t allocated = b->rd(e), off = b->rd(e + 4u), sz = b->rd(e + 8u), aux = b->rd(e + 12u) & ~3u;
    uint32_t base = b->smem, limit = b->smem_size;
    if (aux) {
        if (aux != b->aux)
            return RPM_ERR_NOITEM;
        base = b->aux;
        limit = b->aux_size;
    }
    if (allocated != 1u || !sz || off > limit || sz > limit - off)
        return RPM_ERR_NOITEM;
    *phys = base + off;
    *size = sz;
    return 0;
}

static const struct { unsigned alloc, info, fifo; } smd_tables[] = { { 13, 14, 338 }, { 266, 138, 202 } };

int smd_find(const struct rpm_bus *b, const char *name, unsigned edge, struct smd_chan *c)
{
    for (unsigned t = 0; t < sizeof(smd_tables) / sizeof(smd_tables[0]); t++) {
        uint32_t tbl, tsz;
        if (smem_item(b, smd_tables[t].alloc, &tbl, &tsz))
            continue;
        for (uint32_t e = tbl; e + 32u <= tbl + tsz; e += 32u) {
            /* name[20] as five words: compare byte by byte, NUL-terminated. */
            int match = 1;
            for (unsigned i = 0; i < 20u && match; i++) {
                uint8_t ch = (uint8_t)(b->rd(e + (i & ~3u)) >> (8u * (i & 3u)));
                match = ch == (uint8_t)name[i];
                if (match && !ch)
                    break;
                if (i == 19u)
                    match = 0; /* unterminated */
            }
            if (!match || (b->rd(e + 24u) & 0xffu) != edge)
                continue;
            uint32_t cid = b->rd(e + 20u), info, isz, fifo, fsz;
            if (smem_item(b, smd_tables[t].info + cid, &info, &isz) ||
                smem_item(b, smd_tables[t].fifo + cid, &fifo, &fsz))
                return RPM_ERR_NOITEM;
            if (isz != 40u && isz != 88u)
                return RPM_ERR_LAYOUT;
            uint32_t half = fsz / 2u;
            if (half < 64u || (half & (half - 1u)) || (fifo & 3u))
                return RPM_ERR_LAYOUT;
            c->word = isz == 88u;
            c->tx_info = info;
            c->rx_info = info + isz / 2u;
            c->tx_fifo = fifo;
            c->rx_fifo = fifo + half;
            c->fifo_size = half;
            return 0;
        }
    }
    return RPM_ERR_NOCHAN;
}

/* Byte-form side: state @0, flags @4..11 (bytes), tail @12, head @16. */
static uint32_t field_addr(const struct smd_chan *c, int rx, enum smd_field f, unsigned *shift, int *byte)
{
    uint32_t base = rx ? c->rx_info : c->tx_info;
    *shift = 0;
    *byte = 0;
    if (c->word)
        return base + 4u * (uint32_t)f;
    if (f == SMD_STATE)
        return base;
    if (f == SMD_TAIL)
        return base + 12u;
    if (f == SMD_HEAD)
        return base + 16u;
    uint32_t off = 4u + (uint32_t)(f - SMD_FDSR);
    *shift = 8u * (off & 3u);
    *byte = 1;
    return base + (off & ~3u);
}

uint32_t smd_get(const struct rpm_bus *b, const struct smd_chan *c, int rx, enum smd_field f)
{
    unsigned shift;
    int byte;
    uint32_t a = field_addr(c, rx, f, &shift, &byte);
    uint32_t v = b->rd(a);
    return byte ? (v >> shift) & 0xffu : v;
}

void smd_set(const struct rpm_bus *b, const struct smd_chan *c, int rx, enum smd_field f, uint32_t v)
{
    unsigned shift;
    int byte;
    uint32_t a = field_addr(c, rx, f, &shift, &byte);
    if (byte) /* the other bytes of the word are flags only this side writes */
        v = (b->rd(a) & ~(0xffu << shift)) | ((v & 0xffu) << shift);
    b->wr(a, v);
}

static void set_state(const struct rpm_bus *b, const struct smd_chan *c, enum smd_state s)
{
    uint32_t up = s == SMD_OPENED;
    smd_set(b, c, 0, SMD_FDSR, up);
    smd_set(b, c, 0, SMD_FCTS, up);
    smd_set(b, c, 0, SMD_FCD, up);
    smd_set(b, c, 0, SMD_STATE, (uint32_t)s);
    smd_set(b, c, 0, SMD_FSTATE, 1);
    b->ring();
}

static int wait_remote(const struct rpm_bus *b, const struct smd_chan *c, int opened_only, unsigned timeout_ms)
{
    for (unsigned t = 0;; t++) {
        uint32_t s = smd_get(b, c, 1, SMD_STATE);
        if (s == SMD_OPENED || (!opened_only && s == SMD_OPENING))
            return 0;
        if (t >= timeout_ms)
            return RPM_ERR_TIMEOUT;
        b->sleep_ms(1);
    }
}

int smd_open(const struct rpm_bus *b, const struct smd_chan *c, unsigned timeout_ms)
{
    /* Our side back to a clean CLOSED: empty FIFOs both ways, no flags. */
    for (enum smd_field f = SMD_FDSR; f <= SMD_FBLOCKREADINTR; f++)
        smd_set(b, c, 0, f, 0);
    smd_set(b, c, 0, SMD_FBLOCKREADINTR, 1); /* we poll: no interrupt per packet */
    smd_set(b, c, 0, SMD_HEAD, 0);
    smd_set(b, c, 1, SMD_TAIL, 0);
    smd_set(b, c, 0, SMD_STATE, SMD_CLOSED);
    smd_set(b, c, 0, SMD_FSTATE, 1);
    b->ring();

    set_state(b, c, SMD_OPENING);
    int rc = wait_remote(b, c, 0, timeout_ms);
    if (rc)
        return rc;
    set_state(b, c, SMD_OPENED);
    return wait_remote(b, c, 1, timeout_ms);
}

static int remote_down(const struct rpm_bus *b, const struct smd_chan *c)
{
    uint32_t s = smd_get(b, c, 1, SMD_STATE);
    return s != SMD_OPENED && s != SMD_OPENING;
}

static uint32_t fifo_write(const struct rpm_bus *b, const struct smd_chan *c, uint32_t head, const uint32_t *w,
                           uint32_t words)
{
    for (uint32_t i = 0; i < words; i++) {
        b->wr(c->tx_fifo + head, w[i]);
        head = (head + 4u) & (c->fifo_size - 1u);
    }
    return head;
}

int smd_send(const struct rpm_bus *b, const struct smd_chan *c, const uint32_t *data, uint32_t len)
{
    uint32_t mask = c->fifo_size - 1u, need = SMD_HDR_BYTES + len;
    if ((len & 3u) || need >= c->fifo_size)
        return RPM_ERR_TOOBIG;
    if (remote_down(b, c))
        return RPM_ERR_STATE;
    uint32_t head = smd_get(b, c, 0, SMD_HEAD) & mask;
    for (unsigned t = 0;; t++) {
        uint32_t used = (head - smd_get(b, c, 0, SMD_TAIL)) & mask;
        if (c->fifo_size - 1u - used >= need)
            break;
        if (t >= 100u)
            return RPM_ERR_TIMEOUT;
        b->sleep_ms(1);
    }
    const uint32_t hdr[5] = { len, 0, 0, 0, 0 };
    smd_set(b, c, 0, SMD_FTAIL, 0);
    head = fifo_write(b, c, head, hdr, 5);
    head = fifo_write(b, c, head, data, len / 4u);
    smd_set(b, c, 0, SMD_HEAD, head);
    smd_set(b, c, 0, SMD_FHEAD, 1);
    b->ring();
    return 0;
}

int smd_recv(const struct rpm_bus *b, const struct smd_chan *c, uint32_t *buf, uint32_t max, unsigned timeout_ms)
{
    uint32_t mask = c->fifo_size - 1u, tail = smd_get(b, c, 1, SMD_TAIL) & mask, avail = 0, len = 0;
    for (unsigned t = 0;; t++) {
        avail = (smd_get(b, c, 1, SMD_HEAD) - tail) & mask;
        if (avail >= SMD_HDR_BYTES) {
            len = b->rd(c->rx_fifo + tail);
            if (len > c->fifo_size - SMD_HDR_BYTES)
                return RPM_ERR_REPLY;
            if (avail >= SMD_HDR_BYTES + len)
                break;
        }
        if (remote_down(b, c))
            return RPM_ERR_STATE;
        if (t >= timeout_ms)
            return RPM_ERR_TIMEOUT;
        b->sleep_ms(1);
    }
    smd_set(b, c, 1, SMD_FHEAD, 0);
    uint32_t at = (tail + SMD_HDR_BYTES) & mask;
    for (uint32_t i = 0; i < (len + 3u) / 4u; i++) {
        uint32_t w = b->rd(c->rx_fifo + at);
        if (4u * i < max)
            buf[i] = w;
        at = (at + 4u) & mask;
    }
    smd_set(b, c, 1, SMD_TAIL, (tail + SMD_HDR_BYTES + ((len + 3u) & ~3u)) & mask);
    smd_set(b, c, 1, SMD_FTAIL, 1);
    b->ring();
    return len > max ? RPM_ERR_TOOBIG : (int)len;
}

uint32_t rpm_build(uint32_t *out, uint32_t msg_id, uint32_t set, uint32_t type, uint32_t id, const uint32_t (*kv)[2],
                   unsigned n)
{
    uint32_t w = 7u;
    for (unsigned i = 0; i < n; i++) {
        /* "bw" (bus bandwidth, bytes/s) is 64-bit: the value, then 0 */
        uint32_t len = kv[i][0] == RPM_KEY_BW ? 8u : 4u;
        out[w++] = kv[i][0];
        out[w++] = len;
        out[w++] = kv[i][1];
        if (len == 8u)
            out[w++] = 0;
    }
    out[0] = RPM_SERVICE_REQ;
    out[1] = 4u * w - 8u;
    out[2] = msg_id;
    out[3] = set;
    out[4] = type;
    out[5] = id;
    out[6] = 4u * w - 28u;
    return 4u * w;
}

int rpm_reply(const uint32_t *pkt, uint32_t len, uint32_t msg_id)
{
    if (len < 8u || (len & 3u) || pkt[0] != RPM_SERVICE_REQ || pkt[1] > len - 8u)
        return RPM_ERR_REPLY;
    uint32_t end = 2u + pkt[1] / 4u, i = 2u;
    int acked = 0, refused = 0;
    while (i + 2u <= end) {
        uint32_t type = pkt[i], mlen = pkt[i + 1], words = (mlen + 3u) / 4u;
        if (words > end - i - 2u)
            return RPM_ERR_REPLY;
        if (type == RPM_MSG_ID && mlen >= 4u)
            acked = pkt[i + 2] == msg_id;
        else if (type == RPM_MSG_ERR)
            refused = 1;
        i += 2u + words;
    }
    if (!acked)
        return RPM_ERR_REPLY;
    return refused ? RPM_ERR_REFUSED : 0;
}

int rpm_request(const struct rpm_bus *b, const struct smd_chan *c, uint32_t msg_id, uint32_t set, uint32_t type,
                uint32_t id, const uint32_t (*kv)[2], unsigned n)
{
    uint32_t req[RPM_REQ_WORDS(4)], reply[32];
    if (n > 4u)
        return RPM_ERR_TOOBIG;
    int rc = smd_send(b, c, req, rpm_build(req, msg_id, set, type, id, kv, n));
    if (rc)
        return rc;
    /* Replies arrive in order; skip any left from an earlier, timed-out request. */
    for (int tries = 0; tries < 4; tries++) {
        rc = smd_recv(b, c, reply, sizeof(reply), 200);
        if (rc < 0)
            return rc;
        rc = rpm_reply(reply, (uint32_t)rc, msg_id);
        if (rc != RPM_ERR_REPLY)
            return rc;
    }
    return RPM_ERR_REPLY;
}
