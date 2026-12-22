/* Host test for gpu/gli/pixconv.h; exact-size buffers, so ASan sees any
 * overread (the crash of 2026-12-22 was one). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pixconv.h"

int main(void)
{
    int checks = 0, bad = 0;
#define EQ(a, b) do { checks++; if ((a) != (b)) { bad++; printf("line %d: %s\n", __LINE__, #a); } } while (0)
    EQ(bgra_of_555(0x0000), 0xff000000u);
    EQ(bgra_of_555(0x7fff), 0xffffffffu);
    EQ(bgra_of_555(0x8000), 0xff000000u);   /* the unused bit is not alpha */
    EQ(bgra_of_555(0x7c00), 0xffff0000u);
    EQ(bgra_of_555(0x03e0), 0xff00ff00u);
    EQ(bgra_of_555(0x001f), 0xff0000ffu);
    EQ(bgra_of_555(0x4210), 0xff848484u);
    enum { W = 639, H = 158, ROW = 1280 };  /* a padded row */
    uint8_t *src = calloc(1, ROW * H);
    uint32_t *dst = malloc(W * H * 4u);
    for (int y = 0; y < H; y++) {
        uint16_t v = (uint16_t)(y & 31);
        memcpy(src + y * ROW + (W - 1) * 2, &v, 2);
    }
    bgra_from_555(dst, src, ROW, W, H);
    for (int y = 0; y < H; y++) {
        EQ(dst[y * W + W - 1], bgra_of_555((uint16_t)(y & 31)));
        EQ(dst[y * W], 0xff000000u);
    }
    free(src);
    free(dst);
    printf("test_pixconv: %d checks, %d failures\n", checks, bad);
    return bad != 0;
}
