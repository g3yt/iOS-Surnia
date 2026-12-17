/*
 * AES (FIPS-197) and CBC (SP 800-38A). See aes.h.
 *
 * Words are big-endian column-major, as in the reference ("fst") code:
 * Te[x] = (2·S[x], S[x], S[x], 3·S[x]), Td[x] = (e·Si[x], 9·Si[x],
 * d·Si[x], b·Si[x]); the other three columns use the same table rotated.
 * Decryption is the equivalent inverse cipher (InvMixColumns folded into
 * the round keys).
 */
#include "aes.h"

static uint8_t S[256], Si[256];
static uint32_t *Te, *Td; /* aes_init's tables: 256 words each */
static const uint8_t rcon[10] = { 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36 };

static uint8_t xtime(uint8_t a) { return (uint8_t)((a << 1) ^ (a & 0x80 ? 0x1B : 0)); }

static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (; b; b >>= 1, a = xtime(a))
        if (b & 1)
            r ^= a;
    return r;
}

static uint8_t rotl8(uint8_t x, int n) { return (uint8_t)((x << n) | (x >> (8 - n))); }
static uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << ((32 - n) & 31)); }

void aes_init(uint32_t tables[AES_TABLE_WORDS])
{
    Te = tables;
    Td = tables + 256;
    /* p runs through the multiplicative group (generator 3), q through its
     * inverses (division by 3); S = affine(q). */
    uint8_t p = 1, q = 1;
    do {
        p = (uint8_t)(p ^ xtime(p));
        q ^= (uint8_t)(q << 1);
        q ^= (uint8_t)(q << 2);
        q ^= (uint8_t)(q << 4);
        if (q & 0x80)
            q ^= 0x09;
        S[p] = (uint8_t)(q ^ rotl8(q, 1) ^ rotl8(q, 2) ^ rotl8(q, 3) ^ rotl8(q, 4) ^ 0x63);
    } while (p != 1);
    S[0] = 0x63;
    for (int i = 0; i < 256; i++)
        Si[S[i]] = (uint8_t)i;
    for (int i = 0; i < 256; i++) {
        uint8_t s = S[i], si = Si[i];
        Te[i] = (uint32_t)gmul(s, 2) << 24 | (uint32_t)s << 16 | (uint32_t)s << 8 | gmul(s, 3);
        Td[i] = (uint32_t)gmul(si, 14) << 24 | (uint32_t)gmul(si, 9) << 16 | (uint32_t)gmul(si, 13) << 8 |
                gmul(si, 11);
    }
}

static uint32_t ld_be(const uint8_t *b)
{
    return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

static void st_be(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
}

static uint32_t sub_word(uint32_t w)
{
    return (uint32_t)S[w >> 24] << 24 | (uint32_t)S[(w >> 16) & 0xFF] << 16 | (uint32_t)S[(w >> 8) & 0xFF] << 8 |
           S[w & 0xFF];
}

int aes_set_encrypt_key(struct aes_key *k, const uint8_t *key, unsigned bits)
{
    if (bits != 128 && bits != 192 && bits != 256)
        return -1;
    int nk = (int)bits / 32, words = 4 * (nk + 7);
    k->rounds = nk + 6;
    for (int i = 0; i < nk; i++)
        k->rk[i] = ld_be(key + 4 * i);
    for (int i = nk; i < words; i++) {
        uint32_t t = k->rk[i - 1];
        if (i % nk == 0)
            t = sub_word(t << 8 | t >> 24) ^ (uint32_t)rcon[i / nk - 1] << 24;
        else if (nk > 6 && i % nk == 4)
            t = sub_word(t);
        k->rk[i] = k->rk[i - nk] ^ t;
    }
    return 0;
}

static uint32_t inv_mix(uint32_t w)
{
    /* Td applies InvMixColumns to Si[x]: undo the Si with S first. */
    return Td[S[w >> 24]] ^ ror32(Td[S[(w >> 16) & 0xFF]], 8) ^ ror32(Td[S[(w >> 8) & 0xFF]], 16) ^
           ror32(Td[S[w & 0xFF]], 24);
}

int aes_set_decrypt_key(struct aes_key *k, const uint8_t *key, unsigned bits)
{
    struct aes_key e;
    if (aes_set_encrypt_key(&e, key, bits))
        return -1;
    int r = e.rounds;
    k->rounds = r;
    for (int i = 0; i <= r; i++)
        for (int j = 0; j < 4; j++) {
            uint32_t w = e.rk[4 * (r - i) + j];
            k->rk[4 * i + j] = i == 0 || i == r ? w : inv_mix(w);
        }
    return 0;
}

#define TE(x, n) ror32(Te[(x) & 0xFF], (n))
#define TD(x, n) ror32(Td[(x) & 0xFF], (n))

void aes_encrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16])
{
    const uint32_t *rk = k->rk;
    uint32_t s0 = ld_be(in) ^ rk[0], s1 = ld_be(in + 4) ^ rk[1];
    uint32_t s2 = ld_be(in + 8) ^ rk[2], s3 = ld_be(in + 12) ^ rk[3];
    for (int r = 1; r < k->rounds; r++) {
        rk += 4;
        uint32_t t0 = TE(s0 >> 24, 0) ^ TE(s1 >> 16, 8) ^ TE(s2 >> 8, 16) ^ TE(s3, 24) ^ rk[0];
        uint32_t t1 = TE(s1 >> 24, 0) ^ TE(s2 >> 16, 8) ^ TE(s3 >> 8, 16) ^ TE(s0, 24) ^ rk[1];
        uint32_t t2 = TE(s2 >> 24, 0) ^ TE(s3 >> 16, 8) ^ TE(s0 >> 8, 16) ^ TE(s1, 24) ^ rk[2];
        uint32_t t3 = TE(s3 >> 24, 0) ^ TE(s0 >> 16, 8) ^ TE(s1 >> 8, 16) ^ TE(s2, 24) ^ rk[3];
        s0 = t0, s1 = t1, s2 = t2, s3 = t3;
    }
    rk += 4;
#define LAST(a, b, c, d) \
    ((uint32_t)S[(a) >> 24] << 24 | (uint32_t)S[((b) >> 16) & 0xFF] << 16 | (uint32_t)S[((c) >> 8) & 0xFF] << 8 | \
     S[(d) & 0xFF])
    st_be(out, LAST(s0, s1, s2, s3) ^ rk[0]);
    st_be(out + 4, LAST(s1, s2, s3, s0) ^ rk[1]);
    st_be(out + 8, LAST(s2, s3, s0, s1) ^ rk[2]);
    st_be(out + 12, LAST(s3, s0, s1, s2) ^ rk[3]);
#undef LAST
}

void aes_decrypt_block(const struct aes_key *k, const uint8_t in[16], uint8_t out[16])
{
    const uint32_t *rk = k->rk;
    uint32_t s0 = ld_be(in) ^ rk[0], s1 = ld_be(in + 4) ^ rk[1];
    uint32_t s2 = ld_be(in + 8) ^ rk[2], s3 = ld_be(in + 12) ^ rk[3];
    for (int r = 1; r < k->rounds; r++) {
        rk += 4;
        uint32_t t0 = TD(s0 >> 24, 0) ^ TD(s3 >> 16, 8) ^ TD(s2 >> 8, 16) ^ TD(s1, 24) ^ rk[0];
        uint32_t t1 = TD(s1 >> 24, 0) ^ TD(s0 >> 16, 8) ^ TD(s3 >> 8, 16) ^ TD(s2, 24) ^ rk[1];
        uint32_t t2 = TD(s2 >> 24, 0) ^ TD(s1 >> 16, 8) ^ TD(s0 >> 8, 16) ^ TD(s3, 24) ^ rk[2];
        uint32_t t3 = TD(s3 >> 24, 0) ^ TD(s2 >> 16, 8) ^ TD(s1 >> 8, 16) ^ TD(s0, 24) ^ rk[3];
        s0 = t0, s1 = t1, s2 = t2, s3 = t3;
    }
    rk += 4;
#define LAST(a, b, c, d) \
    ((uint32_t)Si[(a) >> 24] << 24 | (uint32_t)Si[((b) >> 16) & 0xFF] << 16 | \
     (uint32_t)Si[((c) >> 8) & 0xFF] << 8 | Si[(d) & 0xFF])
    st_be(out, LAST(s0, s3, s2, s1) ^ rk[0]);
    st_be(out + 4, LAST(s1, s0, s3, s2) ^ rk[1]);
    st_be(out + 8, LAST(s2, s1, s0, s3) ^ rk[2]);
    st_be(out + 12, LAST(s3, s2, s1, s0) ^ rk[3]);
#undef LAST
}

void aes_cbc_encrypt(const struct aes_key *k, uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len)
{
    for (size_t off = 0; off + AES_BLOCK <= len; off += AES_BLOCK) {
        for (int i = 0; i < 16; i++)
            iv[i] ^= in[off + i];
        aes_encrypt_block(k, iv, iv);
        for (int i = 0; i < 16; i++)
            out[off + i] = iv[i];
    }
}

void aes_cbc_decrypt(const struct aes_key *k, uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len)
{
    uint8_t c[16], p[16];
    for (size_t off = 0; off + AES_BLOCK <= len; off += AES_BLOCK) {
        for (int i = 0; i < 16; i++)
            c[i] = in[off + i];
        aes_decrypt_block(k, c, p);
        for (int i = 0; i < 16; i++) {
            out[off + i] = p[i] ^ iv[i];
            iv[i] = c[i];
        }
    }
}

void aes_standin_uid(uint64_t chip_id, uint8_t uid[32])
{
    static const uint8_t k0[33] = "surnia: stand-in for the AES UID";   /* the 32 characters */
    struct aes_key ks;
    aes_set_encrypt_key(&ks, k0, 256);
    for (int i = 0; i < 2; i++) {
        uint8_t b[16] = { 0 };
        for (int j = 0; j < 8; j++)
            b[j] = (uint8_t)(chip_id >> (8 * j));
        b[8] = 'U', b[9] = 'I', b[10] = 'D';
        b[11] = 1;                  /* derivation version */
        b[15] = (uint8_t)i;
        aes_encrypt_block(&ks, b, uid + 16 * i);
    }
    volatile uint8_t *v = (volatile uint8_t *)&ks;
    for (size_t n = sizeof(ks); n--;)
        *v++ = 0;
}
