/*
 * lzss IN OUT: compress a file into a payload LZSS entry (see payload.h):
 *   "SRNLZSS1", u32 LE uncompressed size, u32 LE CRC-32 of the uncompressed
 *   data, then the LZSS stream (shim/src/lzss.c, Apple's complzss format).
 * The output is decoded again and compared before it is written.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lzss.h"
#include "lib.h"

static unsigned char *slurp(const char *path, uint32_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "%s: read failed\n", path);
        exit(2);
    }
    fclose(f);
    *len = (uint32_t)n;
    return b;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: lzss IN OUT\n");
        return 2;
    }
    uint32_t n;
    unsigned char *in = slurp(argv[1], &n);
    uint32_t cap = n + n / 8 + 64;
    unsigned char *out = malloc(16u + cap), *chk = malloc((size_t)n + 1);
    if (!out || !chk)
        return 2;
    uint32_t m = n ? lzss_encode(out + 16, cap, in, n) : 0;
    if (n && !m) {
        fprintf(stderr, "lzss: encode failed\n");
        return 1;
    }
    if (lzss_decode(chk, n, out + 16, m) != n || memcmp(chk, in, n)) {
        fprintf(stderr, "lzss: round trip mismatch\n");
        return 1;
    }
    memcpy(out, "SRNLZSS1", 8);
    st_le32(out + 8, n);
    st_le32(out + 12, crc32(0, in, n));
    FILE *f = fopen(argv[2], "wb");
    if (!f || fwrite(out, 1, 16u + m, f) != 16u + m || fclose(f)) {
        perror(argv[2]);
        return 2;
    }
    printf("lzss: %s %u -> %u bytes (%u%%)\n", argv[1], n, 16u + m, n ? (unsigned)((16ull + m) * 100 / n) : 0);
    return 0;
}
