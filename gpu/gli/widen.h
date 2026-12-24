/* One row of a texture as RGBA8, whatever 2 to 4 byte format it has; 0: not one of these. */
#include <stdint.h>
#include <string.h>

static int widen_row(uint8_t *o, const uint8_t *s, unsigned w, unsigned fmt, unsigned type)
{
    if (type == 0x1401 && fmt == 0x1908) {                      /* RGBA8 */
        memcpy(o, s, w * 4u);
    } else if ((type == 0x1401 || type == 0x8367) && fmt == 0x80E1) {   /* BGRA8 */
        for (unsigned x = 0; x < w; x++, o += 4, s += 4)
            o[0] = s[2], o[1] = s[1], o[2] = s[0], o[3] = s[3];
    } else if (type == 0x1401 && fmt == 0x1907) {               /* RGB8 */
        for (unsigned x = 0; x < w; x++, o += 4, s += 3)
            o[0] = s[0], o[1] = s[1], o[2] = s[2], o[3] = 255;
    } else if ((type == 0x8033 || type == 0x8034) && fmt == 0x1908) {   /* 4444, 5551 */
        for (unsigned x = 0; x < w; x++, o += 4, s += 2) {
            unsigned v = s[0] | (unsigned)s[1] << 8;
            if (type == 0x8033) {
                o[0] = (uint8_t)((v >> 12) * 17u), o[1] = (uint8_t)((v >> 8 & 15u) * 17u);
                o[2] = (uint8_t)((v >> 4 & 15u) * 17u), o[3] = (uint8_t)((v & 15u) * 17u);
            } else {
                unsigned r = v >> 11, g = v >> 6 & 31u, b = v >> 1 & 31u;
                o[0] = (uint8_t)(r << 3 | r >> 2), o[1] = (uint8_t)(g << 3 | g >> 2);
                o[2] = (uint8_t)(b << 3 | b >> 2), o[3] = v & 1u ? 255 : 0;
            }
        }
    } else if (type == 0x8363 && fmt == 0x1907) {               /* 565 */
        for (unsigned x = 0; x < w; x++, o += 4, s += 2) {
            unsigned v = s[0] | (unsigned)s[1] << 8, r = v >> 11, g = v >> 5 & 63u, b = v & 31u;
            o[0] = (uint8_t)(r << 3 | r >> 2), o[1] = (uint8_t)(g << 2 | g >> 4);
            o[2] = (uint8_t)(b << 3 | b >> 2), o[3] = 255;
        }
    } else {
        return 0;
    }
    return 1;
}
