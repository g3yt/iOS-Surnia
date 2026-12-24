/* bc3.c: RGBA8 to DXT5 (BC3), 16 pixels in 16 bytes. */
#include <stddef.h>
#include <stdint.h>
void bc3_init(void);        /* once, before the first bc3_rows */
/* Block rows r0 to r1 of a w x h picture (stride bytes a row) into out, which is the whole
 * texture's. Returns the sum of squared errors over all four channels. */
uint64_t bc3_rows(uint8_t *out, const uint8_t *px, size_t stride, unsigned w, unsigned h, unsigned r0, unsigned r1);
static inline size_t bc3_size(unsigned w, unsigned h) { return (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16; }
