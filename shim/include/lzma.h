/*
 * LZMA decoder for the ".lzma" (LZMA_Alone) format, as `xz --format=lzma`
 * writes it: a 13-byte header (properties byte lc/lp/pb, u32 dictionary size,
 * u64 uncompressed size or all ones for "ends with an end marker"), then the
 * range-coded stream.
 *
 * The root filesystem RAM disk travels in the boot image compressed with it:
 * fastboot's download buffer holds 256 MiB, and the trimmed iOS root (530 MiB)
 * is 233 MiB as LZMA, 274 MiB as gzip and 340 MiB as LZSS.
 *
 * The output buffer is the dictionary: the whole image is decoded in one
 * call into its final place, so no window is kept and the dictionary size in
 * the header only bounds match distances. lc + lp must be at most 4 (xz's
 * presets use lc 3, lp 0).
 */
#ifndef SURNIA_LZMA_H
#define SURNIA_LZMA_H

#include <stdint.h>

#define LZMA_HDR 13

#define LZMA_OK        0
#define LZMA_EHEADER  (-1)   /* bad properties byte, or lc + lp > 4 */
#define LZMA_EDATA    (-2)   /* corrupt stream: distance past the output start, bad end */
#define LZMA_EINPUT   (-3)   /* input ended before the output was complete */
#define LZMA_EOUTPUT  (-4)   /* more output than dlen (or than the header's size) */

/*
 * Uncompressed size from the header: 0 and *known = 0 when the stream ends
 * with an end marker instead.
 */
int lzma_header(const uint8_t *src, uint32_t slen, uint64_t *size, int *known);

/*
 * Decode src[0..slen) (header included) into dst[0..dlen). On LZMA_OK,
 * *out is the number of bytes written: the header's size, or wherever the
 * end marker was. Every match is checked against the start of dst.
 */
int lzma_decode(uint8_t *dst, uint32_t dlen, const uint8_t *src, uint32_t slen, uint32_t *out);

/* Called with the output position about every 16 MiB during lzma_decode, if set. */
extern void (*lzma_progress)(uint32_t done);

const char *lzma_strerror(int rc);

#endif
