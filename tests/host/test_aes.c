/*
 * Host tests for kext/msmfb/aes.c: FIPS-197 appendix C and SP 800-38A
 * F.2 known answers (checked against openssl), CBC chaining across calls,
 * in-place operation, round trips, and the stand-in UID derivation.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aes.h"

static int fails, checks;
#define CHECK(c)                                                          \
    do {                                                                  \
        checks++;                                                         \
        if (!(c)) {                                                       \
            fails++;                                                      \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
        }                                                                 \
    } while (0)

static size_t unhex(const char *h, uint8_t *out)
{
    size_t n = 0;
    for (; h[0] && h[1]; h += 2) {
        unsigned v;
        sscanf(h, "%2x", &v);
        out[n++] = (uint8_t)v;
    }
    return n;
}

static int eq_hex(const uint8_t *b, size_t n, const char *h)
{
    uint8_t e[256];
    return unhex(h, e) == n && memcmp(b, e, n) == 0;
}

static void test_fips197(void)
{
    static const struct { unsigned bits; const char *key, *ct; } v[] = {
        { 128, "000102030405060708090a0b0c0d0e0f", "69c4e0d86a7b0430d8cdb78070b4c55a" },
        { 192, "000102030405060708090a0b0c0d0e0f1011121314151617", "dda97ca4864cdfe06eaf70a0ec0d7191" },
        { 256, "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",
          "8ea2b7ca516745bfeafc49904b496089" },
    };
    uint8_t pt[16], key[32], out[16];
    unhex("00112233445566778899aabbccddeeff", pt);
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct aes_key e, d;
        unhex(v[i].key, key);
        CHECK(aes_set_encrypt_key(&e, key, v[i].bits) == 0);
        CHECK(e.rounds == (int)v[i].bits / 32 + 6);
        aes_encrypt_block(&e, pt, out);
        CHECK(eq_hex(out, 16, v[i].ct));
        CHECK(aes_set_decrypt_key(&d, key, v[i].bits) == 0);
        aes_decrypt_block(&d, out, out);                 /* in place */
        CHECK(memcmp(out, pt, 16) == 0);
    }
    struct aes_key k;
    CHECK(aes_set_encrypt_key(&k, key, 0) == -1);
    CHECK(aes_set_encrypt_key(&k, key, 64) == -1);
    CHECK(aes_set_decrypt_key(&k, key, 512) == -1);
}

static const char *PT = "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
                        "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710";

static void test_cbc(void)
{
    static const struct { unsigned bits; const char *key, *ct; } v[] = {
        { 128, "2b7e151628aed2a6abf7158809cf4f3c",
          "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2"
          "73bed6b8e3c1743b7116e69e222295163ff1caa1681fac09120eca307586e1a7" },
        { 192, "8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b",
          "4f021db243bc633d7178183a9fa071e8b4d9ada9ad7dedf4e5e738763f69145a"
          "571b242012fb7ae07fa9baac3df102e008b0e27988598881d920a9e64f5615cd" },
        { 256, "603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4",
          "f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d"
          "39f23369a9d9bacfa530e26304231461b2eb05e2c39be9fcda6c19078c6a9d1b" },
    };
    uint8_t pt[64], key[32], iv0[16], iv[16], buf[64];
    unhex(PT, pt);
    unhex("000102030405060708090a0b0c0d0e0f", iv0);
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        struct aes_key e, d;
        unhex(v[i].key, key);
        aes_set_encrypt_key(&e, key, v[i].bits);
        aes_set_decrypt_key(&d, key, v[i].bits);

        memcpy(iv, iv0, 16);
        aes_cbc_encrypt(&e, iv, pt, buf, 64);
        CHECK(eq_hex(buf, 64, v[i].ct));
        CHECK(memcmp(iv, buf + 48, 16) == 0);          /* IV out = last ciphertext block */

        /* Two calls, the IV carried between them, give the same stream. */
        uint8_t two[64];
        memcpy(iv, iv0, 16);
        aes_cbc_encrypt(&e, iv, pt, two, 32);
        aes_cbc_encrypt(&e, iv, pt + 32, two + 32, 32);
        CHECK(memcmp(two, buf, 64) == 0);

        /* Decrypt in place, in two calls of uneven size. */
        memcpy(iv, iv0, 16);
        aes_cbc_decrypt(&d, iv, buf, buf, 16);
        aes_cbc_decrypt(&d, iv, buf + 16, buf + 16, 48);
        CHECK(memcmp(buf, pt, 64) == 0);
        CHECK(eq_hex(iv, 16, v[i].ct + 96));            /* last ciphertext block */

        /* Encrypt in place. */
        memcpy(buf, pt, 64);
        memcpy(iv, iv0, 16);
        aes_cbc_encrypt(&e, iv, buf, buf, 64);
        CHECK(eq_hex(buf, 64, v[i].ct));
    }
}

static void test_roundtrip(void)
{
    /* Random keys and data, all key sizes, lengths 16..4096. */
    srand(1);
    static uint8_t data[4096], ct[4096], back[4096];
    for (int t = 0; t < 60; t++) {
        unsigned bits = 128 + 64 * (unsigned)(t % 3);
        uint8_t key[32], iv0[16], iv[16];
        for (int i = 0; i < 32; i++)
            key[i] = (uint8_t)rand();
        for (int i = 0; i < 16; i++)
            iv0[i] = (uint8_t)rand();
        size_t len = 16 * (1 + (size_t)rand() % 256);
        for (size_t i = 0; i < len; i++)
            data[i] = (uint8_t)rand();
        struct aes_key e, d;
        aes_set_encrypt_key(&e, key, bits);
        aes_set_decrypt_key(&d, key, bits);
        memcpy(iv, iv0, 16);
        aes_cbc_encrypt(&e, iv, data, ct, len);
        CHECK(memcmp(ct, data, len) != 0);
        memcpy(iv, iv0, 16);
        aes_cbc_decrypt(&d, iv, ct, back, len);
        CHECK(memcmp(back, data, len) == 0);
    }
    /* Partial trailing block: left alone. */
    struct aes_key e;
    uint8_t key[16] = { 0 }, iv[16] = { 0 }, b[24];
    memset(b, 0xAA, sizeof(b));
    aes_set_encrypt_key(&e, key, 128);
    aes_cbc_encrypt(&e, iv, b, b, sizeof(b));
    CHECK(b[16] == 0xAA && b[23] == 0xAA);
}

static void test_standin_uid(void)
{
    uint8_t a[32], b[32];
    aes_standin_uid(0x0123456789ABCDEFull, a);
    /* openssl: AES-256-ECB, key "surnia: stand-in for the AES UID", of
     * efcdab8967452301 "UID" 01 00000000 and the same ending in 01. */
    CHECK(eq_hex(a, 32, "c5e728ed7c880f1a714c6b8fad37e6ca1ffa4f4beacc2353a06cf8400b6322ac"));
    aes_standin_uid(0x0123456789ABCDEFull, b);
    CHECK(memcmp(a, b, 32) == 0);                     /* stable */
    aes_standin_uid(0x0123456789ABCDEEull, b);
    CHECK(memcmp(a, b, 32) != 0);                     /* per device */
    CHECK(memcmp(a, a + 16, 16) != 0);
}

int main(void)
{
    static uint32_t tables[AES_TABLE_WORDS];
    aes_init(tables);
    test_fips197();
    test_cbc();
    test_roundtrip();
    test_standin_uid();
    printf("test_aes: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
