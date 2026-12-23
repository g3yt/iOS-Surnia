/* Software framebuffer drawing (portable: host tests draw into RAM). */
#ifndef SURNIA_FB_H
#define SURNIA_FB_H

#include <stdint.h>

#define RGB(r, g, b) (((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define C_BLACK   RGB(0, 0, 0)
#define C_WHITE   RGB(255, 255, 255)
#define C_RED     RGB(255, 0, 0)
#define C_GREEN   RGB(0, 255, 0)
#define C_BLUE    RGB(0, 0, 255)
#define C_CYAN    RGB(0, 255, 255)
#define C_MAGENTA RGB(255, 0, 255)
#define C_YELLOW  RGB(255, 255, 0)
#define C_GREY    RGB(150, 150, 150)
#define C_ORANGE  RGB(255, 150, 0)

/* MDP unpack element ids (mdp_common.xml / mdss: C0_G_Y, C1_B_Cb, C2_R_Cr, C3_ALPHA). */
#define MDP_ELEM_G 0
#define MDP_ELEM_B 1
#define MDP_ELEM_R 2
#define MDP_ELEM_A 3

struct fb {
    uint8_t *base;
    uint32_t width, height, stride, cpp;
    int8_t byte_of[4];   /* cpp 3/4: memory byte holding R, G, B, A (-1 = absent) */
    int rgb565_r_low;    /* cpp 2: red in bits 4:0 (BGR565) instead of 15:11 */
};

/*
 * Describes a framebuffer from what the MDP pipe registers say: bytes per
 * pixel (SRC_FORMAT.CPP + 1) and the SRC_UNPACK pattern, whose ELEMn is
 * the component held in memory byte n. Returns 0 on success.
 */
int fb_setup(struct fb *fb, void *base, uint32_t width, uint32_t height,
             uint32_t stride, uint32_t cpp, uint32_t unpack);

void fb_fill(const struct fb *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t rgb);
void fb_glyph(const struct fb *fb, uint32_t x, uint32_t y, char c, uint32_t scale,
              uint32_t fg, uint32_t bg);
void fb_text(const struct fb *fb, uint32_t x, uint32_t y, const char *s, uint32_t scale,
             uint32_t fg, uint32_t bg);
/* The payload's "logo" (tools/bootlogo.py) in the middle; -1: not one, or too big. */
int fb_logo(const struct fb *fb, const uint8_t *data, uint32_t size);
/* Reads a pixel back as RGB (tests and the self-check after drawing). */
uint32_t fb_get(const struct fb *fb, uint32_t x, uint32_t y);

/*
 * Calibration band: labelled colour bars (checks component order),
 * a grey ramp (checks bytes-per-pixel and stride: a wrong stride shears
 * it) and a 2-pixel frame round the whole panel (checks the visible size).
 * Returns the first free y below the band.
 */
uint32_t fb_draw_calibration(const struct fb *fb);

extern const uint8_t font8x8[95][8];

#endif
