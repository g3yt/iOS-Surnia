/*
 * Text console. Keeps the characters in a grid so it can scroll by
 * redrawing (reading the framebuffer back is slow with the MMU off), and
 * scrolls a third of the screen at a time to keep redraws rare.
 */
#include "console.h"
#include "lib.h"

static const uint32_t palette[CON_NCOLORS] = {
    [CON_NORMAL] = RGB(230, 230, 230),
    [CON_GOOD] = RGB(80, 255, 80),
    [CON_WARN] = RGB(255, 200, 0),
    [CON_BAD] = RGB(255, 70, 70),
    [CON_DIM] = RGB(130, 150, 170),
    [CON_TITLE] = RGB(90, 200, 255),
};
#define CON_BG C_BLACK

static void draw_cell(const struct console *c, uint32_t col, uint32_t row)
{
    fb_glyph(c->fb, c->x0 + col * 8 * c->scale, c->y0 + row * 8 * c->scale,
             c->text[row][col], c->scale, palette[c->attr[row][col]], CON_BG);
}

void con_redraw(const struct console *c)
{
    for (uint32_t r = 0; r < c->rows; r++)
        for (uint32_t col = 0; col < c->cols; col++)
            draw_cell(c, col, r);
}

void con_clear(struct console *c)
{
    for (uint32_t r = 0; r < CON_MAX_ROWS; r++)
        for (uint32_t col = 0; col < CON_MAX_COLS; col++) {
            c->text[r][col] = ' ';
            c->attr[r][col] = CON_NORMAL;
        }
    c->cx = c->cy = 0;
    if (c->fb)
        fb_fill(c->fb, c->x0, c->y0, c->cols * 8 * c->scale, c->rows * 8 * c->scale, CON_BG);
}

void con_init(struct console *c, const struct fb *fb, uint32_t x0, uint32_t y0,
              uint32_t w, uint32_t h, uint32_t scale)
{
    c->fb = fb;
    c->x0 = x0;
    c->y0 = y0;
    c->scale = scale ? scale : 1;
    c->cols = w / (8 * c->scale);
    c->rows = h / (8 * c->scale);
    if (c->cols > CON_MAX_COLS)
        c->cols = CON_MAX_COLS;
    if (c->rows > CON_MAX_ROWS)
        c->rows = CON_MAX_ROWS;
    c->color = CON_NORMAL;
    con_clear(c);
}

void con_set_color(struct console *c, enum con_color col)
{
    c->color = (uint8_t)(col < CON_NCOLORS ? col : CON_NORMAL);
}

static void scroll(struct console *c)
{
    uint32_t by = c->rows / 3 ? c->rows / 3 : 1;
    for (uint32_t r = 0; r + by < c->rows; r++)
        for (uint32_t col = 0; col < c->cols; col++) {
            c->text[r][col] = c->text[r + by][col];
            c->attr[r][col] = c->attr[r + by][col];
        }
    for (uint32_t r = c->rows - by; r < c->rows; r++)
        for (uint32_t col = 0; col < c->cols; col++) {
            c->text[r][col] = ' ';
            c->attr[r][col] = CON_NORMAL;
        }
    c->cy = c->rows - by;
    con_redraw(c);
}

void con_putc(struct console *c, char ch)
{
    if (!c->cols || !c->rows)
        return;
    if (ch == '\r') {
        c->cx = 0;
        return;
    }
    if (ch == '\n' || c->cx >= c->cols) {
        c->cx = 0;
        if (++c->cy >= c->rows)
            scroll(c);
        if (ch == '\n')
            return;
    }
    if ((uint8_t)ch < 0x20 || (uint8_t)ch > 0x7E)
        ch = (ch == '\t') ? ' ' : '?';
    c->text[c->cy][c->cx] = ch;
    c->attr[c->cy][c->cx] = c->color;
    draw_cell(c, c->cx, c->cy);
    c->cx++;
}

void con_write(struct console *c, const char *s, uint32_t n)
{
    while (n--)
        con_putc(c, *s++);
}
