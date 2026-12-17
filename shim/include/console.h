/* Scrolling text console on a framebuffer region (portable). */
#ifndef SURNIA_CONSOLE_H
#define SURNIA_CONSOLE_H

#include <stdint.h>
#include "fb.h"

#define CON_MAX_COLS 90
#define CON_MAX_ROWS 128

enum con_color { CON_NORMAL = 0, CON_GOOD, CON_WARN, CON_BAD, CON_DIM, CON_TITLE, CON_NCOLORS };

struct console {
    const struct fb *fb;
    uint32_t x0, y0, scale, cols, rows;
    uint32_t cx, cy;
    uint8_t color;
    char text[CON_MAX_ROWS][CON_MAX_COLS];
    uint8_t attr[CON_MAX_ROWS][CON_MAX_COLS];
};

void con_init(struct console *c, const struct fb *fb, uint32_t x0, uint32_t y0,
              uint32_t w, uint32_t h, uint32_t scale);
void con_set_color(struct console *c, enum con_color col);
void con_putc(struct console *c, char ch);
void con_write(struct console *c, const char *s, uint32_t n);
void con_clear(struct console *c);
/* Repaint every cell (after the framebuffer moved). */
void con_redraw(const struct console *c);

#endif
