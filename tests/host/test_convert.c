/* user/h2isp/convert.c on the Mac (arm64 has the same NEON intrinsics): flat colours,
 * an edge, exposure control against a pretend sensor. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../user/h2isp/convert.h"

static int bad;
#define CHECK(c) do { if (!(c)) { printf("%s:%d: %s\n", __FILE__, __LINE__, #c); bad++; } } while (0)

static void put(uint8_t *raw, unsigned line, unsigned x, unsigned y, unsigned v)
{
    uint8_t *g = raw + y * line + x / 4 * 5;
    unsigned s = (x & 3) * 2;
    g[x & 3] = (uint8_t)(v >> 2);
    g[4] = (uint8_t)((g[4] & ~(3u << s)) | (v & 3u) << s);
}

int main(void)
{
    enum { W = 1280, H = 960, L = 1600 };
    static uint8_t raw[L * H], y[W * H], uv[W * H / 2];
    static struct tone t;
    tone_start(&t, 0);
    /* grey light through the sensor's own colour weights comes out grey, once balanced */
    for (int step = 0; step < 60; step++) {
        double light = 0.02 * t.now.lines * t.now.gain / 32.0 / 4;
        for (unsigned j = 0; j < H; j++)
            for (unsigned i = 0; i < W; i++) {
                double k = (j & 1) == (i & 1) ? 1 : j & 1 ? 0.62 : 0.55;
                double v = 64 + light * k * (i < W / 2 ? 0.5 : 1.5);
                put(raw, L, i, j, v > 1023 ? 1023 : (unsigned)v);
            }
        rear_picture(&t, raw, L, W, H, y, W, uv, W);
        struct expo e;
        tone_next(&t, &e);
    }
    printf("mean %u, lines %u gain %u, white %u %u, Y %u | %u, UV %u %u\n", t.mean, t.now.lines, t.now.gain, t.wr, t.wb,
           y[500 * W + 200], y[500 * W + 1000], uv[250 * W + 200], uv[250 * W + 201]);
    CHECK(t.mean > 110 && t.mean < 160);
    CHECK(abs(uv[250 * W + 200] - 128) < 4 && abs(uv[250 * W + 201] - 128) < 4);
    CHECK(y[500 * W + 1000] > y[500 * W + 200] + 40);
    for (unsigned j = 0; j < H; j += 7)         /* flat stays flat, to the borders */
        for (unsigned i = 0; i < W; i++)
            if (abs(y[j * W + i] - y[500 * W + (i < W / 2 ? 200 : 1000)]) > 1 && abs((int)i - W / 2) > 1) {
                CHECK(!"flat");
                j = H;
                break;
            }
    /* red light is red: Cr high, Cb low */
    for (unsigned j = 0; j < H; j++)
        for (unsigned i = 0; i < W; i++)
            put(raw, L, i, j, !(j & 1) && (i & 1) ? 700 : 100);
    rear_picture(&t, raw, L, W, H, y, W, uv, W);
    printf("red: Y %u Cb %u Cr %u\n", y[500 * W + 200], uv[250 * W + 200], uv[250 * W + 201]);
    CHECK(uv[250 * W + 201] > 190 && uv[250 * W + 200] < 115);
    static uint8_t f[1280 * 480], fy[640 * 480], fuv[640 * 240];
    for (unsigned i = 0; i < sizeof f; i += 4)
        f[i] = 90, f[i + 1] = 10, f[i + 2] = 200, f[i + 3] = 20;
    /* every place different: Y = column / 4 + row, Cb Cr = column / 4, + 1 */
    for (unsigned j = 0; j < 480; j++)
        for (unsigned i = 0; i < 640; i++) {
            f[j * 1280 + 2 * i + 1] = (uint8_t)(i / 4 + j);
            f[j * 1280 + 2 * i] = (uint8_t)(i / 2 + (i & 1) * 100);
        }
    for (int turned = 0; turned < 2; turned++) {
        front_picture(f, fy, 640, fuv, 640, turned);
        int wrong = 0;
        for (unsigned j = 0; j < 480; j++)
            for (unsigned i = 0; i < 640; i++)
                wrong += fy[j * 640 + i] != (uint8_t)((639 - i) / 4 + (turned ? 479 - j : j));
        for (unsigned j = 0; j < 240; j++)
            for (unsigned i = 0; i < 640; i++)
                wrong += fuv[j * 640 + i] != (uint8_t)((639 - i) / 2 + (i & 1) * 100);
        CHECK(wrong == 0);
    }
    memset(fy, 77, sizeof fy);
    CHECK(brightness(fy, 640, 640, 480) == 77);
    CHECK(rear_sharpness(raw, L, W, H, 100) == 0);
    /* detail: grey bars 4 and 64 pixels apart must keep nearly the same contrast; flat stays flat */
    double kept[2];
    for (int k = 0; k < 2; k++) {
        double period = k ? 4 : 64, a = 0, b = 0;
        tone_start(&t, 0);
        for (int j = 0; j < H; j++)
            for (int i = 0; i < W; i += 4) {
                unsigned low = 0;
                for (int q = 0; q < 4; q++) {
                    int red = !(j & 1) && (q & 1), blue = (j & 1) && !(q & 1);
                    double v = 150 + 40 * sin(2 * M_PI * (i + q) / period);
                    unsigned x = 64 + (unsigned)(v * 256 / (red ? t.wr : blue ? t.wb : 256) + .5);
                    raw[j * L + i / 4 * 5 + q] = (uint8_t)(x >> 2);
                    low |= (x & 3) << 2 * q;
                }
                raw[j * L + i / 4 * 5 + 4] = (uint8_t)low;
            }
        rear_picture(&t, raw, L, W, H, y, W, uv, W);
        for (int i = 128; i < W - 128; i++) {
            a += y[H / 2 * W + i] * sin(2 * M_PI * i / period);
            b += y[H / 2 * W + i] * cos(2 * M_PI * i / period);
        }
        kept[k] = sqrt(a * a + b * b);
        int off = 0;                    /* the first and last rows have no neighbour on one side: nearly the same */
        for (int i = 0; i < W; i++) {
            int d0 = abs(y[i] - y[2 * W + i]), d1 = abs(y[(H - 1) * W + i] - y[(H - 3) * W + i]);
            off = d0 > off ? d0 : off;
            off = d1 > off ? d1 : off;
        }
        printf("edge rows: at most %d of 255 off\n", off);
        CHECK(off <= 4);
    }
    printf("detail: bars 4 pixels apart keep %.0f %% of their contrast\n", 100 * kept[1] / kept[0]);
    CHECK(kept[1] > 0.85 * kept[0] && kept[1] < 1.15 * kept[0]);
    CHECK(rear_sharpness(raw, L, W, H, 150) > 50);
    /* focus: a lens whose detail peaks at `peak`; the scene changes once */
    struct focus fo = { 0 };
    int lens = 0, peak = 410, moves = 0;
    for (int i = 0; i < 400; i++) {
        uint32_t pos, d = (uint32_t)abs(lens - peak), sharp = 40 + 9000 / (30 + d * d / 60) + (uint32_t)(i * 7 % 5);
        if (focus_next(&fo, sharp, i > 5, &pos)) {
            lens = (int)pos;
            moves++;
        }
        if (i == 150) {
            printf("focus: at %d of %d after %d moves\n", lens, peak, moves);
            CHECK(abs(lens - peak) <= 20 && fo.scans == 1);
            peak = 130;
        }
    }
    printf("focus: at %d of %d, %u searches\n", lens, peak, fo.scans);
    CHECK(abs(lens - peak) <= 20 && fo.scans == 2);
    printf("convert: %s\n", bad ? "FAILED" : "ok");
    return bad != 0;
}
