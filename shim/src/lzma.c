/*
 * LZMA decoder (LZMA_Alone streams); see lzma.h. Written from Igor Pavlov's
 * LZMA specification (lzma-specification.txt, public domain), for a flat
 * output buffer that is also the dictionary. Runs in the shim and on the host.
 */
#include "lzma.h"

#define PROB_BITS   11
#define PROB_INIT   (1u << (PROB_BITS - 1))
#define MOVE_BITS   5
#define TOP         (1u << 24)

#define NUM_STATES      12
#define POS_BITS_MAX    4
#define LEN_LOW_BITS    3
#define LEN_MID_BITS    3
#define LEN_HIGH_BITS   8
#define END_POS_MODEL   14
#define FULL_DISTANCES  128
#define ALIGN_BITS      4
#define MATCH_MIN       2
#define LCLP_MAX        4

typedef uint16_t prob;

struct rc {
    const uint8_t *in, *end;
    uint32_t range, code;
    int overrun;
};

struct len_dec {
    prob choice, choice2;
    prob low[1 << POS_BITS_MAX][1 << LEN_LOW_BITS];
    prob mid[1 << POS_BITS_MAX][1 << LEN_MID_BITS];
    prob high[1 << LEN_HIGH_BITS];
};

struct model {
    prob literal[0x300 << LCLP_MAX];
    prob is_match[NUM_STATES << POS_BITS_MAX];
    prob is_rep[NUM_STATES], is_rep_g0[NUM_STATES], is_rep_g1[NUM_STATES], is_rep_g2[NUM_STATES];
    prob is_rep0_long[NUM_STATES << POS_BITS_MAX];
    prob pos_slot[4][1 << 6];
    prob pos[1 + FULL_DISTANCES - END_POS_MODEL];
    prob align[1 << ALIGN_BITS];
    struct len_dec len, rep_len;
};

/* 28 KiB: static, the shim has no heap. */
static struct model M;

void (*lzma_progress)(uint32_t done);

static inline void rc_norm(struct rc *r)
{
    if (r->range < TOP) {
        r->range <<= 8;
        r->code <<= 8;
        if (r->in < r->end)
            r->code |= *r->in++;
        else
            r->overrun = 1;
    }
}

static inline unsigned rc_bit(struct rc *r, prob *p)
{
    uint32_t bound = (r->range >> PROB_BITS) * *p;
    unsigned bit;
    if (r->code < bound) {
        *p = (prob)(*p + (((1u << PROB_BITS) - *p) >> MOVE_BITS));
        r->range = bound;
        bit = 0;
    } else {
        *p = (prob)(*p - (*p >> MOVE_BITS));
        r->code -= bound;
        r->range -= bound;
        bit = 1;
    }
    rc_norm(r);
    return bit;
}

static uint32_t rc_direct(struct rc *r, unsigned n)
{
    uint32_t res = 0;
    while (n--) {
        r->range >>= 1;
        r->code -= r->range;
        uint32_t t = 0u - (r->code >> 31);
        r->code += r->range & t;
        rc_norm(r);
        res = (res << 1) + (t + 1);
    }
    return res;
}

static inline unsigned tree(struct rc *r, prob *p, unsigned bits)
{
    unsigned m = 1;
    for (unsigned i = 0; i < bits; i++)
        m = (m << 1) + rc_bit(r, &p[m]);
    return m - (1u << bits);
}

static unsigned tree_rev(struct rc *r, prob *p, unsigned bits)
{
    unsigned m = 1, sym = 0;
    for (unsigned i = 0; i < bits; i++) {
        unsigned bit = rc_bit(r, &p[m]);
        m = (m << 1) + bit;
        sym |= bit << i;
    }
    return sym;
}

static unsigned len_decode(struct rc *r, struct len_dec *l, unsigned pos_state)
{
    if (!rc_bit(r, &l->choice))
        return tree(r, l->low[pos_state], LEN_LOW_BITS);
    if (!rc_bit(r, &l->choice2))
        return (1u << LEN_LOW_BITS) + tree(r, l->mid[pos_state], LEN_MID_BITS);
    return (1u << LEN_LOW_BITS) + (1u << LEN_MID_BITS) + tree(r, l->high, LEN_HIGH_BITS);
}

static uint32_t dist_decode(struct rc *r, unsigned len)
{
    unsigned ls = len < 3 ? len : 3;
    unsigned slot = tree(r, M.pos_slot[ls], 6);
    if (slot < 4)
        return slot;
    unsigned nd = (slot >> 1) - 1;
    uint32_t dist = (2u | (slot & 1u)) << nd;
    if (slot < END_POS_MODEL)
        return dist + tree_rev(r, M.pos + dist - slot, nd);
    dist += rc_direct(r, nd - ALIGN_BITS) << ALIGN_BITS;
    return dist + tree_rev(r, M.align, ALIGN_BITS);
}

static void model_init(void)
{
    prob *p = (prob *)&M;
    for (uint32_t i = 0; i < sizeof(M) / sizeof(prob); i++)
        p[i] = PROB_INIT;
}

int lzma_header(const uint8_t *src, uint32_t slen, uint64_t *size, int *known)
{
    if (slen < LZMA_HDR || src[0] >= 9 * 5 * 5)
        return LZMA_EHEADER;
    unsigned lc = src[0] % 9, lp = (src[0] / 9) % 5;
    if (lc + lp > LCLP_MAX)
        return LZMA_EHEADER;
    uint64_t s = 0;
    for (int i = 0; i < 8; i++)
        s |= (uint64_t)src[5 + i] << (8 * i);
    *known = s != ~0ull;
    *size = *known ? s : 0;
    return LZMA_OK;
}

int lzma_decode(uint8_t *dst, uint32_t dlen, const uint8_t *src, uint32_t slen, uint32_t *out)
{
    uint64_t usize;
    int known;
    *out = 0;
    int rc = lzma_header(src, slen, &usize, &known);
    if (rc)
        return rc;
    if (known && usize > dlen)
        return LZMA_EOUTPUT;
    unsigned props = src[0];
    unsigned lc = props % 9, lp = (props / 9) % 5, pb = props / 45;
    uint32_t dict = (uint32_t)src[1] | (uint32_t)src[2] << 8 | (uint32_t)src[3] << 16 | (uint32_t)src[4] << 24;
    if (dict < 4096)
        dict = 4096;
    uint32_t lim = known ? (uint32_t)usize : dlen;
    uint32_t pb_mask = (1u << pb) - 1, lp_mask = (1u << lp) - 1;

    struct rc r = { src + LZMA_HDR, src + slen, 0xFFFFFFFFu, 0, 0 };
    if (slen < LZMA_HDR + 5 || r.in[0] != 0)
        return LZMA_EDATA;
    r.in++;
    for (int i = 0; i < 4; i++)
        r.code = (r.code << 8) | *r.in++;
    if (r.code == r.range)
        return LZMA_EDATA;

    model_init();
    uint32_t pos = 0, rep0 = 0, rep1 = 0, rep2 = 0, rep3 = 0, tick = 1u << 24;
    unsigned state = 0;
    for (;;) {
        if (pos >= tick) {
            if (lzma_progress)
                lzma_progress(pos);
            tick = (pos & ~((1u << 24) - 1)) + (1u << 24);
        }
        if (known && pos == lim && r.code == 0)
            break;                               /* size reached, no end marker */
        if (r.overrun)
            return LZMA_EINPUT;
        unsigned ps = pos & pb_mask;
        if (!rc_bit(&r, &M.is_match[(state << POS_BITS_MAX) + ps])) {
            if (pos >= lim)
                return LZMA_EOUTPUT;
            unsigned prev = pos ? dst[pos - 1] : 0;
            prob *lp_ = &M.literal[0x300u * (((pos & lp_mask) << lc) + (prev >> (8 - lc)))];
            unsigned sym = 1;
            if (state >= 7) {
                unsigned mb = dst[pos - rep0 - 1];
                do {
                    unsigned mbit = (mb >> 7) & 1;
                    mb <<= 1;
                    unsigned bit = rc_bit(&r, &lp_[((1 + mbit) << 8) + sym]);
                    sym = (sym << 1) | bit;
                    if (mbit != bit)
                        break;
                } while (sym < 0x100);
            }
            while (sym < 0x100)
                sym = (sym << 1) | rc_bit(&r, &lp_[sym]);
            dst[pos++] = (uint8_t)sym;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        unsigned len;
        if (rc_bit(&r, &M.is_rep[state])) {
            if (pos >= lim || pos == 0)
                return pos == 0 ? LZMA_EDATA : LZMA_EOUTPUT;
            if (!rc_bit(&r, &M.is_rep_g0[state])) {
                if (!rc_bit(&r, &M.is_rep0_long[(state << POS_BITS_MAX) + ps])) {
                    state = state < 7 ? 9 : 11;
                    dst[pos] = dst[pos - rep0 - 1];
                    pos++;
                    continue;
                }
            } else {
                uint32_t d;
                if (!rc_bit(&r, &M.is_rep_g1[state])) {
                    d = rep1;
                } else {
                    if (!rc_bit(&r, &M.is_rep_g2[state])) {
                        d = rep2;
                    } else {
                        d = rep3;
                        rep3 = rep2;
                    }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = d;
            }
            len = len_decode(&r, &M.rep_len, ps);
            state = state < 7 ? 8 : 11;
        } else {
            rep3 = rep2;
            rep2 = rep1;
            rep1 = rep0;
            len = len_decode(&r, &M.len, ps);
            state = state < 7 ? 7 : 10;
            rep0 = dist_decode(&r, len);
            if (rep0 == 0xFFFFFFFFu) {                /* end marker */
                if (r.overrun)
                    return LZMA_EINPUT;
                if (r.code != 0 || (known && pos != lim))
                    return LZMA_EDATA;
                break;
            }
            if (pos >= lim)
                return LZMA_EOUTPUT;
            if (rep0 >= dict || rep0 >= pos)
                return LZMA_EDATA;
        }
        len += MATCH_MIN;
        if (lim - pos < len)
            return LZMA_EOUTPUT;
        uint8_t *d = dst + pos;
        const uint8_t *s = d - rep0 - 1;
        pos += len;
        while (len--)
            *d++ = *s++;
    }
    if (r.overrun)
        return LZMA_EINPUT;
    *out = pos;
    return LZMA_OK;
}

const char *lzma_strerror(int rc)
{
    switch (rc) {
    case LZMA_OK: return "ok";
    case LZMA_EHEADER: return "bad header";
    case LZMA_EDATA: return "corrupt data";
    case LZMA_EINPUT: return "input ended early";
    case LZMA_EOUTPUT: return "output too large";
    }
    return "?";
}
