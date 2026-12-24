/* bc3.c read back by a plain DXT5 reader. With a file (raw RGBA8) and its size: the quality of that
 * picture, and the decoded one in FILE.out. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../gpu/gli/bc3.h"
#include "../../gpu/gli/widen.h"

static void block(const uint8_t *b, uint8_t (*o)[4])
{
    int al[8] = { b[0], b[1] };
    for (int k = 2; k < 8; k++)
        al[k] = b[0] > b[1] ? ((8 - k) * b[0] + (k - 1) * b[1]) / 7
                            : k == 6 ? 0 : k == 7 ? 255 : ((6 - k) * b[0] + (k - 1) * b[1]) / 5;
    unsigned c[2] = { (unsigned)(b[8] | b[9] << 8), (unsigned)(b[10] | b[11] << 8) };
    int col[4][3];
    for (int k = 0; k < 2; k++) {
        int r = (int)(c[k] >> 11), g = (int)(c[k] >> 5 & 63), l = (int)(c[k] & 31);
        col[k][0] = r << 3 | r >> 2; col[k][1] = g << 2 | g >> 4; col[k][2] = l << 3 | l >> 2;
    }
    for (int k = 0; k < 3; k++) {
        col[2][k] = (2 * col[0][k] + col[1][k]) / 3;
        col[3][k] = (col[0][k] + 2 * col[1][k]) / 3;
    }
    uint64_t ab = 0;
    for (int i = 0; i < 6; i++)
        ab |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) {
        int k = b[12 + i / 4] >> (2 * (i % 4)) & 3;
        for (int j = 0; j < 3; j++)
            o[i][j] = (uint8_t)col[k][j];
        o[i][3] = (uint8_t)al[ab >> (3 * i) & 7];
    }
}

static double check(const uint8_t *px, unsigned w, unsigned h, uint8_t *back, int *bad, double *sec)
{
    uint8_t *o = malloc(bc3_size(w, h));
    clock_t t = clock();
    uint64_t said = 0;
    unsigned rows = (h + 3) / 4, half = rows / 2;
    said += bc3_rows(o, px, w * 4, w, h, half, rows);       /* in two parts, as on the phone */
    said += bc3_rows(o, px, w * 4, w, h, 0, half);
    *sec = (double)(clock() - t) / CLOCKS_PER_SEC;
    uint64_t e = 0;
    for (unsigned y = 0; y < h; y += 4)
        for (unsigned x = 0; x < w; x += 4) {
            uint8_t p[16][4];
            block(o + (y / 4 * ((w + 3) / 4) + x / 4) * 16, p);
            for (unsigned i = 0; i < 16; i++)
                if (x + i % 4 < w && y + i / 4 < h) {
                    size_t at = ((y + i / 4) * (size_t)w + x + i % 4) * 4;
                    for (int k = 0; k < 4; k++) {
                        int d = p[i][k] - px[at + (size_t)k];
                        e += (uint64_t)(d * d);
                        if (back)
                            back[at + (size_t)k] = p[i][k];
                    }
                }
        }
    if (w % 4 == 0 && h % 4 == 0 && said != e)
        *bad = 1;
    free(o);
    return e ? 10 * log10(255. * 255 * 4 * w * h / (double)e) : 99;
}

int main(int n, char **v)
{
    int bad = 0;
    double s;
    bc3_init();
    if (n == 4) {
        unsigned w = (unsigned)atoi(v[2]), h = (unsigned)atoi(v[3]);
        uint8_t *p = malloc(w * h * 4), *b = malloc(w * h * 4);
        FILE *f = fopen(v[1], "rb");
        if (!f || fread(p, 4, w * h, f) != w * h)
            return 2;
        fclose(f);
        double q = check(p, w, h, b, &bad, &s);
        char name[1024];
        snprintf(name, sizeof name, "%s.out", v[1]);
        f = fopen(name, "wb");
        fwrite(b, 4, w * h, f);
        fclose(f);
        printf("%.1f dB, %.0f ms\n", q, s * 1e3);
        return bad;
    }
    static const unsigned size[][2] = { { 64, 64 }, { 61, 35 }, { 4, 4 }, { 1, 1 }, { 130, 7 } };
    unsigned r = 1;
    for (int k = 0; k < 5; k++) {
        unsigned w = size[k][0], h = size[k][1];
        uint8_t *p = malloc(w * h * 4);
        for (int kind = 0; kind < 4; kind++) {
            static const double least[4] = { 34, 99, 38, 0 };
            for (unsigned i = 0; i < w * h * 4; i++) {
                r = r * 1664525 + 1013904223;
                unsigned x = i / 4 % w, y = i / 4 / w, c = i % 4;
                p[i] = (uint8_t)(kind == 0 ? (x * (c + 1) + y) % 256 * (c != 1) + (c == 1) * 90 : kind == 1 ? 0 : kind == 2 ? 13 + 60 * c : r >> 24);
            }
            double q = check(p, w, h, NULL, &bad, &s);
            if (q < least[kind]) {
                printf("bc3: %ux%u kind %d: only %.1f dB\n", w, h, kind, q);
                bad = 1;
            }
        }
        free(p);
    }
    static const struct { unsigned fmt, type; uint8_t in[4], out[4]; } wide[] = {
        { 0x1908, 0x1401, { 1, 2, 3, 4 }, { 1, 2, 3, 4 } }, { 0x80E1, 0x1401, { 1, 2, 3, 4 }, { 3, 2, 1, 4 } },
        { 0x1907, 0x1401, { 1, 2, 3 }, { 1, 2, 3, 255 } }, { 0x1908, 0x8033, { 0x2F, 0x81 }, { 0x88, 0x11, 0x22, 0xFF } },
        { 0x1908, 0x8034, { 0x01, 0xF8 }, { 255, 0, 0, 255 } }, { 0x1907, 0x8363, { 0xE0, 0x07 }, { 0, 255, 0, 255 } },
    };
    for (unsigned k = 0; k < sizeof wide / sizeof wide[0]; k++) {
        uint8_t o[4];
        if (!widen_row(o, wide[k].in, 1, wide[k].fmt, wide[k].type) || memcmp(o, wide[k].out, 4)) {
            printf("widen %x/%x: wrong\n", wide[k].fmt, wide[k].type);
            bad = 1;
        }
    }
    printf("bc3: %s\n", bad ? "BAD" : "ok");
    return bad;
}
