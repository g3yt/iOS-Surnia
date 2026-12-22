/* 'L555' surfaces (CoreVideo's 16LE555: x1 r5 g5 b5, two bytes a pixel; the
 * photo library's thumbnails, so Settings' wallpaper page) to the BGRA8888
 * the engine's textures have. Host test: tests/host/test_pixconv.c. */
#ifndef SURNIA_PIXCONV_H
#define SURNIA_PIXCONV_H
#include <stddef.h>
#include <stdint.h>

static inline uint32_t bgra_of_555(uint16_t p)
{
    uint32_t r = p >> 10 & 31u, g = p >> 5 & 31u, b = p & 31u;
    return 0xff000000u | (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
}

/* w x h pixels, src_row bytes a row in, w * 4 bytes a row out. */
static inline void bgra_from_555(uint32_t *dst, const uint8_t *src, size_t src_row, int w, int h)
{
    for (int y = 0; y < h; y++) {
        const uint16_t *s = (const uint16_t *)(const void *)(src + (size_t)y * src_row);
        for (int x = 0; x < w; x++)
            *dst++ = bgra_of_555(s[x]);
    }
}
#endif
