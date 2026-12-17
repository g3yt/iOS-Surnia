/*
 * lzmapack IN IN.lzma OUT: wrap an `xz --format=lzma` stream of IN into a
 * payload LZMA entry (see payload.h):
 *   "SRNLZMA1", u32 LE uncompressed size, u32 LE CRC-32 of the uncompressed
 *   data, then the .lzma stream (header included).
 * The stream is decoded with the shim's own decoder (shim/src/lzma.c) and
 * compared with IN before anything is written.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lzma.h"
#include "lib.h"

static unsigned char *slurp(const char *path, uint32_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseeko(f, 0, SEEK_END);
    off_t n = ftello(f);
    fseeko(f, 0, SEEK_SET);
    if (n < 0 || n > 0xFFFFFFF0) {
        fprintf(stderr, "%s: too large\n", path);
        exit(2);
    }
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
    if (argc != 4) {
        fprintf(stderr, "usage: lzmapack IN IN.lzma OUT\n");
        return 2;
    }
    uint32_t n, m, got;
    unsigned char *in = slurp(argv[1], &n);
    unsigned char *z = slurp(argv[2], &m);
    unsigned char *chk = malloc((size_t)n + 1);
    if (!chk)
        return 2;
    int rc = lzma_decode(chk, n, z, m, &got);
    if (rc || got != n || memcmp(chk, in, n)) {
        fprintf(stderr, "lzmapack: %s: %s, %u of %u bytes%s\n", argv[2], lzma_strerror(rc), got, n,
                rc || got != n ? "" : ", content differs");
        return 1;
    }
    unsigned char hdr[16];
    memcpy(hdr, "SRNLZMA1", 8);
    st_le32(hdr + 8, n);
    st_le32(hdr + 12, crc32(0, in, n));
    FILE *f = fopen(argv[3], "wb");
    if (!f || fwrite(hdr, 1, 16, f) != 16 || fwrite(z, 1, m, f) != m || fclose(f)) {
        perror(argv[3]);
        return 2;
    }
    printf("lzmapack: %s %u -> %u bytes (%u%%), decoded and compared\n", argv[1], n, m + 16,
           n ? (uint32_t)((uint64_t)(m + 16) * 100 / n) : 0);
    return 0;
}
