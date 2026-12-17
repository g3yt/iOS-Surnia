/*
 * vfdecrypt KEYHEX IN OUT: decrypt an "encrcdsa" (v2) disk image such as the
 * iOS root filesystem DMG of an IPSW, given its 36-byte key (72 hex digits:
 * a 16-byte AES-128 key, then a 20-byte HMAC-SHA1 key).
 *
 * Layout (big-endian header): "encrcdsa", version 2, ..., blocksize at 0x34,
 * datasize (u64) at 0x38, dataoffset (u64) at 0x40. Chunk n (blocksize bytes
 * from dataoffset + n * blocksize) is AES-128-CBC with
 * IV = HMAC-SHA1(hmac key, BE32(n))[0..16). The output is truncated to datasize
 * and is the UDIF image inside (hdiutil reads it).
 *
 * Host tool (macOS, CommonCrypto). The IPSW and its keys are inputs; nothing
 * of Apple's is committed.
 */
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t be64(const uint8_t *p)
{
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

static int unhex(const char *s, uint8_t *out, size_t n)
{
    if (strlen(s) != n * 2)
        return -1;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1)
            return -1;
        out[i] = (uint8_t)v;
    }
    return 0;
}

int main(int argc, char **argv)
{
    uint8_t key[36], hdr[0x48];
    if (argc != 4 || unhex(argv[1], key, sizeof(key))) {
        fprintf(stderr, "usage: vfdecrypt KEYHEX(72) IN OUT\n");
        return 2;
    }
    FILE *in = fopen(argv[2], "rb");
    if (!in || fread(hdr, 1, sizeof(hdr), in) != sizeof(hdr)) {
        perror(argv[2]);
        return 2;
    }
    if (memcmp(hdr, "encrcdsa", 8) || be32(hdr + 8) != 2) {
        fprintf(stderr, "%s: not an encrcdsa v2 image\n", argv[2]);
        return 1;
    }
    uint32_t bs = be32(hdr + 0x34);
    uint64_t dsize = be64(hdr + 0x38), doff = be64(hdr + 0x40);
    if (bs == 0 || bs % 16 || bs > (1u << 20)) {
        fprintf(stderr, "bad block size %u\n", bs);
        return 1;
    }
    FILE *out = fopen(argv[3], "wb");
    if (!out) {
        perror(argv[3]);
        return 2;
    }
    uint8_t *cbuf = malloc(bs), *pbuf = malloc(bs);
    if (!cbuf || !pbuf)
        return 2;
    uint64_t done = 0;
    for (uint32_t n = 0; done < dsize; n++) {
        if (fseeko(in, (off_t)(doff + (uint64_t)n * bs), SEEK_SET) || fread(cbuf, 1, bs, in) != bs) {
            fprintf(stderr, "short read at chunk %u\n", n);
            return 1;
        }
        uint8_t nb[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
        uint8_t mac[CC_SHA1_DIGEST_LENGTH];
        CCHmac(kCCHmacAlgSHA1, key + 16, 20, nb, sizeof(nb), mac);
        size_t moved = 0;
        if (CCCrypt(kCCDecrypt, kCCAlgorithmAES128, 0, key, 16, mac, cbuf, bs, pbuf, bs, &moved) !=
                kCCSuccess || moved != bs) {
            fprintf(stderr, "AES failed at chunk %u\n", n);
            return 1;
        }
        uint64_t take = dsize - done < bs ? dsize - done : bs;
        if (fwrite(pbuf, 1, (size_t)take, out) != take) {
            perror(argv[3]);
            return 2;
        }
        done += take;
    }
    if (fclose(out)) {
        perror(argv[3]);
        return 2;
    }
    printf("vfdecrypt: %llu bytes in %u-byte chunks -> %s\n", (unsigned long long)dsize, bs, argv[3]);
    return 0;
}
