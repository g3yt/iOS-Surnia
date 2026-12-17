/*
 * LZSS as Apple uses it for kernelcaches ("complzss"): Okumura's LZSS with
 * N = 4096, F = 18, THRESHOLD = 2, the ring buffer starting as N - F spaces.
 *
 * The payload carries the iOS kernel and the RAM disk compressed with it:
 * LK places the payload at 0x82000000 whatever the boot image header says,
 * and 0x83000000 is cont_splash_mem, so the payload has 16 MiB (hardware
 * run 35: an uncompressed 23 MiB payload had its tail, the RAM disk,
 * overwritten by the splash screen).
 */
#ifndef SURNIA_LZSS_H
#define SURNIA_LZSS_H

#include <stdint.h>

/*
 * Decode src[0..slen) into dst. Stops when dst holds dlen bytes or the input
 * ends. Returns the number of bytes written.
 */
uint32_t lzss_decode(uint8_t *dst, uint32_t dlen, const uint8_t *src, uint32_t slen);

#ifdef SHIM_HOST
/*
 * Encode src into dst (cap bytes). Returns the encoded size, or 0 if dst is too
 * small. Worst case is 9/8 of slen plus one byte. Host only (build tools, tests).
 */
uint32_t lzss_encode(uint8_t *dst, uint32_t cap, const uint8_t *src, uint32_t slen);
#endif

#endif
