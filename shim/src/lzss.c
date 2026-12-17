/*
 * LZSS (Okumura, 1989) in Apple's complzss parameters; see lzss.h.
 * The decoder runs in the shim; the encoder is built for the host only.
 */
#include "lzss.h"

#define LZ_N  4096
#define LZ_F  18
#define LZ_TH 2

uint32_t lzss_decode(uint8_t *dst, uint32_t dlen, const uint8_t *src, uint32_t slen)
{
    static uint8_t ring[LZ_N];
    uint32_t r = LZ_N - LZ_F, i = 0, o = 0, flags = 0;
    for (uint32_t k = 0; k < LZ_N - LZ_F; k++)
        ring[k] = ' ';
    for (uint32_t k = LZ_N - LZ_F; k < LZ_N; k++)
        ring[k] = 0;
    while (o < dlen) {
        flags >>= 1;
        if (!(flags & 0x100)) {
            if (i >= slen)
                break;
            flags = src[i++] | 0xFF00u;
        }
        if (flags & 1) {
            if (i >= slen)
                break;
            uint8_t c = src[i++];
            dst[o++] = c;
            ring[r] = c;
            r = (r + 1) & (LZ_N - 1);
        } else {
            if (i + 1 >= slen)
                break;
            uint32_t a = src[i], b = src[i + 1];
            i += 2;
            uint32_t pos = a | ((b & 0xF0u) << 4);
            uint32_t len = (b & 0x0Fu) + LZ_TH + 1;
            for (uint32_t k = 0; k < len && o < dlen; k++) {
                uint8_t c = ring[(pos + k) & (LZ_N - 1)];
                dst[o++] = c;
                ring[r] = c;
                r = (r + 1) & (LZ_N - 1);
            }
        }
    }
    return o;
}

#ifdef SHIM_HOST
/* Okumura's binary-tree match finder. */
#define LZ_NIL LZ_N

static uint8_t text_buf[LZ_N + LZ_F - 1];
static int lson[LZ_N + 1], rson[LZ_N + 257], dad[LZ_N + 1];
static int match_position, match_length;

static void init_tree(void)
{
    for (int i = LZ_N + 1; i <= LZ_N + 256; i++)
        rson[i] = LZ_NIL;
    for (int i = 0; i < LZ_N; i++)
        dad[i] = LZ_NIL;
}

static void insert_node(int r)
{
    int i, p, cmp = 1;
    const uint8_t *key = &text_buf[r];
    p = LZ_N + 1 + key[0];
    rson[r] = lson[r] = LZ_NIL;
    match_length = 0;
    for (;;) {
        if (cmp >= 0) {
            if (rson[p] != LZ_NIL) {
                p = rson[p];
            } else {
                rson[p] = r;
                dad[r] = p;
                return;
            }
        } else {
            if (lson[p] != LZ_NIL) {
                p = lson[p];
            } else {
                lson[p] = r;
                dad[r] = p;
                return;
            }
        }
        for (i = 1; i < LZ_F; i++)
            if ((cmp = key[i] - text_buf[p + i]) != 0)
                break;
        if (i > match_length) {
            match_position = p;
            if ((match_length = i) >= LZ_F)
                break;
        }
    }
    dad[r] = dad[p];
    lson[r] = lson[p];
    rson[r] = rson[p];
    dad[lson[p]] = r;
    dad[rson[p]] = r;
    if (rson[dad[p]] == p)
        rson[dad[p]] = r;
    else
        lson[dad[p]] = r;
    dad[p] = LZ_NIL;
}

static void delete_node(int p)
{
    int q;
    if (dad[p] == LZ_NIL)
        return;
    if (rson[p] == LZ_NIL) {
        q = lson[p];
    } else if (lson[p] == LZ_NIL) {
        q = rson[p];
    } else {
        q = lson[p];
        if (rson[q] != LZ_NIL) {
            do
                q = rson[q];
            while (rson[q] != LZ_NIL);
            rson[dad[q]] = lson[q];
            dad[lson[q]] = dad[q];
            lson[q] = lson[p];
            dad[lson[p]] = q;
        }
        rson[q] = rson[p];
        dad[rson[p]] = q;
    }
    dad[q] = dad[p];
    if (rson[dad[p]] == p)
        rson[dad[p]] = q;
    else
        lson[dad[p]] = q;
    dad[p] = LZ_NIL;
}

uint32_t lzss_encode(uint8_t *dst, uint32_t cap, const uint8_t *src, uint32_t slen)
{
    uint8_t code_buf[17], mask;
    int i, c, len, r, s, last_match_length, code_buf_ptr;
    uint32_t in = 0, out = 0;

#define LZ_PUT_BLOCK()                                \
    do {                                              \
        if (out + (uint32_t)code_buf_ptr > cap)       \
            return 0;                                 \
        for (i = 0; i < code_buf_ptr; i++)            \
            dst[out++] = code_buf[i];                 \
    } while (0)

    init_tree();
    code_buf[0] = 0;
    code_buf_ptr = mask = 1;
    s = 0;
    r = LZ_N - LZ_F;
    for (i = s; i < r; i++)
        text_buf[i] = ' ';
    for (i = r; i < LZ_N + LZ_F - 1; i++)
        text_buf[i] = 0;
    for (len = 0; len < LZ_F && in < slen; len++)
        text_buf[r + len] = src[in++];
    if (len == 0)
        return 0;
    for (i = 1; i <= LZ_F; i++)
        insert_node(r - i);
    insert_node(r);
    do {
        if (match_length > len)
            match_length = len;
        if (match_length <= LZ_TH) {
            match_length = 1;
            code_buf[0] |= mask;
            code_buf[code_buf_ptr++] = text_buf[r];
        } else {
            code_buf[code_buf_ptr++] = (uint8_t)match_position;
            code_buf[code_buf_ptr++] =
                (uint8_t)(((match_position >> 4) & 0xF0) | (match_length - (LZ_TH + 1)));
        }
        if ((mask = (uint8_t)(mask << 1)) == 0) {
            LZ_PUT_BLOCK();
            code_buf[0] = 0;
            code_buf_ptr = mask = 1;
        }
        last_match_length = match_length;
        for (i = 0; i < last_match_length && in < slen; i++) {
            c = src[in++];
            delete_node(s);
            text_buf[s] = (uint8_t)c;
            if (s < LZ_F - 1)
                text_buf[s + LZ_N] = (uint8_t)c;
            s = (s + 1) & (LZ_N - 1);
            r = (r + 1) & (LZ_N - 1);
            insert_node(r);
        }
        while (i++ < last_match_length) {
            delete_node(s);
            s = (s + 1) & (LZ_N - 1);
            r = (r + 1) & (LZ_N - 1);
            if (--len)
                insert_node(r);
        }
    } while (len > 0);
    if (code_buf_ptr > 1)
        LZ_PUT_BLOCK();
#undef LZ_PUT_BLOCK
    return out;
}
#endif
