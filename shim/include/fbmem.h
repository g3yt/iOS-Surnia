/*
 * Display memory layout, shared by the shim (which reserves it and tells the
 * kernel through /vram) and the display driver (kext/msmfb, which finds its
 * buffers from /vram).
 *
 * Everything lives in LK's cont_splash carve-out (reserved, never part of the
 * kernel's RAM):
 *
 *   LK splash | console buffer | flip 0 | flip 1 | /vram ... carve-out end
 *
 * The console buffer is the XRGB8888 buffer the kernel's video console
 * draws into (boot_args video). Flip 0 and 1 are the driver's scanout
 * buffers; each holds one frame of the size the driver reports to
 * QuartzCore (FB_MAX_W x FB_MAX_H at 4 bytes). /vram is handed to
 * IOSurface as the "PurpleGfxMem" region, so no surface lands on a buffer
 * the display is reading.
 */
#ifndef SURNIA_FBMEM_H
#define SURNIA_FBMEM_H

#include <stdint.h>

#define FB_MAX_W        640u
#define FB_MAX_H        1136u
#define FB_FLIP_SLOT    0x00300000u   /* >= FB_MAX_W * FB_MAX_H * 4, 1 MiB aligned */
#define FB_FLIP_COUNT   2u
#define FB_ALIGN        0x00100000u

static inline uint32_t fbmem_align(uint32_t v)
{
    return (v + FB_ALIGN - 1u) & ~(FB_ALIGN - 1u);
}

/* First flip buffer: the first 1 MiB boundary after the console buffer. */
static inline uint32_t fbmem_flip_base(uint32_t console_base, uint32_t console_bytes)
{
    return fbmem_align(console_base + console_bytes);
}

/* Start of /vram: right after the flip buffers. */
static inline uint32_t fbmem_vram_base(uint32_t console_base, uint32_t console_bytes)
{
    return fbmem_flip_base(console_base, console_bytes) + FB_FLIP_SLOT * FB_FLIP_COUNT;
}

/* The driver's view: the flip buffers end where /vram starts. */
static inline uint32_t fbmem_flip_from_vram(uint32_t vram_base)
{
    return vram_base - FB_FLIP_SLOT * FB_FLIP_COUNT;
}

#endif
