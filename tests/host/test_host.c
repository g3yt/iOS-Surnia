/*
 * Host tests for the shim's portable modules. Run: make test
 * argv[1] is the fixture directory written by tests/make_fixtures.py.
 * Also writes screen.ppm there: a simulated 540x960 boot screen.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "console.h"
#include "fb.h"
#include "fdt.h"
#include "lib.h"
#include "mdp.h"
#include "memmap.h"
#include "payload.h"
#include "lzss.h"
#include "lzma.h"
#include "mmu.h"
#include "plog.h"
#include "adt.h"
#include "macho.h"
#include "xnu.h"
#include "smp.h"

static int failures, checks;
#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)
#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
        checks++;                                                              \
        if (_a != _b) {                                                        \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s == %#llx, want %#llx\n", __FILE__, __LINE__, #a, _a, _b); \
        }                                                                      \
    } while (0)

static const char *fixture_dir;

static unsigned char *load(const char *name, size_t *len)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", fixture_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc(*len);
    if (fread(b, 1, *len, f) != *len)
        exit(2);
    fclose(f);
    return b;
}

static void test_printf(void)
{
    char b[64];
    k_snprintf(b, sizeof(b), "%08x|%x|%X", 0x1au, 0xdeadbeefu, 0xabcu);
    CHECK(!strcmp(b, "0000001a|deadbeef|ABC"));
    k_snprintf(b, sizeof(b), "%d %d %5d|%-5d|%05d", -42, 0, 7, 7, -7);
    CHECK(!strcmp(b, "-42 0     7|7    |-0007"));
    k_snprintf(b, sizeof(b), "%llu %llx", 18446744073709551615ull, 0x123456789abcull);
    CHECK(!strcmp(b, "18446744073709551615 123456789abc"));
    k_snprintf(b, sizeof(b), "[%s][%-4s][%4s][%.2s][%.*s]", "ab", "ab", "ab", "abcdef", 3, "xyzw");
    CHECK(!strcmp(b, "[ab][ab  ][  ab][ab][xyz]"));
    k_snprintf(b, sizeof(b), "%c%%%s", 'A', (char *)0);
    CHECK(!strcmp(b, "A%(null)"));
    int n = k_snprintf(b, 6, "hello world");
    CHECK_EQ(n, 11);
    CHECK(!strcmp(b, "hello"));
}

static void test_crc(void)
{
    CHECK_EQ(crc32(0, "123456789", 9), 0xCBF43926u);
    CHECK_EQ(crc32(0, "", 0), 0);
}

static void test_fdt_downstream(void)
{
    size_t len;
    unsigned char *b = load("downstream.dtb", &len);
    struct dt_info dt;
    CHECK_EQ(dt_parse(b, (uint32_t)len, &dt), 0);
    CHECK(!strcmp(dt.model, "Qualcomm Technologies, Inc. MSM 8916 surnia"));
    CHECK(!strcmp(dt.compatible, "qcom,msm8916-surnia"));
    CHECK_EQ(dt.n_msm_id, 2);
    CHECK_EQ(dt.msm_id[0], 206);
    CHECK_EQ(dt.board_id[1], 0x80A0);
    CHECK_EQ(dt.nram, 1);
    CHECK_EQ(dt.ram[0].base, 0x80000000u);
    CHECK_EQ(dt.ram[0].size, 0x40000000u);
    /* 4 enabled carve-outs (the disabled venus one is skipped) + 1 memreserve. */
    CHECK_EQ(dt.nrsv, 5);
    CHECK_EQ(dt.ndynamic, 1); /* secure_mem with base 0 is placed by Linux, not reserved */
    int splash = -1;
    for (int i = 0; i < dt.nrsv; i++)
        if (!strcmp(dt.rsv[i].label, "cont_splash_mem"))
            splash = i;
    CHECK(splash >= 0);
    if (splash >= 0) {
        CHECK_EQ(dt.rsv[splash].base, 0x83000000u);
        CHECK_EQ(dt.rsv[splash].size, 0x02000000u);
    }
    CHECK(!strcmp(dt.rsv[dt.nrsv - 1].label, "memreserve"));
    CHECK_EQ(dt.rsv[dt.nrsv - 1].base, 0x86300000u);
    CHECK(dt.has_initrd);
    CHECK_EQ(dt.initrd_start, 0x81000000u);
    CHECK_EQ(dt.initrd_end, 0x81000400u);
    CHECK(strstr(dt.bootargs, "androidboot.bootloader=0x80CF") != NULL);
    CHECK(!strcmp(dt.serialno, "ZY22TEST01"));

    /* Node navigation. */
    struct fdt f;
    CHECK_EQ(fdt_open(&f, b, (uint32_t)len), 0);
    int root = fdt_root(&f);
    CHECK(root >= 0);
    CHECK(fdt_subnode(&f, root, "chosen") >= 0);
    CHECK(fdt_subnode(&f, root, "memory") >= 0);
    CHECK(fdt_subnode(&f, root, "mem") < 0);
    CHECK(fdt_subnode(&f, root, "nonexistent") < 0);

    /* Malformed blobs are refused, never walked. */
    CHECK(dt_parse(b, (uint32_t)len - 1, &dt) != 0); /* totalsize > available */
    unsigned char *bad = malloc(len);
    memcpy(bad, b, len);
    bad[0] ^= 1;
    CHECK(dt_parse(bad, (uint32_t)len, &dt) != 0);
    memcpy(bad, b, len);
    bad[36 + 3] = 0xFF; /* size_dt_struct beyond the blob */
    bad[36 + 2] = 0xFF;
    CHECK(dt_parse(bad, (uint32_t)len, &dt) != 0);
    /* Truncate the struct block mid-node: lookups must fail cleanly. */
    memcpy(bad, b, len);
    uint32_t off_struct = ld_be32(b + 8);
    uint32_t sz = 24;
    bad[36] = 0;
    bad[37] = 0;
    bad[38] = 0;
    bad[39] = (unsigned char)sz;
    CHECK_EQ(fdt_open(&f, bad, (uint32_t)len), 0);
    CHECK(fdt_subnode(&f, fdt_root(&f), "chosen") < 0);
    (void)off_struct;
    free(bad);
    free(b);
}

static void test_fdt_mainline(void)
{
    size_t len;
    unsigned char *b = load("mainline.dtb", &len);
    struct dt_info dt;
    CHECK_EQ(dt_parse(b, (uint32_t)len, &dt), 0);
    CHECK(!strcmp(dt.model, "Motorola Moto E 2015 LTE"));
    CHECK(!strcmp(dt.compatible, "motorola,surnia"));
    CHECK_EQ(dt.nram, 1);
    CHECK_EQ(dt.nrsv, 3);
    CHECK(!strcmp(dt.rsv[2].label, "mpss@86800000"));
    CHECK_EQ(dt.rsv[2].size, 0x5500000u);
    CHECK_EQ(dt.initrd_end, 0x81002000u);
    free(b);
}

static void test_memmap(void)
{
    size_t len;
    unsigned char *b = load("downstream.dtb", &len);
    struct dt_info dt;
    struct memmap m;
    dt_parse(b, (uint32_t)len, &dt);
    memmap_init(&m, &dt);
    memmap_add_busy(&m, 0x80008000, 0x40000, "shim");
    memmap_add_busy(&m, 0xBFF00000, 0x100000, "plog");

    CHECK(memmap_in_ram(&m, 0x83000000, 0x1000));
    CHECK(!memmap_in_ram(&m, 0xBFFFF000, 0x2000));
    CHECK(!memmap_in_ram(&m, 0x70000000, 0x10));
    CHECK(memmap_overlap(&m, 0x84000000, 0x10) >= 0);
    CHECK(memmap_overlap(&m, 0x85000000, 0x1000000) < 0);
    CHECK(memmap_overlap(&m, 0x84FFFFFF, 2) >= 0);

    uint64_t base, size;
    CHECK(memmap_largest_free(&m, 0x100000, &base, &size));
    CHECK_EQ(base, 0x8C300000u);
    CHECK_EQ(size, 0xBFF00000u - 0x8C300000u);

    /* Busy range covering the start of RAM, and nested/overlapping ranges. */
    struct memmap m2;
    memset(&m2, 0, sizeof(m2));
    m2.nram = 1;
    m2.ram[0].base = 0x1000;
    m2.ram[0].size = 0x10000;
    memmap_add_busy(&m2, 0x0, 0x3000, "a");
    memmap_add_busy(&m2, 0x2000, 0x4000, "b");
    memmap_add_busy(&m2, 0x9000, 0x1000, "c");
    CHECK(memmap_largest_free(&m2, 0x1000, &base, &size));
    CHECK_EQ(base, 0xA000);
    CHECK_EQ(size, 0x7000);

    /*
     * Surnia as seen on hardware: LK reports two touching 512 MiB banks, in
     * any order, plus the stock Styx reservations. The free range must cross
     * the bank boundary at 0xA0000000.
     */
    struct dt_info d3;
    memset(&d3, 0, sizeof(d3));
    d3.nram = 3;
    d3.ram[0].base = 0xA0000000; d3.ram[0].size = 0x20000000;
    d3.ram[1].base = 0x80000000; d3.ram[1].size = 0x20000000;
    d3.ram[2].base = 0x90000000; d3.ram[2].size = 0;      /* empty bank ignored */
    const uint64_t rsv[][2] = {{0x86000000, 0x800000}, {0x86800000, 0x5500000}, {0x8BD00000, 0x600000},
                               {0x83000000, 0x1400000}, {0xAEFF1000, 0x2000}, {0xAEFF3000, 0xD000},
                               {0xAF000000, 0x80000}};
    for (unsigned i = 0; i < sizeof(rsv) / sizeof(rsv[0]); i++) {
        d3.rsv[i].base = rsv[i][0];
        d3.rsv[i].size = rsv[i][1];
        d3.rsv[i].label[0] = 'r';
        d3.nrsv++;
    }
    struct memmap m3;
    memmap_init(&m3, &d3);
    CHECK_EQ(m3.nram, 1);
    CHECK_EQ(m3.ram[0].base, 0x80000000u);
    CHECK_EQ(m3.ram[0].size, 0x40000000u);
    CHECK(memmap_in_ram(&m3, 0x9FFFF000, 0x2000));     /* spans the bank edge */
    memmap_add_busy(&m3, 0x80008000, 0x40000, "shim");
    memmap_add_busy(&m3, 0xBFF00000, 0x100000, "plog");
    CHECK(memmap_largest_free(&m3, 0x100000, &base, &size));
    CHECK_EQ(base, 0x8C300000u);
    CHECK_EQ(size, 0xAEF00000u - 0x8C300000u);           /* 556 MiB, as dtinfo predicted */
    free(b);
}

static void test_fb_logo(void)
{
    static const uint8_t l[8 + 6] = { 'L', 'O', 'G', 'O', 3, 0, 2, 0, 255, 0, 7, 1, 2, 3 };
    uint8_t buf[8 * 4 * 4] = { 0 };
    struct fb fb;
    CHECK_EQ(fb_setup(&fb, buf, 8, 4, 32, 4, 0x03020001), 0);
    CHECK_EQ(fb_logo(&fb, l, sizeof l), 0);
    CHECK_EQ(fb_get(&fb, 2, 1), C_WHITE);           /* (8-3)/2, (4-2)/2 */
    CHECK_EQ(fb_get(&fb, 4, 1), RGB(7, 7, 7));
    CHECK_EQ(fb_get(&fb, 4, 2), RGB(3, 3, 3));
    CHECK_EQ(fb_get(&fb, 5, 2), C_BLACK);
    CHECK_EQ(fb_logo(&fb, l, sizeof l - 1), -1);
    CHECK_EQ(fb_logo(&fb, 0, 0), -1);
    CHECK_EQ(fb_setup(&fb, buf, 2, 4, 8, 4, 0x03020001), 0);
    CHECK_EQ(fb_logo(&fb, l, sizeof l), -1);        /* wider than the screen */
}

static void test_fb_formats(void)
{
    uint8_t buf[64 * 4 * 4];
    struct fb fb;

    /* RGB888 stored B,G,R (unpack ELEM0=B, ELEM1=G, ELEM2=R). */
    CHECK_EQ(fb_setup(&fb, buf, 8, 4, 8 * 3, 3, 0x00020001), 0);
    memset(buf, 0, sizeof(buf));
    fb_fill(&fb, 1, 1, 1, 1, C_RED);
    uint8_t *p = buf + 1 * 24 + 3;
    CHECK(p[0] == 0 && p[1] == 0 && p[2] == 255);
    CHECK_EQ(fb_get(&fb, 1, 1), C_RED);
    CHECK_EQ(fb_get(&fb, 0, 0), C_BLACK);

    /* RGB888 stored R,G,B. */
    CHECK_EQ(fb_setup(&fb, buf, 8, 4, 8 * 3, 3, 0x00010002), 0);
    fb_fill(&fb, 0, 0, 8, 4, RGB(1, 2, 3));
    CHECK(buf[0] == 1 && buf[1] == 2 && buf[2] == 3);

    /* XRGB8888 (B,G,R,A in memory), word stores. */
    CHECK_EQ(fb_setup(&fb, buf, 8, 4, 32, 4, 0x03020001), 0);
    fb_fill(&fb, 0, 0, 8, 4, C_BLUE);
    CHECK(buf[0] == 255 && buf[1] == 0 && buf[2] == 0 && buf[3] == 255);
    CHECK_EQ(fb_get(&fb, 7, 3), C_BLUE);

    /* RGB565, red in the high bits (ELEM0 = B). */
    CHECK_EQ(fb_setup(&fb, buf, 8, 4, 16, 2, 0x00020001), 0);
    fb_fill(&fb, 0, 0, 1, 1, C_RED);
    CHECK(buf[0] == 0x00 && buf[1] == 0xF8);
    CHECK_EQ(fb_get(&fb, 0, 0), RGB(248, 0, 0));
    CHECK_EQ(fb_setup(&fb, buf, 8, 4, 16, 2, 0x00010002), 0);
    fb_fill(&fb, 0, 0, 1, 1, C_RED);
    CHECK(buf[0] == 0x1F && buf[1] == 0x00);

    /* Refusals: duplicate components, missing colour, short stride, bad cpp. */
    CHECK(fb_setup(&fb, buf, 8, 4, 24, 3, 0x00010101) != 0);
    CHECK(fb_setup(&fb, buf, 8, 4, 32, 4, 0x03030001) != 0);
    CHECK(fb_setup(&fb, buf, 8, 4, 23, 3, 0x00020001) != 0);
    CHECK(fb_setup(&fb, buf, 8, 4, 64, 5, 0x00020001) != 0);

    /* Clipping: fills past the edge must not write outside the buffer. */
    uint8_t guard[3 * 4 * 4 + 16];
    memset(guard, 0xAA, sizeof(guard));
    CHECK_EQ(fb_setup(&fb, guard, 4, 4, 12, 3, 0x00020001), 0);
    fb_fill(&fb, 2, 2, 100, 100, C_WHITE);
    fb_glyph(&fb, 3, 3, 'W', 4, C_WHITE, C_BLACK);
    for (size_t i = 48; i < sizeof(guard); i++)
        CHECK(guard[i] == 0xAA);
}

static void test_font(void)
{
    int empty = 0, dup = 0;
    for (int i = 1; i < 95; i++) {
        int bits = 0;
        for (int r = 0; r < 8; r++)
            bits |= font8x8[i][r];
        if (!bits)
            empty++;
        for (int j = i + 1; j < 95; j++)
            if (!memcmp(font8x8[i], font8x8[j], 8)) {
                dup++;
                fprintf(stderr, "glyphs '%c' and '%c' are identical\n", 0x20 + i, 0x20 + j);
            }
    }
    CHECK_EQ(empty, 0);
    CHECK_EQ(dup, 0);
}

static void test_console(void)
{
    static uint8_t buf[540 * 3 * 960];
    struct fb fb;
    static struct console c;
    CHECK_EQ(fb_setup(&fb, buf, 540, 960, 540 * 3, 3, 0x00020001), 0);
    con_init(&c, &fb, 4, 160, 532, 796, 2);
    CHECK_EQ(c.cols, 33);
    CHECK_EQ(c.rows, 49);

    con_write(&c, "abc\n", 4);
    CHECK(c.text[0][0] == 'a' && c.text[0][2] == 'c');
    CHECK_EQ(c.cy, 1);
    /* 40 characters wrap onto a second line. */
    for (int i = 0; i < 40; i++)
        con_putc(&c, (char)('A' + i % 26));
    CHECK_EQ(c.cy, 2);
    CHECK_EQ(c.cx, 7);
    CHECK(c.text[2][0] == 'A' + 33 % 26);
    /* Filling past the last row scrolls by a third and keeps the newest text. */
    char line[16];
    for (int i = 0; i < 60; i++) {
        int n = k_snprintf(line, sizeof(line), "line %d\n", i);
        con_write(&c, line, (uint32_t)n);
    }
    CHECK(c.cy < c.rows);
    CHECK(!strncmp(c.text[c.cy - 1], "line 59", 7));
    /* The glyph pixels really are on the framebuffer: 'l' of "line 59". */
    uint32_t y = 160 + (c.cy - 1) * 16;
    int lit = 0;
    for (uint32_t yy = y; yy < y + 16; yy++)
        for (uint32_t xx = 4; xx < 20; xx++)
            lit += fb_get(&fb, xx, yy) != C_BLACK;
    CHECK(lit > 10);
}

static void test_plog(void)
{
    static uint32_t region[16384]; /* 64 KiB */
    struct plog p;
    char out[256];

    memset(region, 0x5A, sizeof(region));
    plog_init(&p, region, sizeof(region));
    CHECK(p.prev == NULL);
    CHECK_EQ(p.cur->boot_count, 1);
    plog_write(&p, "hello\n", 6);
    plog_set_flags(&p, PLOG_F_REBOOT, 0x77665500);

    plog_init(&p, region, sizeof(region)); /* "reboot" */
    CHECK(p.prev != NULL);
    CHECK_EQ(p.prev->boot_count, 1);
    CHECK_EQ(p.prev->flags, PLOG_F_REBOOT);
    CHECK_EQ(p.prev->reason, 0x77665500);
    CHECK_EQ(p.cur->boot_count, 2);
    CHECK((void *)p.cur != (void *)p.prev);
    uint32_t n = plog_tail(p.prev, p.prev_data, out, sizeof(out));
    CHECK(n == 6 && !memcmp(out, "hello\n", 6));
    plog_write(&p, "second", 6);

    plog_init(&p, region, sizeof(region));
    CHECK_EQ(p.prev->boot_count, 2);
    CHECK_EQ(p.cur->boot_count, 3);
    CHECK((void *)p.cur == (void *)region); /* boot 1's slot is reused */
    n = plog_tail(p.prev, p.prev_data, out, sizeof(out));
    CHECK(n == 6 && !memcmp(out, "second", 6));

    /* Ring wrap: only the newest `capacity` bytes survive, in order. */
    uint32_t cap = p.cur->capacity;
    for (uint32_t i = 0; i < cap + 100; i++) {
        char ch = (char)('a' + i % 26);
        plog_write(&p, &ch, 1);
    }
    n = plog_tail(p.cur, p.cur_data, out, 26);
    CHECK_EQ(n, 26);
    uint32_t last = cap + 100 - 1;
    CHECK(out[25] == (char)('a' + last % 26));
    CHECK(out[0] == (char)('a' + (last - 25) % 26));

    /* A damaged header is not taken for a previous log. */
    region[0] ^= 1;
    region[(sizeof(region) / 2) / 4] ^= 1;
    plog_init(&p, region, sizeof(region));
    CHECK(p.prev == NULL);
    CHECK_EQ(p.cur->boot_count, 1);
}

static void test_payload(void)
{
    size_t len;
    unsigned char *b = load("payload.bin", &len);
    struct payload pl;
    struct payload_entry e;

    CHECK_EQ(payload_open(&pl, b, (uint32_t)len), 0);
    CHECK_EQ(pl.count, 2);
    CHECK_EQ(payload_find(&pl, "config", &e), 0);
    CHECK(e.crc_ok);
    CHECK_EQ(payload_find(&pl, "build-info", &e), 0);
    CHECK(!memcmp(e.data, "surnia shim test\n", 17));
    CHECK(payload_find(&pl, "kernelcache", &e) != 0);

    struct shim_config cfg;
    config_defaults(&cfg);
    payload_find(&pl, "config", &e);
    int unknown = config_parse(&cfg, (const char *)e.data, e.size);
    CHECK_EQ(cfg.deadline_s, 42);
    CHECK_EQ(cfg.vibrate, 0);
    CHECK_EQ(cfg.prev_log_lines, 5); /* "  prev_log_lines = 5": spaces are trimmed */
    CHECK_EQ(unknown, 2);            /* bogus=1, noequals */

    CHECK_EQ(payload_open(&pl, b, (uint32_t)len - 1), PAYLOAD_EBOUNDS);
    b[0] ^= 1;
    CHECK_EQ(payload_open(&pl, b, (uint32_t)len), PAYLOAD_EMAGIC);
    free(b);

    b = load("payload-bad.bin", &len);
    CHECK_EQ(payload_open(&pl, b, (uint32_t)len), 0);
    CHECK_EQ(payload_find(&pl, "config", &e), PAYLOAD_ECRC);
    CHECK_EQ(payload_find(&pl, "build-info", &e), 0);
    free(b);

    struct shim_config c2;
    config_defaults(&c2);
    const char *t = "deadline=0\r\nprev_log_lines=7\ndeadline=99999999999\n";
    CHECK_EQ(config_parse(&c2, t, (uint32_t)strlen(t)), 1);
    CHECK_EQ(c2.deadline_s, 0);
    CHECK_EQ(c2.prev_log_lines, 7);

    /* Milestone 2 keys; bootargs keeps its spaces and '=' signs. */
    config_defaults(&c2);
    CHECK(c2.xnu == 1 && c2.xnu_wait_s == 5 && c2.watchdog_s == 0 && !strcmp(c2.bootargs, "-v"));
    t = "xnu=0\nxnu_wait = 2\nwatchdog=7\nbootargs = -v serial=3 debug=0x8  # comment\n";
    CHECK_EQ(config_parse(&c2, t, (uint32_t)strlen(t)), 0);
    CHECK(c2.xnu == 0 && c2.xnu_wait_s == 2 && c2.watchdog_s == 7);
    CHECK(!strcmp(c2.bootargs, "-v serial=3 debug=0x8"));
    static char longargs[400];
    memcpy(longargs, "bootargs=", 9);
    memset(longargs + 9, 'y', 300);
    CHECK_EQ(config_parse(&c2, longargs, (uint32_t)strlen(longargs)), 0);
    CHECK_EQ(strlen(c2.bootargs), 255u);

    /* peek keys take hex; numbers are exact to 32 bits. */
    config_defaults(&c2);
    CHECK(!c2.peek[0] && !c2.peek[3]);
    t = "peek=0x81160b80\npeek2=0X8116ABcd\npeek4=4294967295\npeek3=0x\n";
    CHECK_EQ(config_parse(&c2, t, (uint32_t)strlen(t)), 1);   /* "0x" alone is not a number */
    CHECK(c2.peek[0] == 0x81160b80u && c2.peek[1] == 0x8116abcdu && c2.peek[2] == 0 && c2.peek[3] == 0xFFFFFFFFu);
    t = "peek=4294967296\npeek=0x123456789\npeek=0xfg\ndeadline=429496730\n";
    CHECK_EQ(config_parse(&c2, t, (uint32_t)strlen(t)), 3);
    CHECK(c2.peek[0] == 0x81160b80u && c2.deadline_s == 429496730u);
    CHECK_EQ(c2.fill, 0u);
    t = "fill=0x5a5a5a5a\n";
    CHECK_EQ(config_parse(&c2, t, (uint32_t)strlen(t)), 0);
    CHECK_EQ(c2.fill, 0x5a5a5a5au);
    config_defaults(&c2);
    CHECK_EQ(c2.video_display, 1u);                        /* graphics, as iBoot passes */
    t = "video_display=0\n";
    CHECK_EQ(config_parse(&c2, t, (uint32_t)strlen(t)), 0);
    CHECK_EQ(c2.video_display, 0u);
}

static void mk_snapshot(struct mdp_snapshot *s)
{
    memset(s, 0, sizeof(*s));
    s->clocks_on = 1;
    s->hw_version = 0x10060000;
    s->ctl0_layer0 = 1u << 9;         /* RGB0 staged at the base stage */
    s->ctl0_op = 0;                   /* video mode */
    s->intf1_timing_en = 1;
    struct mdp_pipe_regs *p = &s->pipe[MDP_RGB0];
    p->src_size = (960u << 16) | 540;
    p->src_img_size = p->src_size;
    p->out_size = p->src_size;
    p->src0_addr = 0x83000000;
    p->stride_a = 540 * 3;
    p->src_format = (2u << 9) | (2u << 12) | (1u << 17) | 0x3F; /* cpp 3, tight */
    p->src_unpack = 0x00020001;
    /* An unstaged DMA pipe with a smaller surface. */
    struct mdp_pipe_regs *d = &s->pipe[MDP_DMA0];
    d->src_size = (100u << 16) | 100;
    d->src0_addr = 0x84000000;
    d->stride_a = 400;
    d->src_format = 3u << 9;
    d->src_unpack = 0x03020001;
}

/* Moving the scanout from LK's RGB0 to VIG0 for scaling (mdp_vig_plan). */
static void test_mdp_vig_plan(void)
{
    struct mdp_scanout so = { 0 };
    so.pipe = MDP_RGB0;
    so.timing_engine_on = 1;
    struct mdp_vig_plan p;
    /* LK: RGB0 at mixer stage 2 (STAGE0), blocks 0-2 for RGB0 (client 7). */
    uint32_t layer0 = 2u << 9;
    uint32_t w[MDP_SMP_REGS] = { 0x070707, 0, 0 }, r[MDP_SMP_REGS] = { 0x070707, 0, 0 };
    CHECK_EQ(mdp_vig_plan(&so, layer0, w, r, &p), 0);
    CHECK_EQ(p.stage, 2);
    CHECK_EQ(p.from_blocks, 3);
    CHECK_EQ(p.blocks, 3);                      /* as many as LK gave RGB0 */
    CHECK_EQ(p.layer0, 2u);                     /* VIG0 at stage 2, RGB0 off */
    CHECK_EQ(p.alloc_w[0], 0x070707);           /* RGB0 keeps its blocks */
    CHECK_EQ(p.alloc_w[1], 0x010101);           /* blocks 3-5 to VIG0 (client 1) */
    CHECK_EQ(p.alloc_r[1], 0x010101);
    CHECK_EQ(p.alloc_w[2], 0);
    CHECK_EQ(w[1], 0);                          /* inputs untouched */

    /* One RGB0 block: VIG0 still gets two. Other bits of LAYER0 kept. */
    w[0] = r[0] = 0x000007;
    CHECK_EQ(mdp_vig_plan(&so, layer0 | (1u << 24), w, r, &p), 0);
    CHECK_EQ(p.blocks, 2);
    CHECK_EQ(p.alloc_w[0], 0x010107);
    CHECK_EQ(p.layer0, (1u << 24) | 2u);

    /* Only block 7 free (block 8 of register 2 does not exist). */
    w[0] = r[0] = 0x070707;
    w[1] = r[1] = 0x040404;
    w[2] = r[2] = 0x000008;
    CHECK_EQ(mdp_vig_plan(&so, layer0, w, r, &p), 0);
    CHECK_EQ(p.blocks, 1);
    CHECK_EQ(p.alloc_w[2], 0x000108);
    /* A block free for writes but not reads is not free. */
    r[2] = 0x000408;
    CHECK_EQ(mdp_vig_plan(&so, layer0, w, r, &p), MDP_VIG_NO_FREE);

    /* Refusals. */
    w[0] = r[0] = 0x070707;
    w[1] = r[1] = w[2] = r[2] = 0;
    CHECK_EQ(mdp_vig_plan(&so, layer0 | 1u, w, r, &p), MDP_VIG_BUSY);      /* VIG0 staged */
    w[1] = 0x01;
    CHECK_EQ(mdp_vig_plan(&so, layer0, w, r, &p), MDP_VIG_BUSY);           /* VIG0 holds a block */
    w[1] = 0;
    CHECK_EQ(mdp_vig_plan(&so, 0, w, r, &p), MDP_VIG_NOT_RGB);             /* RGB0 not staged */
    so.cmd_mode = 1;
    CHECK_EQ(mdp_vig_plan(&so, layer0, w, r, &p), MDP_VIG_NOT_RGB);        /* command mode */
    so.cmd_mode = 0;
    so.pipe = MDP_DMA0;
    CHECK_EQ(mdp_vig_plan(&so, 1u << 18, w, r, &p), MDP_VIG_NOT_RGB);
    so.pipe = MDP_RGB0;
    w[0] = r[0] = 0x080808;                                                 /* no RGB0 (7) block */
    CHECK_EQ(mdp_vig_plan(&so, layer0, w, r, &p), MDP_VIG_NO_SMP);
}

static void test_mdp_pick(void)
{
    size_t len;
    unsigned char *b = load("downstream.dtb", &len);
    struct dt_info dt;
    struct memmap m;
    dt_parse(b, (uint32_t)len, &dt);
    memmap_init(&m, &dt);

    struct mdp_snapshot s;
    struct mdp_scanout so;
    mk_snapshot(&s);
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), 0);
    CHECK_EQ(so.pipe, MDP_RGB0);
    CHECK_EQ(so.addr, 0x83000000u);
    CHECK_EQ(so.width, 540);
    CHECK_EQ(so.height, 960);
    CHECK_EQ(so.cpp, 3);
    CHECK_EQ(so.stride, 1620);
    CHECK(so.staged && !so.cmd_mode && so.timing_engine_on);

    /* Source offset (SRC_XY) moves the first visible pixel. */
    s.pipe[MDP_RGB0].src_xy = (2u << 16) | 4;
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), 0);
    CHECK_EQ(so.addr, 0x83000000u + 2 * 1620 + 4 * 3);
    s.pipe[MDP_RGB0].src_xy = 0;

    s.ctl0_op = 1u << 17;
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), 0);
    CHECK(so.cmd_mode);

    /* Unstaged pipes still work when nothing is staged; the largest wins. */
    s.ctl0_layer0 = 0;
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), 0);
    CHECK_EQ(so.pipe, MDP_RGB0);
    s.ctl0_layer0 = 1u << 18; /* DMA0 staged instead */
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), 0);
    CHECK_EQ(so.pipe, MDP_DMA0);
    CHECK_EQ(so.cpp, 4);

    mk_snapshot(&s);
    s.pipe[MDP_RGB0].op_mode = 1; /* BWC: compressed */
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), 0);
    CHECK_EQ(so.pipe, MDP_DMA0);

    mk_snapshot(&s);
    s.pipe[MDP_RGB0].src0_addr = 0x40000000; /* not RAM */
    s.pipe[MDP_DMA0].src0_addr = 0;
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), MDP_PICK_NONE);
    CHECK_EQ(mdp_pick_scanout(&s, NULL, &so), MDP_PICK_NONE);

    mk_snapshot(&s);
    s.pipe[MDP_RGB0].stride_a = 1000; /* shorter than a row */
    s.pipe[MDP_DMA0].src0_addr = 0;
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), MDP_PICK_NONE);

    mk_snapshot(&s);
    s.clocks_on = 0;
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), MDP_PICK_NO_CLOCKS);
    mk_snapshot(&s);
    s.hw_version = 0x20000000;
    CHECK_EQ(mdp_pick_scanout(&s, &m, &so), MDP_PICK_BAD_HW);
    free(b);
}

/* Simulated boot screen, the way the shim lays it out on the 540x960 panel. */
static void render_screen(void)
{
    static uint8_t buf[540 * 3 * 960];
    static struct console c;
    struct fb fb;
    memset(buf, 0x20, sizeof(buf)); /* stands in for LK's splash */
    fb_setup(&fb, buf, 540, 960, 1620, 3, 0x00020001);
    uint32_t y = fb_draw_calibration(&fb);
    fb_text(&fb, 4, y, "#3 up   12s reboot in  588s ", 2, C_WHITE, RGB(0, 0, 90));
    uint32_t top = y + 16 + 6;
    con_init(&c, &fb, 4, top, 532, 960 - top - 4, 2);
    static const struct { enum con_color col; const char *s; } lines[] = {
        { CON_TITLE, "surnia shim m1-20261213  boot #3\n" },
        { CON_NORMAL, "LK handoff r0=00000000 r1=00000000 r2=81e00000\n" },
        { CON_NORMAL, "MIDR 410fd034 MPIDR 80000000\n" },
        { CON_GOOD, "DTB ok: Motorola Moto E 2015 LTE\n" },
        { CON_NORMAL, "RAM 80000000 +40000000 (1024 MiB)\n" },
        { CON_DIM, "rsv 83000000 +02000000 cont_splash_mem\n" },
        { CON_GOOD, "FB RGB0 @83000000 540x960 stride 1620 cpp 3\n" },
        { CON_BAD, "*** data abort at pc 80008d60\n" },
        { CON_WARN, "deadline of 600s reached\n" },
        { CON_TITLE, "hold V+ fastboot | hold V- recovery\n" },
        { CON_DIM, "the quick brown fox jumps over the lazy dog\n" },
        { CON_DIM, "THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG\n" },
        { CON_DIM, "0123456789 !\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~\n" },
    };
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        con_set_color(&c, lines[i].col);
        con_write(&c, lines[i].s, (uint32_t)strlen(lines[i].s));
    }

    /* Calibration self-checks: bar colours, ramp ends, frame. */
    uint32_t bar_h = 960 / 12;
    CHECK_EQ(fb_get(&fb, 540 / 16 - 20, bar_h - 4), C_WHITE);
    CHECK_EQ(fb_get(&fb, 540 * 3 / 16 + 20, bar_h - 4), C_RED);
    CHECK_EQ(fb_get(&fb, 540 * 7 / 16, bar_h - 4), C_BLUE);
    CHECK_EQ(fb_get(&fb, 2, bar_h + 4), C_BLACK); /* ramp: 2*255/539 = 0 */
    CHECK_EQ(fb_get(&fb, 537, bar_h + 4), RGB(254, 254, 254)); /* 537*255/539 = 254 */
    CHECK_EQ(fb_get(&fb, 0, 500), C_ORANGE);
    CHECK_EQ(fb_get(&fb, 539, 959), C_ORANGE);

    char path[512];
    snprintf(path, sizeof(path), "%s/screen.ppm", fixture_dir);
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n540 960\n255\n");
    for (uint32_t yy = 0; yy < 960; yy++)
        for (uint32_t xx = 0; xx < 540; xx++) {
            uint32_t v = fb_get(&fb, xx, yy);
            unsigned char px[3] = { (unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v };
            fwrite(px, 1, 3, f);
        }
    fclose(f);
}


/* ---------------- XNU loader (macho, adt, xnu_prep) ---------------- */

static void put32(uint8_t *b, uint32_t off, uint32_t v)
{
    st_le32(b + off, v);
}

/* Mach-O: header, __TEXT (file-backed), __DATA (partly bss), LC_UNIXTHREAD. */
static uint32_t make_macho(uint8_t *b, uint32_t pc)
{
    memset(b, 0, 0x3000);
    put32(b, 0, 0xFEEDFACE);
    put32(b, 4, 12);
    put32(b, 8, 9);
    put32(b, 12, 2);
    put32(b, 16, 3);
    put32(b, 20, 56 + 56 + 8 + 8 + 17 * 4);
    uint32_t o = 28;
    put32(b, o, 1); put32(b, o + 4, 56); memcpy(b + o + 8, "__TEXT", 6);
    put32(b, o + 24, 0x80001000); put32(b, o + 28, 0x1000); put32(b, o + 32, 0x1000); put32(b, o + 36, 0x1000);
    o += 56;
    put32(b, o, 1); put32(b, o + 4, 56); memcpy(b + o + 8, "__DATA", 6);
    put32(b, o + 24, 0x80002000); put32(b, o + 28, 0x3000); put32(b, o + 32, 0x2000); put32(b, o + 36, 0x1000);
    o += 56;
    put32(b, o, 5); put32(b, o + 4, 8 + 8 + 17 * 4); put32(b, o + 8, 1); put32(b, o + 12, 17);
    put32(b, o + 16 + 15 * 4, pc);
    return 0x3000;
}

static void test_macho(void)
{
    static uint8_t b[0x3000];
    struct macho_image k;
    uint32_t n = make_macho(b, 0x80001100);
    CHECK_EQ(macho_parse(b, n, &k), 0);
    CHECK_EQ(k.nseg, 2);
    CHECK_EQ(k.entry, 0x80001100u);
    CHECK_EQ(k.vm_lo, 0x80001000u);
    CHECK_EQ(k.vm_hi, 0x80005000u);
    CHECK(!strcmp(k.seg[1].name, "__DATA") && k.seg[1].filesize == 0x1000 && k.seg[1].vmsize == 0x3000);

    CHECK_EQ(macho_parse(b, 20, &k), MACHO_EMAGIC);
    put32(b, 4, 7);
    CHECK_EQ(macho_parse(b, n, &k), MACHO_ECPU);
    make_macho(b, 0x80001100);
    CHECK_EQ(macho_parse(b, 0x2800, &k), MACHO_EBOUNDS);         /* __DATA file data cut off */
    put32(b, 28 + 56 + 36, 0x4000);                                /* filesize > vmsize */
    CHECK_EQ(macho_parse(b, n, &k), MACHO_EBOUNDS);
    make_macho(b, 0x80001100);
    put32(b, 28 + 112 + 8, 9);                                     /* unknown thread flavor */
    CHECK_EQ(macho_parse(b, n, &k), MACHO_ENOENTRY);
    make_macho(b, 0x80001100);
    put32(b, 28 + 112 + 4, 0x10000);                               /* command runs past sizeofcmds */
    CHECK_EQ(macho_parse(b, n, &k), MACHO_EBOUNDS);
}

struct tb { uint8_t b[16384]; uint32_t n; };

static void tb_node(struct tb *t, uint32_t nprops, uint32_t nchildren)
{
    put32(t->b, t->n, nprops);
    put32(t->b, t->n + 4, nchildren);
    t->n += 8;
}

static void tb_prop(struct tb *t, const char *name, const void *v, uint32_t len, int placeholder)
{
    memset(t->b + t->n, 0, 32);
    memcpy(t->b + t->n, name, strlen(name));
    put32(t->b, t->n + 32, len | (placeholder ? ADT_PLACEHOLDER : 0));
    if (v)
        memcpy(t->b + t->n + 36, v, len);
    else
        memset(t->b + t->n + 36, 0, len);
    t->n += 36 + ((len + 3) & ~3u);
}

/* A cut-down N94AP tree: the nodes and properties xnu_fix_dt edits. */
static uint32_t make_adt(struct tb *t)
{
    memset(t, 0, sizeof(*t));
    tb_node(t, 2, 8);
    tb_prop(t, "name", "device-tree", 12, 0);
    tb_prop(t, "secure-root-prefix", "md", 3, 0);         /* as on N94 */
    tb_node(t, 6, 1);                                     /* /chosen */
    tb_prop(t, "name", "chosen", 7, 0);
    tb_prop(t, "display-scale", NULL, 4, 0);              /* 0 until iBoot fills it */
    tb_prop(t, "unique-chip-id", NULL, 8, 0);
    tb_prop(t, "debug-enabled", NULL, 4, 0);
    tb_prop(t, "nvram-proxy-data", NULL, 0x400, 0);
    tb_prop(t, "random-seed", NULL, 6, 0);
    tb_node(t, 17, 0);                                    /* /chosen/memory-map */
    char nm[32];
    for (int i = 15; i >= 0; i--) {                       /* stored out of order, as in N94AP */
        snprintf(nm, sizeof(nm), "MemoryMapReserved-%d", i);
        tb_prop(t, nm, NULL, 8, 0);
    }
    tb_prop(t, "name", "memory-map", 11, 0);
    tb_node(t, 1, 1);                                     /* /cpus */
    tb_prop(t, "name", "cpus", 5, 0);
    tb_node(t, 7, 0);                                     /* /cpus/cpu0 */
    tb_prop(t, "name", "cpu0", 5, 0);
    const char *f[] = { "timebase-frequency", "clock-frequency", "bus-frequency", "memory-frequency",
                        "peripheral-frequency", "fixed-frequency" };
    for (int i = 0; i < 6; i++)
        tb_prop(t, f[i], NULL, 4, 0);
    tb_node(t, 2, 0);
    tb_prop(t, "name", "memory", 7, 0);
    tb_prop(t, "reg", NULL, 8, 0);
    tb_node(t, 2, 0);
    tb_prop(t, "name", "vram", 5, 0);
    tb_prop(t, "reg", NULL, 8, 0);
    tb_node(t, 2, 0);
    tb_prop(t, "name", "pram", 5, 0);
    tb_prop(t, "reg", NULL, 8, 0);
    tb_node(t, 2, 0);
    tb_prop(t, "name", "placeholder-test", 17, 0);
    tb_prop(t, "macro", "x", 2, 1);
    tb_node(t, 3, 0);                                     /* /defaults, as on N94 */
    tb_prop(t, "kern.hibernation_min_processes", "\4\0\0", 4, 0);
    tb_prop(t, "name", "defaults", 9, 0);
    tb_prop(t, "content-protect", NULL, 0, 0);
    tb_node(t, 1, 1);                                     /* /arm-io */
    tb_prop(t, "name", "arm-io", 7, 0);
    tb_node(t, 2, 0);                                     /* /arm-io/clcd */
    tb_prop(t, "name", "clcd", 5, 0);
    tb_prop(t, "dot-pitch", NULL, 4, 0);
    return t->n;
}

static void test_adt(void)
{
    static struct tb t;
    uint32_t n = make_adt(&t);
    struct adt a;
    CHECK_EQ(adt_open(&a, t.b, n + 100), 0);
    CHECK_EQ(a.size, n);
    CHECK_EQ(adt_find(&a, "/"), 0);
    int mm = adt_find(&a, "/chosen/memory-map");
    CHECK(mm > 0);
    CHECK(adt_find(&a, "/cpus/cpu0") > 0);
    CHECK(adt_find(&a, "/vram") > 0);
    CHECK_EQ(adt_find(&a, "/cpus/cpu1"), ADT_ENOENT);
    CHECK_EQ(adt_find(&a, "/chose"), ADT_ENOENT);              /* no prefix matches */
    int ph = adt_find(&a, "/placeholder-test");
    int pp = adt_prop(&a, ph, "macro");
    CHECK(pp > 0 && adt_prop_len(&a, pp) == 2);               /* placeholder bit masked */

    CHECK_EQ(adt_set_u32x2(&a, mm, "MemoryMapReserved-3", 0x11, 0x22), 0);
    CHECK_EQ(adt_set(&a, mm, "MemoryMapReserved-3", "123456789", 9), ADT_ESIZE);
    CHECK_EQ(adt_rename(&a, mm, "MemoryMapReserved-3", "Kernel-__TEXT"), 0);
    int kt = adt_prop(&a, mm, "Kernel-__TEXT");
    CHECK(kt > 0 && ld_le32(adt_prop_value(&a, kt) + 4) == 0x22);
    CHECK_EQ(adt_prop(&a, mm, "MemoryMapReserved-3"), ADT_ENOENT);
    CHECK_EQ(adt_rename(&a, mm, "Kernel-__TEXT", "a-name-that-is-thirty-two-chars!"), ADT_ESIZE);
    CHECK_EQ(adt_rename(&a, ph, "macro", "resolved"), 0);
    CHECK_EQ(ld_le32(t.b + adt_prop(&a, ph, "resolved") + 32), 2u);   /* placeholder bit cleared */
    CHECK_EQ(adt_open(&a, t.b, n), 0);                                  /* still a valid tree */

    CHECK(adt_open(&a, t.b, n - 1) < 0);                      /* truncated anywhere: refused */
    CHECK(adt_open(&a, t.b, 40) < 0);
    put32(t.b, 4, 0x7FFFFFFF);                                /* absurd child count */
    CHECK(adt_open(&a, t.b, n) < 0);
}

static struct dt_info styx_d;

static const struct dt_info *styx_dt(void)
{
    struct dt_info *dp = &styx_d;
    struct dt_info d;
    memset(&d, 0, sizeof(d));
    d.nram = 2;
    d.ram[0].base = 0x80000000; d.ram[0].size = 0x20000000;
    d.ram[1].base = 0xA0000000; d.ram[1].size = 0x20000000;
    const uint64_t rsv[][2] = {{0x86000000, 0x800000}, {0x86800000, 0x5500000}, {0x8BD00000, 0x600000},
                               {0x83000000, 0x1400000}, {0xAEFF1000, 0x2000}, {0xAEFF3000, 0xD000},
                               {0xAF000000, 0x80000}};
    for (unsigned i = 0; i < sizeof(rsv) / sizeof(rsv[0]); i++) {
        d.rsv[i].base = rsv[i][0];
        d.rsv[i].size = rsv[i][1];
        d.nrsv++;
    }
    *dp = d;
    return dp;
}

static void styx_memmap(struct memmap *m)
{
    memmap_init(m, styx_dt());
    memmap_add_busy(m, 0x80008000, 0x40000, "shim");
    memmap_add_busy(m, 0x81000000, 0xE00000, "payload");
    memmap_add_busy(m, 0xBFF00000, 0x100000, "plog");
}

/* The big window: over tzlog/wdog_cpuctx/memreserve, and only over those. */
static void test_xnu_plan_hole(void)
{
    struct macho_image k;
    memset(&k, 0, sizeof(k));
    k.nseg = 1;
    k.seg[0].vmaddr = 0x80001000;
    k.seg[0].vmsize = k.seg[0].filesize = 0xDA7000;
    k.vm_lo = 0x80001000;
    k.vm_hi = 0x80DA8000;
    k.entry = 0x800860C8;
    struct memmap m;
    struct xnu_plan p;
    styx_memmap(&m);
    CHECK_EQ(xnu_plan_hole(&k, &m, 0x132B8, &p), 0);
    CHECK_EQ(p.phys_base, 0xA0000000u);
    CHECK_EQ(p.mem_size, 0x1FE00000u);
    CHECK_EQ(p.pram_phys, 0xBFE00000u);
    CHECK_EQ(p.pram_phys + p.pram_size, 0xBFF00000u);
    CHECK_EQ(p.entry_phys, 0xA00860C8u);
    CHECK_EQ(p.dt_phys, 0xA0DA8000u);
    CHECK_EQ(p.top, 0xA0DC0000u);
    CHECK_EQ(p.hole_phys, 0xAEFF1000u);
    CHECK_EQ(p.hole_phys + p.hole_size, 0xAF080000u);
    uint32_t sec = p.entry_phys & ~0xFFFFFu;
    CHECK(!(sec >= p.virt_base && sec < p.virt_base + p.mem_size));

    /* Anything else reserved in the window, below or above the hole: not this way. */
    memmap_add_busy(&m, 0xA8000000, 0x1000, "x");
    CHECK_EQ(xnu_plan_hole(&k, &m, 0x132B8, &p), XNU_ENOROOM);
    styx_memmap(&m);
    memmap_add_busy(&m, 0xAF080000, 0x1000, "x");
    CHECK_EQ(xnu_plan_hole(&k, &m, 0x132B8, &p), XNU_ENOROOM);
    styx_memmap(&m);
    memmap_add_busy(&m, 0xB8000000, 0x1000, "x");       /* a shorter window, still whole */
    CHECK_EQ(xnu_plan_hole(&k, &m, 0x132B8, &p), 0);
    CHECK_EQ(p.pram_phys + p.pram_size, 0xB8000000u);

    /* Only for a kernel that has the hook. */
    static uint8_t img[0xA0000];
    uint32_t w[4][2] = { { 0x80077e08u, 0xbe7af00bu }, { 0x80077e40u, 0xbe5ef00bu },
                         { 0x80083b08u, 0xf2416813u }, { 0x80083b0cu, 0xf6ca0100u } };
    k.seg[0].filesize = sizeof(img);
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(xnu_has_holeskip(img, sizeof(img), &k), 0);
        memcpy(img + (w[i][0] - k.seg[0].vmaddr), &w[i][1], 4);
    }
    CHECK_EQ(xnu_has_holeskip(img, sizeof(img), &k), 1);
}

static void test_xnu_plan(void)
{
    /* The real kernel's shape: 0x80001000-0x80da8000, entry 0x800860c8. */
    struct macho_image k;
    memset(&k, 0, sizeof(k));
    k.nseg = 1;
    strcpy(k.seg[0].name, "__TEXT");
    k.seg[0].vmaddr = 0x80001000;
    k.seg[0].vmsize = 0xDA7000;
    k.vm_lo = 0x80001000;
    k.vm_hi = 0x80DA8000;
    k.entry = 0x800860C8;

    struct memmap m;
    struct xnu_plan p;
    styx_memmap(&m);
    CHECK_EQ(xnu_plan(&k, &m, 0x132B8, 0, &p), 0);
    /* 0x8C300000 (556 MiB) would only allow 195 MiB; 0xAF100000 gives 270. */
    CHECK_EQ(p.phys_base, 0xAF100000u);
    CHECK_EQ(p.mem_size, 0x10D00000u);                  /* 270 MiB range less 1 MiB of /pram */
    CHECK_EQ(p.pram_phys, 0xBFE00000u);
    CHECK_EQ(p.pram_size, XNU_PRAM_SIZE);
    CHECK_EQ(p.pram_phys + p.pram_size, 0xBFF00000u);   /* ends where the range (and the shim's log) does */
    CHECK_EQ(p.virt_base, 0x80000000u);
    CHECK_EQ(p.entry_phys, 0xAF1860C8u);
    CHECK_EQ(p.dt_phys, 0xAFEA8000u);
    CHECK_EQ(p.args_phys, 0xAFEBC000u);
    CHECK_EQ(p.top, 0xAFEC0000u);
    CHECK_EQ(p.top % 0x4000u, 0u);
    uint32_t sec = p.entry_phys & ~0xFFFFFu;
    CHECK(!(sec >= p.virt_base && sec < p.virt_base + p.mem_size));

    /* With a RAM disk: after the device tree, page aligned, boot_args after it. */
    CHECK_EQ(xnu_plan(&k, &m, 0x132B8, 0x97E001, &p), 0);
    CHECK_EQ(p.dt_phys, 0xAFEA8000u);
    CHECK_EQ(p.rd_phys, 0xAFEBC000u);
    CHECK_EQ(p.rd_size, 0x97E001u);
    CHECK_EQ(p.args_phys, 0xAFEBC000u + 0x980000u);           /* 16 KiB layout pages */
    CHECK_EQ(p.top, p.args_phys + 0x4000u);
    CHECK_EQ(p.phys_base, 0xAF100000u);
    CHECK_EQ(xnu_plan(&k, &m, 0x132B8, 0x80000000u, &p), XNU_ENOROOM);

    /* iPhone-like RAM at 0x40000000: no collision possible, whole range used. */
    struct dt_info d;
    memset(&d, 0, sizeof(d));
    d.nram = 1;
    d.ram[0].base = 0x40000000; d.ram[0].size = 0x20000000;
    memmap_init(&m, &d);
    CHECK_EQ(xnu_plan(&k, &m, 0x132B8, 0, &p), 0);
    CHECK_EQ(p.phys_base, 0x40000000u);
    CHECK_EQ(p.mem_size, 0x1FF00000u);

    /* physBase == virtBase: identity and linear maps coincide, so it is allowed. */
    d.ram[0].base = 0x80000000;
    memmap_init(&m, &d);
    CHECK_EQ(xnu_plan(&k, &m, 0x132B8, 0, &p), 0);
    CHECK_EQ(p.phys_base, 0x80000000u);
    CHECK_EQ(p.mem_size, 0x1FF00000u);

    /* Not enough room anywhere. */
    d.ram[0].base = 0xA0000000; d.ram[0].size = 0x01000000;
    memmap_init(&m, &d);
    CHECK_EQ(xnu_plan(&k, &m, 0x132B8, 0, &p), XNU_ENOROOM);
    k.entry = 0x70000000;
    CHECK_EQ(xnu_plan(&k, &m, 0x132B8, 0, &p), XNU_EIMAGE);
}

/* xz --format=lzma --lzma1=preset=6,lc=3,lp=0,pb=2 of lzma_vec_data(): end-marker form. */
static const uint8_t lzma_vec[] = {
    0x5d,0x00,0x00,0x80,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x00,0x30,0x9a,
    0x0a,0x44,0xb1,0x4b,0x17,0xa7,0x8e,0x01,0xa7,0xd8,0x14,0xe6,0x85,0xb6,0x7a,0x1b,
    0x10,0xe8,0x61,0xf6,0xa0,0x89,0x6b,0xe1,0xd5,0x97,0x90,0x84,0xf6,0xf5,0x6c,0xf3,
    0x84,0x68,0xc4,0x1f,0xe9,0xbe,0x68,0x88,0x62,0xff,0x39,0x5d,0x03,0xc0,0xd1,0x3a,
    0xef,0xbe,0x57,0x5f,0x10,0xde,0x26,0xc1,0x91,0x82,0x58,0xc9,0x73,0xee,0x70,0x63,
    0xcc,0x23,0xa9,0x1e,0x65,0x0e,0xca,0x65,0x06,0x88,0xde,0xf3,0x1a,0x4c,0xe6,0x10,
    0x70,0x32,0xa6,0xfe,0x21,0xc1,0x14,0xa8,0x47,0x28,0x89,0xe2,0xe5,0x8a,0x1a,0x8a,
    0x4e,0xc4,0x27,0xe2,0xac,0xce,0xe1,0xfb,0x95,0x62,0x28,0x9e,0x4a,0x88,0xe8,0xf2,
    0xef,0x37,0xf9,0x2b,0x08,0xed,0xd0,0xfb,0xdb,0xde,0x0e,0x5c,0x08,0xad,0xdc,0xa2,
    0x9d,0xae,0x93,0xcf,0xd0,0x38,0x7c,0xc1,0x4f,0xde,0xbb,0xce,0x46,0x90,0xba,0x31,
    0xa1,0x8f,0xfb,0xd3,0xb7,0x56,0x25,0x0a,0xfb,0x79,0x77,0x18,0x7a,0x5d,0xb5,0x97,
    0xa8,0x18,0xc6,0xd4,0x69,0x5a,0x26,0x29,0xee,0x96,0xd5,0x9e,0x76,0x84,0x78,0x97,
    0x20,0xeb,0xe1,0xc2,0xa6,0xa3,0x1e,0x72,0x80,0x3b,0x6e,0x0d,0xd5,0x47,0xc6,0x5f,
    0x44,0x77,0x12,0x36,0xb3,0x09,0x4b,0x73,0x60,0x82,0x51,0xb6,0x58,0xf1,0x50,0xbb,
    0x41,0xd1,0x7d,0xb0,0xd1,0x6a,0xde,0xbc,0xc7,0xb5,0xc6,0x44,0x8a,0xa0,0xff,0xe9,
    0x67,0x06,0xe4,0x9f,0xb8,0x56,0x74,0xf5,0x0a,0xbb,0xf4,0xab,0x2b,0xc4,0x8c,0xee,
    0x8e,0xa2,0x09,0x92,0x18,0x88,0xbd,0x7a,0xf8,0xaf,0x73,0x8d,0x50,0x16,0x23,0xde,
    0xeb,0xdd,0x44,0x95,0x32,0x94,0x6e,0x90,0x83,0x1e,0x69,0xcf,0xa2,0x44,0x6b,0x43,
    0xe1,0x8b,0xbf,0x8a,0xbc,0x84,0x3a,0x53,0xf1,0x36,0xa8,0xb3,0x20,0x09,0x6d,0xec,
    0x27,0x48,0x29,0x1b,0x16,0xa4,0xa1,0xe8,0x75,0xec,0xe2,0xc2,0xff,0x8a,0x53,0x7e,
    0x8d,0x84,0x4e,0x13,0x70,0xcd,0x2d,0xf1,0x97,0xc9,0x78,0x90,0x83,0xf0,0x08,0x76,
    0x6c,0xb0,0x18,0x51,0x67,0x69,0x50,0x25,0xd5,0x55,0xd5,0xb1,0x6e,0x06,0x79,0x95,
    0xa0,0x65,0x08,0xaf,0x8b,0x0f,0x2d,0x83,0xbe,0xa9,0x25,0xf1,0x67,0xe8,0x86,0xb2,
    0x84,0xdd,0xbb,0x3b,0x5d,0x02,0x79,0x2a,0xb6,0xb2,0x7b,0xde,0xe6,0x9f,0xb7,0x3a,
    0x6d,0x0e,0x7e,0xb3,0xc1,0x40,0xf3,0x40,0x75,0xdc,0x48,0xb3,0xbd,0x4c,0xbc,0x38,
    0x6b,0x41,0x43,0x29,0x95,0x56,0xaa,0x74,0x26,0x5b,0x2f,0xb4,0x70,0xa0,0xba,0x6c,
    0x2b,0x28,0xb4,0x6a,0xf7,0x6a,0x15,0xbb,0xba,0xa5,0x26,0x87,0xa2,0x0b,0x86,0x33,
    0x1a,0x13,0x70,0x2e,0x26,0x36,0xbe,0x37,0x89,0x5b,0xfa,0xed,0xa3,0x5a,0x38,0x86,
    0x27,0xfc,0x5f,0x2c,0x40,0x28,0x75,0x40,0xc1,0xe8,0x94,0x68,0xc5,0x69,0x88,0xe5,
    0xdc,0x71,0x8b,0xc1,0x34,0x73,0x49,0x25,0x07,0xe6,0xb1,0x14,0x2d,0xa3,0x2a,0x59,
    0x39,0x4c,0x9e,0xa1,0xb0,0x7e,0x5c,0x3d,0xdc,0x0f,0xaf,0x19,0x13,0x52,0x6e,0xa5,
    0xcf,0x7c,0xa2,0x1e,0xd2,0x88,0xbd,0x21,0xb4,0x1b,0x37,0xa2,0xbc,0x9d,0x6e,0x3e,
    0x09,0x97,0x19,0x1e,0x41,0x29,0xfc,0xb4,0x9d,0x95,0x91,0x9e,0x86,0x8d,0xa0,0xc6,
    0x7a,0xa0,0xc1,0x4c,0x4c,0x42,0xff,0x0a,0x76,0x34,0x19,0xa8,0xc1,0xe2,0xb7,0xc0,
    0x54,0x86,0xac,0xfb,0xa4,0xfb,0xbc,0x3f,0xd3,0x49,0xbb,0x01,0x16,0xf4,0x38,0xce,
    0x87,0x04,0xd2,0xbb,0x62,0x44,0x66,0x4e,0xf9,0x66,0x6c,0xa9,0x3a,0x68,0xa4,0x31,
    0xa8,0x31,0xe2,0x7a,0x82,0x6b,0x61,0x37,0xbc,0xa6,0xd1,0x47,0xf6,0xb4,0xa9,0xe2,
    0xd2,0x81,0x0c,0x15,0xe2,0x1a,0xa9,0xcd,0xdf,0xd2,0x2a,0xce,0xeb,0xc9,0xc8,0xb9,
    0xe2,0xd0,0x1b,0x7b,0xa7,0xf1,0x7f,0xc0,0x26,0xff,0x23,0x5b,0x9c,0xaa,0x7b,0x16,
    0xd0,0x92,0xe3,0x60,0x59,0x49,0x00,0x31,0x58,0x38,0x1a,0x0c,0x71,0xf7,0xb1,0x23,
    0xba,0x88,0xbb,0x0c,0xce,0x1e,0xb3,0xb4,0xd3,0x8c,0x56,0x45,0x20,0xe9,0x28,0xa5,
    0xb1,0x7f,0x66,0x6d,0xcd,0x06,0xd5,0xc7,0x90,0xd1,0x0a,0xc1,0x11,0x0d,0x2f,0x7f,
    0x31,0xea,0xd3,0x3f,0x82,0xba,0xdd,0x81,0x33,0x85,0x68,0x8c,0x3c,0x9c,0x12,0xad,
    0x5c,0xcc,0x42,0x34,0xff,0x96,0x76,0xf5,0x57,0x78,0x58,0xa1,0xc5,0x2e,0xac,0x2d,
    0x52,0x70,0x96,0x16,0x78,0x83,0xc7,0xb6,0xbf,0xd4,0x72,0x22,0xe5,0x80,0xa8,0x90,
    0x5a,0x2e,0x9a,0xe2,0x7c,0x72,0x59,0xdb,0x21,0xcd,0x31,0xeb,0x5d,0x28,0xde,0x8b,
    0x57,0x32,0xbd,0x0c,0xf2,0x1a,0x50,0xb1,0xee,0xb1,0xfa,0x18,0xe4,0x89,0x78,0x01,
    0xd0,0xd3,0x1d,0x4c,0x04,0x68,0x8c,0x38,0xef,0x99,0x7a,0x82,0x61,0x40,0x8d,0xa8,
    0x8d,0xff,0xff,0xdd,0xfa,0xc2,0xc0,
};

static void lzma_vec_data(uint8_t *out, uint32_t n)
{
    uint32_t x = 1;
    for (uint32_t i = 0; i < n; i++) {
        x = x * 1103515245u + 12345u;
        out[i] = i % 1000 >= 900 ? (uint8_t)(x >> 16) : i % 300 < 200 ? (uint8_t)("abcdefghijklmnopqrstuvwxyz"[(i * 7) % 26])
                                                       : (uint8_t)(0x20 + i % 5);
    }
}

static void test_lzma(void)
{
    static uint8_t want[6000], got[8192], bad[sizeof(lzma_vec)];
    lzma_vec_data(want, sizeof(want));
    uint64_t size;
    int known = 1;
    CHECK_EQ(lzma_header(lzma_vec, sizeof(lzma_vec), &size, &known), LZMA_OK);
    CHECK_EQ(known, 0);
    uint32_t n = 0;
    CHECK_EQ(lzma_decode(got, sizeof(got), lzma_vec, sizeof(lzma_vec), &n), LZMA_OK);
    CHECK_EQ(n, 6000u);
    CHECK(memcmp(got, want, sizeof(want)) == 0);

    /* Known-size form: the same stream with the size in the header still decodes. */
    memcpy(bad, lzma_vec, sizeof(bad));
    bad[5] = 0x70; bad[6] = 0x17; memset(bad + 7, 0, 6);          /* 6000 */
    CHECK_EQ(lzma_decode(got, sizeof(got), bad, sizeof(bad), &n), LZMA_OK);
    CHECK_EQ(n, 6000u);
    /* ...but not into less room than it says. */
    CHECK_EQ(lzma_decode(got, 5999, bad, sizeof(bad), &n), LZMA_EOUTPUT);
    /* End-marker form into too little room. */
    CHECK_EQ(lzma_decode(got, 4000, lzma_vec, sizeof(lzma_vec), &n), LZMA_EOUTPUT);
    /* Truncated input. */
    CHECK_EQ(lzma_decode(got, sizeof(got), lzma_vec, sizeof(lzma_vec) / 2, &n), LZMA_EINPUT);
    /* lc + lp > 4, and an impossible properties byte. */
    memcpy(bad, lzma_vec, sizeof(bad));
    bad[0] = 4 + 9 * 1 + 45 * 2;
    CHECK_EQ(lzma_decode(got, sizeof(got), bad, sizeof(bad), &n), LZMA_EHEADER);
    bad[0] = 225;
    CHECK_EQ(lzma_decode(got, sizeof(got), bad, sizeof(bad), &n), LZMA_EHEADER);
    /* Corrupt byte in the stream: an error, never a write outside got. */
    int caught = 0;
    for (uint32_t at = 20; at < sizeof(lzma_vec); at += 37) {
        memcpy(bad, lzma_vec, sizeof(bad));
        bad[at] ^= 0x5A;
        int rc = lzma_decode(got, sizeof(got), bad, sizeof(bad), &n);
        if (rc != LZMA_OK || n != 6000 || memcmp(got, want, 6000))
            caught++;
    }
    CHECK(caught > 15);
    CHECK(lzma_strerror(LZMA_EDATA)[0] != '?');
}

static const struct dt_info *styx_dt(void);

static void test_mmu(void)
{
    static uint32_t l1[4096];
    struct mmu_range nc[2] = { { 0xBFF00000u, 0x100000u }, { 0x83200000u, 540 * 960 * 4 } };
    uint32_t wb = mmu_build(l1, styx_dt(), nc, 2);
    /* MMIO below RAM: device, never speculated. */
    CHECK_EQ(l1[0x000], 0x00000000u | MMU_SEC_DEV);
    CHECK_EQ(l1[0x7FF], 0x7FF00000u | MMU_SEC_DEV);
    /* The shim and its payload: cached. */
    CHECK_EQ(l1[0x800], 0x80000000u | MMU_SEC_WB);
    CHECK_EQ(l1[0x801], 0x80100000u | MMU_SEC_WB);
    /* cont_splash: the scanned-out part uncached, the rest reserved and unmapped. */
    CHECK_EQ(l1[0x830], 0u);
    CHECK_EQ(l1[0x832], 0x83200000u | MMU_SEC_NC);
    CHECK_EQ(l1[0x833], 0x83300000u | MMU_SEC_NC);
    CHECK_EQ(l1[0x843], 0u);
    CHECK_EQ(l1[0x844], 0x84400000u | MMU_SEC_WB);
    /* Modem/TrustZone carve-outs: unmapped. */
    CHECK_EQ(l1[0x860], 0u);
    CHECK_EQ(l1[0x8C2], 0u);
    CHECK_EQ(l1[0x8C3], 0x8C300000u | MMU_SEC_WB);
    /* Fastboot's buffer and the decode target: cached. */
    CHECK_EQ(l1[0x900], 0x90000000u | MMU_SEC_WB);
    /* tzlog/wdog_cpuctx share a section with free RAM: device. memreserve too. */
    CHECK_EQ(l1[0xAEF], 0xAEF00000u | MMU_SEC_DEV);
    CHECK_EQ(l1[0xAF0], 0xAF000000u | MMU_SEC_DEV);
    CHECK_EQ(l1[0xAF1], 0xAF100000u | MMU_SEC_WB);
    /* The persistent log: uncached, so it survives a warm reset mid-decode. */
    CHECK_EQ(l1[0xBFF], 0xBFF00000u | MMU_SEC_NC);
    CHECK_EQ(l1[0xC00], 0xC0000000u | MMU_SEC_DEV);
    /* 1 GiB less 0x83000000-0x84400000 (20), 0x86000000-0x8C300000 (99), 0xAEF/0xAF0, 0xBFF. */
    CHECK_EQ(wb, 1024u - 20 - 99 - 2 - 1);
}

static void test_xnu_plan_split(void)
{
    struct macho_image k;
    memset(&k, 0, sizeof(k));
    k.nseg = 1;
    k.vm_lo = 0x80001000;
    k.vm_hi = 0x80DA8000;
    k.entry = 0x800860C8;
    struct xnu_split s = { 0x8C300000u, 0xAEFF1000u, 0xAF080000u, 0xBFF00000u };
    struct xnu_plan p;
    /* The trimmed 10B329 root: 530 MiB. */
    CHECK_EQ(xnu_plan_split(&k, &s, 0x132B8, 555745280u, &p), 0);
    CHECK_EQ(p.phys_base, 0x8C300000u);
    CHECK_EQ(p.virt_base, 0x80000000u);
    CHECK_EQ(p.mem_size, 0x33B00000u);                  /* to 0xBFE00000, /pram above */
    CHECK_EQ(p.pram_phys, 0xBFE00000u);
    CHECK_EQ(p.entry_phys, 0x8C3860C8u);
    CHECK_EQ(p.dt_phys, 0x8D0A8000u);
    CHECK_EQ(p.rd_phys, 0x8D0BC000u);
    CHECK(p.rd_phys + p.rd_size <= s.lo_end);
    CHECK_EQ(p.args_phys, 0xAF080000u);
    CHECK_EQ(p.top, 0xAF084000u);
    /* The aliased section (VA 0x8C300000 = phys 0x98600000 until idfix) is inside the RAM disk. */
    CHECK(0x98600000u >= p.rd_phys && 0x98700000u <= p.rd_phys + p.rd_size);
    /* Too big for the low range. */
    CHECK_EQ(xnu_plan_split(&k, &s, 0x132B8, 0x22E00000u, &p), XNU_ENOROOM);
    /* High range too small for the kernel to run in. */
    struct xnu_split t = s;
    t.hi_end = 0xB0000000u;
    CHECK_EQ(xnu_plan_split(&k, &t, 0x132B8, 0x1000000u, &p), XNU_ENOROOM);
    /* boot_args behind the aliased section: refused. */
    t = s;
    t.hi_base = 0x98600000u;
    t.lo_end = 0x98600000u;
    CHECK_EQ(xnu_plan_split(&k, &t, 0x132B8, 0x1000000u, &p), XNU_EALIAS);
}

static void test_identity_late(void)
{
    static uint8_t img[0x200];
    static const uint32_t start[] = { 0xe3a01000u, 0xe1a07a2fu, 0xe0845107u, 0xe1a07a07u, 0xe187b006u,
                                      0xe585b000u, 0xe1a07008u };
    struct macho_image k;
    memset(&k, 0, sizeof(k));
    k.nseg = 1;
    k.seg[0].vmaddr = 0x80001000;
    k.seg[0].vmsize = k.seg[0].filesize = sizeof(img);
    k.seg[0].fileoff = 0;
    k.entry = 0x80001040;
    for (unsigned i = 0; i < sizeof(start) / 4; i++)
        st_le32(img + 0x40 + 0x80 + 4 * i, start[i]);
    CHECK_EQ(xnu_identity_late(img, sizeof(img), &k), 0);       /* stock: str fp, [r5] */
    st_le32(img + 0x40 + 0x80 + 20, 0xe320f000u);
    CHECK_EQ(xnu_identity_late(img, sizeof(img), &k), 1);       /* patched: nop */
    memset(img, 0, sizeof(img));
    CHECK_EQ(xnu_identity_late(img, sizeof(img), &k), 0);       /* not this kernel */
}

static void test_xnu_bootargs_and_dt(void)
{
    struct xnu_plan p = { 0x80000000, 0xAF100000, 0x10E00000, 0xAF1860C8, 0xAFEA8000,
                          0xAFEA8000, 0x132B8, 0, 0, 0xAFEBC000, 0xAFEC0000, 0xBFF00000, 0x100000, 0, 0 };
    struct xnu_video v = { 0x83400000, 1, 2160, 540, 960, 32 };
    static uint8_t ba[XNU_BOOTARGS_SIZE];
    memset(ba, 0xEE, sizeof(ba));
    xnu_bootargs(ba, &p, &v, "-v serial=0");
    CHECK_EQ(ba[0] | ba[1] << 8, 1);
    CHECK_EQ(ba[2] | ba[3] << 8, 18);
    CHECK_EQ(ld_le32(ba + BA_REVISION), 0x00120001u);         /* Revision 1, Version 18 (the epoch check) */
    CHECK_EQ(ld_le32(ba + BA_VIRTBASE), 0x80000000u);
    CHECK_EQ(ld_le32(ba + BA_PHYSBASE), 0xAF100000u);
    CHECK_EQ(ld_le32(ba + BA_MEMSIZE), 0x10E00000u);
    CHECK_EQ(ld_le32(ba + BA_TOPKERNEL), 0xAFEC0000u);
    CHECK_EQ(ld_le32(ba + BA_VIDEO), 0x83400000u);
    CHECK_EQ(ld_le32(ba + BA_VIDEO + 8), 2160u);
    CHECK_EQ(ld_le32(ba + BA_VIDEO + 20), 32u);
    CHECK_EQ(ld_le32(ba + BA_DTREE), 0x80DA8000u);           /* virtual */
    CHECK_EQ(ld_le32(ba + BA_DTREE_LEN), 0x132B8u);
    CHECK(!strcmp((char *)ba + XNU_CMDLINE_OFF, "-v serial=0"));
    CHECK_EQ(ba[XNU_BOOTARGS_SIZE - 1], 0);                  /* whole block cleared */
    static char longline[400];
    memset(longline, 'x', sizeof(longline) - 1);
    xnu_bootargs(ba, &p, &v, longline);
    CHECK_EQ(strlen((char *)ba + XNU_CMDLINE_OFF), 255u);

    /* A planned RAM disk adds rd-base/rd-size, only when it fits whole. */
    struct xnu_plan pr2 = p;
    pr2.rd_phys = 0xAFEBC000u;
    pr2.rd_size = 0x97E000u;
    xnu_bootargs(ba, &pr2, &v, "rd=md0 -v");
    CHECK(strcmp((char *)ba + XNU_CMDLINE_OFF, "rd=md0 -v rd-base=0xafebc000 rd-size=0x97e000") == 0);
    xnu_bootargs(ba, &pr2, &v, "");
    CHECK(strcmp((char *)ba + XNU_CMDLINE_OFF, "rd-base=0xafebc000 rd-size=0x97e000") == 0);
    xnu_bootargs(ba, &pr2, &v, longline);
    CHECK_EQ(strlen((char *)ba + XNU_CMDLINE_OFF), 255u);

    static struct tb t;
    uint32_t n = make_adt(&t);
    struct adt a;
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    struct macho_image k;
    memset(&k, 0, sizeof(k));
    k.nseg = 2;
    strcpy(k.seg[0].name, "__TEXT");
    k.seg[0].vmaddr = 0x80001000; k.seg[0].vmsize = 0x2CF000;
    strcpy(k.seg[1].name, "__PRELINK_TEXT");
    k.seg[1].vmaddr = 0x80394000; k.seg[1].vmsize = 0x990000;
    struct xnu_dt_params dp = { 19200000, 1209600000, 42, 0x83400000, 0x1FA400, 0 };
    CHECK_EQ(xnu_fix_dt(&a, &p, &k, &dp, NULL), 0);

    int mm = adt_find(&a, "/chosen/memory-map");
    int e = adt_prop(&a, mm, "Kernel-__TEXT");
    CHECK(e > 0 && ld_le32(adt_prop_value(&a, e)) == 0xAF101000u);
    e = adt_prop(&a, mm, "Kernel-__PRELINK_TEXT");
    CHECK(e > 0 && ld_le32(adt_prop_value(&a, e)) == 0xAF494000u && ld_le32(adt_prop_value(&a, e) + 4) == 0x990000u);
    e = adt_prop(&a, mm, "DeviceTree");
    CHECK(e > 0 && ld_le32(adt_prop_value(&a, e)) == 0xAFEA8000u && ld_le32(adt_prop_value(&a, e) + 4) == 0x14000u);
    e = adt_prop(&a, mm, "BootArgs");
    CHECK(e > 0 && ld_le32(adt_prop_value(&a, e)) == 0xAFEBC000u);
    CHECK_EQ(adt_prop(&a, mm, "MemoryMapReserved-0"), ADT_ENOENT);   /* slots claimed in order */
    CHECK_EQ(adt_prop(&a, mm, "MemoryMapReserved-3"), ADT_ENOENT);
    CHECK(adt_prop(&a, mm, "MemoryMapReserved-4") > 0);
    int cpu0 = adt_find(&a, "/cpus/cpu0");
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, cpu0, "timebase-frequency"))), 19200000u);
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, cpu0, "clock-frequency"))), 1209600000u);
    int mem = adt_find(&a, "/memory");
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, mem, "reg")) + 4), 0x10E00000u);
    int vram = adt_find(&a, "/vram");
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, vram, "reg"))), 0x83400000u);
    int pram = adt_find(&a, "/pram");
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, pram, "reg"))), 0xBFF00000u);
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, pram, "reg")) + 4), 0x100000u);
    int ch = adt_find(&a, "/chosen");
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, ch, "debug-enabled"))), 1u);
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, ch, "display-scale"))), 2u);
    int clcd = adt_find(&a, "/arm-io/clcd");
    CHECK(clcd > 0);
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, clcd, "dot-pitch"))), 326u);
    const uint8_t *rs = adt_prop_value(&a, adt_prop(&a, ch, "random-seed"));
    CHECK(rs[0] | rs[1] | rs[2] | rs[3] | rs[4] | rs[5]);
    const uint8_t *nv = adt_prop_value(&a, adt_prop(&a, ch, "nvram-proxy-data"));
    CHECK(nv[0] == 0x70 && memcmp(nv + 4, "common", 7) == 0 && nv[0x200] == 0x7f);
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, ch, "unique-chip-id"))), 0u);   /* 0: left alone */
    CHECK(xnu_unique_id("a") == 0xAF63DC4C8601EC8Cull);              /* FNV-1a 64 */
    CHECK(xnu_unique_id("") == 0 && xnu_unique_id(NULL) == 0);
    CHECK_EQ(adt_open(&a, t.b, n), 0);                       /* layout unchanged */
    CHECK_EQ(a.size, n);
    CHECK_EQ(adt_prop(&a, mm, "RAMDisk"), ADT_ENOENT);     /* none planned: no entry */

    /* With a RAM disk: its own slot, before BootArgs. */
    n = make_adt(&t);
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    struct xnu_plan pr = p;
    pr.rd_phys = 0xAFEBC000u;
    pr.rd_size = 0x97E000u;
    pr.args_phys = 0xB083C000u;
    dp.unique_id = 0x0123456789ABCDEFull;
    CHECK_EQ(xnu_fix_dt(&a, &pr, &k, &dp, NULL), 0);
    ch = adt_find(&a, "/chosen");
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, ch, "unique-chip-id"))), 0x89ABCDEFu);
    CHECK_EQ(ld_le32(adt_prop_value(&a, adt_prop(&a, ch, "unique-chip-id")) + 4), 0x01234567u);
    mm = adt_find(&a, "/chosen/memory-map");
    e = adt_prop(&a, mm, "RAMDisk");
    CHECK(e > 0 && ld_le32(adt_prop_value(&a, e)) == 0xAFEBC000u && ld_le32(adt_prop_value(&a, e) + 4) == 0x97E000u);
    e = adt_prop(&a, mm, "BootArgs");
    CHECK(e > 0 && ld_le32(adt_prop_value(&a, e)) == 0xB083C000u);

    /* A tree with too few placeholders reports the failures. */
    n = make_adt(&t);
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    k.nseg = 15;
    for (int i = 2; i < 15; i++) {
        k.seg[i] = k.seg[0];
        snprintf(k.seg[i].name, sizeof(k.seg[i].name), "__S%d", i);
    }
    CHECK(xnu_fix_dt(&a, &p, &k, &dp, NULL) == 1);           /* BootArgs finds no slot */
}

static void test_no_effaceable_storage(void)
{
    static struct tb t;
    uint32_t n = make_adt(&t);
    struct adt a;
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    int d = adt_find(&a, "/defaults");
    CHECK(d > 0);
    CHECK_EQ(xnu_no_effaceable_storage(&a), 0);
    int p = adt_prop(&a, d, "no-effaceable-storage");
    CHECK(p > 0 && adt_prop_len(&a, p) == 4);
    CHECK(adt_prop(&a, d, "kern.hibernation_min_processes") < 0);
    CHECK(adt_prop(&a, d, "content-protect") >= 0 && adt_prop(&a, d, "name") >= 0);
    CHECK_EQ(xnu_no_effaceable_storage(&a), 0);              /* already there */
    CHECK_EQ(adt_open(&a, t.b, n), 0);                      /* layout unchanged */
    CHECK_EQ(a.size, n);
    /* Nothing to rename: an error. */
    n = make_adt(&t);
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    adt_rename(&a, adt_find(&a, "/defaults"), "kern.hibernation_min_processes", "other");
    CHECK(xnu_no_effaceable_storage(&a) < 0);
}

static void test_xnu_disable(void)
{
    /* The cut-down tree has none of the iPhone device nodes: all reported missing. */
    static struct tb t;
    uint32_t n = make_adt(&t);
    struct adt a;
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    uint32_t off = 99;
    CHECK_EQ(xnu_disable_iphone_devices(&a, &off), 74);   /* every list entry */
    CHECK_EQ(off, 1u);                                     /* only secure-root-prefix */
    int root = adt_find(&a, "/");
    CHECK(adt_prop(&a, root, "secure-root-prefix") < 0);   /* AppleARMPE won't wait for AES */
    CHECK(adt_prop(&a, root, "secure-root-prefix~") >= 0);
    CHECK(adt_prop(&a, root, "name") >= 0);
    CHECK_EQ(adt_open(&a, t.b, n), 0);
}

static void test_lzss(void)
{
    static uint8_t src[70000], enc[80000], dec[70000];
    /* Text-like runs, long repeats crossing the 4 KiB window, and noise. */
    uint32_t x = 12345;
    for (uint32_t i = 0; i < sizeof(src); i++) {
        x = x * 1103515245u + 12345u;
        if (i < 20000)
            src[i] = (uint8_t)("surnia kernel "[i % 14]);
        else if (i < 40000)
            src[i] = (uint8_t)(i / 5000);
        else
            src[i] = (uint8_t)(x >> 16);
    }
    uint32_t m = lzss_encode(enc, sizeof(enc), src, sizeof(src));
    CHECK(m > 0 && m < sizeof(src));
    CHECK_EQ(lzss_decode(dec, sizeof(dec), enc, m), (uint32_t)sizeof(src));
    CHECK(memcmp(dec, src, sizeof(src)) == 0);
    /* A short output buffer stops cleanly at its size. */
    CHECK_EQ(lzss_decode(dec, 100, enc, m), 100u);
    /* Truncated input: fewer bytes, no overrun. */
    CHECK(lzss_decode(dec, sizeof(dec), enc, m / 2) < sizeof(src));
    /* Too small an output buffer for the encoder. */
    CHECK_EQ(lzss_encode(enc, 10, src, sizeof(src)), 0u);
    /* Apple's format: a lone literal byte is flag 0x01 then the byte. */
    uint8_t one = 'A';
    CHECK_EQ(lzss_encode(enc, sizeof(enc), &one, 1), 2u);
    CHECK(enc[0] == 0x01 && enc[1] == 'A');
}

/* Walks the image the way IODTNVRAM::initNVRAMImage does (10B329 0x80265a78). */
static void test_xnu_nvram(void)
{
    static uint8_t nv[8192];
    memset(nv, 0xAA, sizeof(nv));
    CHECK_EQ(xnu_nvram_image(nv, sizeof(nv)), 0);
    uint32_t off = 0, parts = 0, common_len = 0, free_len = 0;
    while (off < sizeof(nv) && parts < 8) {
        uint32_t clen = (uint32_t)(nv[off + 2] | nv[off + 3] << 8) * 16u;
        CHECK(clen >= 16);
        if (clen < 16)
            break;
        CHECK_EQ(nv[off + 1], xnu_nvram_cksum(nv + off));
        if (memcmp(nv + off + 4, "common\0\0\0\0\0\0", 12) == 0)
            common_len = clen - 16;
        if (memcmp(nv + off + 4, "wwwwwwwwwwww", 12) == 0)
            free_len = clen - 16;
        off += clen;
        parts++;
    }
    CHECK_EQ(off, 8192u);
    CHECK_EQ(parts, 2u);
    CHECK_EQ(common_len, 4096u - 16u);
    CHECK_EQ(free_len, 4096u - 16u);
    CHECK_EQ(nv[0], 0x70);
    CHECK_EQ(nv[4096], 0x7f);
    CHECK_EQ(nv[16], 0);                                   /* no OF variables: parse ends at once */
    /* CHRP checksum with an end-around carry. */
    uint8_t h[16] = { 0xFF, 0, 0x02 };
    CHECK_EQ(xnu_nvram_cksum(h), 0x02);
    CHECK_EQ(xnu_nvram_image(nv, 48), -1);
    CHECK_EQ(xnu_nvram_image(nv, 100), -1);
}

static void test_xnu_pm_diff(void)
{
    /* Kernel file: __TEXT 0x80001000+0x1000; __DATA 0x80002000+0x3000, file 0x1000. */
    static uint8_t k[0x3000];
    static uint8_t mem[0x10000];                       /* RAM at phys 0xAF100000 = VA 0x80000000 */
    uint32_t ks = make_macho(k, 0x80001100);
    uint8_t *fd = k + 0x2000;                          /* __DATA file data */
    for (uint32_t i = 0; i < 0x100; i++)
        fd[i] = (uint8_t)(i * 7 + 1);
    st_le32(fd + 0x10, 0x80001300);                    /* an initialised code pointer */
    memcpy(fd + 0x40, "abcdefghijklmnopqrstuvwxyz", 26); /* initialised text */
    /* 0x100..0x1000: zeros (the "stacks"); 0x1000..0x3000: bss */

    struct xnu_record r;
    memset(&r, 0, sizeof(r));
    r.virt_base = 0x80000000;
    r.phys_base = 0xAF100000;
    r.mem_size = sizeof(mem);
    memset(mem, 0, sizeof(mem));
    memcpy(mem + 0x2000, fd, 0x1000);                  /* as the loader left it */

    struct xnu_pm_diff d;
    CHECK_EQ(xnu_pm_diff(&r, mem, k, ks, &d), 0);
    CHECK_EQ(d.changed, 0u);
    CHECK_EQ(d.text_ptrs, 0u);
    CHECK_EQ(d.nstr, 0u);
    CHECK_EQ(d.stack_lo, 0x80002100u);
    CHECK_EQ(d.stack_hi, 0x80003000u);
    CHECK_EQ(d.stack_low, 0u);

    /* The kernel ran: a call chain on the stack, a pointer in bss, a panic string. */
    st_le32(mem + 0x2E00, 0x80001235);                 /* Thumb return address */
    st_le32(mem + 0x2E04, 0x12345678);                 /* plain data */
    st_le32(mem + 0x2E40, 0x80001100);
    st_le32(mem + 0x3800, 0x80001200);                 /* code pointer outside the stacks */
    const char *msg = "panic(cpu 0 caller 0x80001234): undefined\n";
    memcpy(mem + 0x4000, msg, strlen(msg));
    CHECK_EQ(xnu_pm_diff(&r, mem, k, ks, &d), 0);
    CHECK_EQ(d.changed, 3u + 1u + (uint32_t)(strlen(msg) + 3) / 4);
    CHECK_EQ(d.pages, 3u);
    CHECK_EQ(d.stack_low, 0x80002E00u);
    CHECK_EQ(d.text_ptrs, 3u);
    CHECK_EQ(d.stack_ptrs, 2u);
    CHECK_EQ(d.nptr, 2u);
    CHECK(d.ptr[0].va == 0x80002E00u && d.ptr[0].val == 0x80001235u);
    CHECK(d.ptr[1].va == 0x80002E40u && d.ptr[1].val == 0x80001100u);
    CHECK_EQ(d.nstr, 1u);
    CHECK(d.str[0].va == 0x80004000u && d.str[0].len == strlen(msg));

    /* More code pointers on the stack than fit: the lowest addresses are kept. */
    for (uint32_t i = 0; i < 40; i++)
        st_le32(mem + 0x2200 + 4 * i, 0x80001001 + 2 * i);
    CHECK_EQ(xnu_pm_diff(&r, mem, k, ks, &d), 0);
    CHECK_EQ(d.stack_ptrs, 42u);
    CHECK_EQ(d.nptr, (uint32_t)XNU_PM_MAXPTR);
    CHECK(d.ptr[0].va == 0x80002200u && d.stack_low == 0x80002200u);

    /* An exception frame on the stack (and a decoy whose cpsr is not a mode). */
    memset(mem + 0x2100, 0, 0x2E00 - 0x2100);
    uint32_t fva = 0x80002A00, fo = fva - 0x80000000;
    for (uint32_t i = 0; i < 13; i++)
        st_le32(mem + fo + 4 * i, 0x100 + i);
    st_le32(mem + fo + 0x34, fva + 0x170);
    st_le32(mem + fo + 0x38, 0x80001235);
    st_le32(mem + fo + 0x3C, 0x80001100);
    st_le32(mem + fo + 0x40, 0x600001B3);
    st_le32(mem + fo + 0x44, 0x805);
    st_le32(mem + fo + 0x48, 0x30000000);
    st_le32(mem + fo + 0x170 + 8, 0x80001301);              /* the interrupted caller */
    st_le32(mem + 0x2600 + 0x34, 0x80002600 + 0x170);       /* decoy: sp matches... */
    st_le32(mem + 0x2600 + 0x3C, 0x80001100);
    st_le32(mem + 0x2600 + 0x40, 0x00000000);               /* ...but cpsr has no valid mode */
    CHECK_EQ(xnu_pm_diff(&r, mem, k, ks, &d), 0);
    CHECK_EQ(d.nframe, 1u);
    CHECK_EQ(d.frame[0].va, fva);
    CHECK(d.frame[0].r[0] == 0x100 && d.frame[0].r[12] == 0x10C);
    CHECK(d.frame[0].pc == 0x80001100 && d.frame[0].lr == 0x80001235 && d.frame[0].sp == fva + 0x170);
    CHECK(d.frame[0].cpsr == 0x600001B3 && d.frame[0].fsr == 0x805 && d.frame[0].far == 0x30000000);
    CHECK(d.frame[0].ncaller >= 2 && d.frame[0].caller[0] == 0x80001301);

    /* Text runs (the /pram readout). */
    {
        static const uint8_t pr[] = "\x01\x02short\0panic(cpu 0 caller 0x1): oops\n\xff"
                                    "tail text that ends the buffer";
        struct xnu_text_run tr[4];
        uint32_t nr = xnu_text_runs(pr, sizeof(pr) - 1, 16, tr, 4);
        CHECK_EQ(nr, 2u);
        CHECK(tr[0].off == 8 && tr[0].len == strlen("panic(cpu 0 caller 0x1): oops\n"));
        CHECK(tr[1].off + tr[1].len == sizeof(pr) - 1);
        CHECK_EQ(xnu_text_runs(pr, sizeof(pr) - 1, 16, tr, 1), 1u);
    }

    /* Refusals: a broken kernel file, __DATA outside the recorded RAM. */
    CHECK_EQ(xnu_pm_diff(&r, mem, k, 100, &d), -1);
    r.mem_size = 0x4000;
    CHECK_EQ(xnu_pm_diff(&r, mem, k, ks, &d), -1);
}

/* XNU's packA (osfmk/kern/debug.c): 8 7-bit characters per 7 bytes, little-endian bitfields. */
static uint32_t ref_pack7(const char *in, uint32_t len, uint8_t *out)
{
    uint32_t j = 0;
    for (uint32_t i = 0; i < len; i += 8) {
        uint64_t acc = 0;
        for (uint32_t k = 0; k < 8; k++)
            acc |= (uint64_t)((i + k < len ? (uint8_t)in[i + k] : 0) & 0x7F) << (7 * k);
        for (uint32_t b = 0; b < 7; b++)
            out[j++] = (uint8_t)(acc >> (8 * b));
    }
    return j;
}

static void test_xnu_unpack7(void)
{
    /* The first 8 bytes after the header on the phone (run 12): "panic(cp" then 'u'. */
    static const uint8_t seen[8] = { 0xf0, 0xb0, 0x3b, 0x3d, 0x46, 0x8d, 0xe1, 0x75 };
    char out[64];
    CHECK_EQ(xnu_unpack7(seen, 7, out, sizeof(out)), 8u);
    CHECK(!strcmp(out, "panic(cp"));

    const char *log = "panic(cpu 0 caller 0x8008aff0): \"sleh_abort at interrupt context\"\n"
                      "Backtrace (CPU 0), Frame : Return Address\n0x802d6e40 : 0x8027a273\n";
    uint8_t packed[256];
    uint32_t n = ref_pack7(log, (uint32_t)strlen(log), packed);
    static char big[512];
    CHECK_EQ(xnu_unpack7(packed, n, big, sizeof(big)), (uint32_t)strlen(log));
    CHECK(!strcmp(big, log));
    /* Stops at the zero padding; a short output buffer truncates and stays terminated. */
    CHECK_EQ(xnu_unpack7(packed, n + 7, big, sizeof(big)), (uint32_t)strlen(log));
    CHECK_EQ(xnu_unpack7(packed, n, out, 10), 9u);
    CHECK(!strcmp(out, "panic(cpu"));
    CHECK_EQ(xnu_unpack7(packed, 6, out, sizeof(out)), 0u);   /* no whole group */
    CHECK_EQ(xnu_unpack7(packed, n, out, 0), 0u);

    /* Two pieces with NULs between them: _all decodes both, with a marker. */
    static char two[80];
    memset(two, 0, sizeof(two));
    memcpy(two, "Paniclog version: 1\n", 20);
    memcpy(two + 40, "Backtrace lr: 0x80", 18);
    n = ref_pack7(two, 58, packed);
    uint32_t fz = 0;
    CHECK_EQ(xnu_unpack7(packed, n, big, sizeof(big)), 20u);
    uint32_t m = xnu_unpack7_all(packed, n, big, sizeof(big), &fz);
    CHECK(!strcmp(big, "Paniclog version: 1\n\n~~\nBacktrace lr: 0x80"));
    CHECK_EQ(m, (uint32_t)strlen(big));
    CHECK_EQ(fz, 14u);                                   /* char 20 is in group 2 (bytes 14..20) */
    CHECK_EQ(xnu_unpack7_all(packed, n, big, 5, &fz), 4u);
    CHECK_EQ(xnu_unpack7_all(packed, 7, big, sizeof(big), &fz), 8u);
    CHECK_EQ(fz, 7u);                                    /* no NUL in the first group: fz = n */
}

static void test_xnu_va_walk(void)
{
    static uint8_t mem[0x10000] __attribute__((aligned(4)));   /* phys 0xAF100000.. */
    struct xnu_record r;
    memset(&r, 0, sizeof(r));
    memset(mem, 0, sizeof(mem));
    r.virt_base = 0x80000000;
    r.phys_base = 0xAF100000;
    r.mem_size = sizeof(mem);
    uint32_t l1 = 0xAF100000, l2 = 0xAF104400;           /* L1 at offset 0, L2 at 0x4400 */
    st_le32(mem + (0x811 * 4), 0xB0200000u | 0x0C0E | 2);  /* section 0x811xxxxx -> 0xB02xxxxx */
    st_le32(mem + (0x812 * 4), (l2 & 0xFFFFFC00u) | 1);    /* table */
    st_le32(mem + (0x813 * 4), 0xB3000000u | (1u << 18) | 2);  /* supersection */
    st_le32(mem + (0x814 * 4), 0xBFF00000u | 1);           /* table outside kernel memory */
    st_le32(mem + 0x4400 + 0x60 * 4, 0xB0260000u | 0x32);  /* small page for 0x81260xxx */
    st_le32(mem + 0x4400 + 0x61 * 4, 0xB0370000u | 1);     /* large page */

    struct xnu_walk w;
    xnu_va_walk(&r, mem, l1, 0x81160b88, &w);
    CHECK(w.kind == XNU_WALK_SECTION && w.pa == 0xB0260B88u && w.l1e == (0xB0200000u | 0x0C0E | 2));
    xnu_va_walk(&r, mem, l1, 0x81260b88, &w);
    CHECK(w.kind == XNU_WALK_PAGE && w.pa == 0xB0260B88u && w.l2e == (0xB0260000u | 0x32));
    xnu_va_walk(&r, mem, l1, 0x81261234, &w);
    CHECK(w.kind == XNU_WALK_PAGE && w.pa == 0xB0371234u);
    xnu_va_walk(&r, mem, l1, 0x81262000, &w);              /* L2 entry 0x62 empty */
    CHECK(w.kind == XNU_WALK_NONE && w.pa == 0);
    xnu_va_walk(&r, mem, l1, 0x81345678, &w);
    CHECK(w.kind == XNU_WALK_SECTION && w.pa == 0xB3345678u);
    xnu_va_walk(&r, mem, l1, 0x81400000, &w);
    CHECK(w.kind == XNU_WALK_L2_OUT && w.l1e == (0xBFF00000u | 1));
    xnu_va_walk(&r, mem, l1, 0x90000000, &w);
    CHECK(w.kind == XNU_WALK_NONE && w.l1e == 0);
    xnu_va_walk(&r, mem, 0xAF10E000, 0x81160b88, &w);     /* L1 would run past kernel memory */
    CHECK(w.kind == XNU_WALK_L1_OUT);
    xnu_va_walk(&r, mem, 0x80000000, 0x81160b88, &w);
    CHECK(w.kind == XNU_WALK_L1_OUT);
}

static void test_macho_symbol(void)
{
    static uint8_t b[256];
    memset(b, 0, sizeof(b));
    st_le32(b, 0xFEEDFACEu);
    st_le32(b + 4, 12);
    st_le32(b + 12, 2);
    st_le32(b + 16, 1);                                  /* ncmds */
    st_le32(b + 20, 24);                                 /* sizeofcmds */
    st_le32(b + 28, 2);                                  /* LC_SYMTAB */
    st_le32(b + 32, 24);
    st_le32(b + 36, 64);                                 /* symoff */
    st_le32(b + 40, 3);                                  /* nsyms */
    st_le32(b + 44, 128);                                /* stroff */
    st_le32(b + 48, 48);                                 /* strsize */
    const char str[] = "\0_kernproc_x\0_kernproc\0_stab\0";
    memcpy(b + 128, str, sizeof(str));
    st_le32(b + 64, 1);  b[68] = 0x0F; st_le32(b + 72, 0x11111111);   /* _kernproc_x */
    st_le32(b + 76, 23); b[80] = 0x24; st_le32(b + 84, 0x22222222);   /* N_STAB: skipped */
    st_le32(b + 88, 13); b[92] = 0x0F; st_le32(b + 96, 0x8033abb8);   /* _kernproc */
    uint32_t v = 0;
    CHECK(macho_symbol(b, sizeof(b), "_kernproc", &v) == 0 && v == 0x8033abb8u);
    CHECK(macho_symbol(b, sizeof(b), "_stab", &v) == MACHO_ENOSYM);
    CHECK(macho_symbol(b, sizeof(b), "_kern", &v) == MACHO_ENOSYM);
    st_le32(b + 40, 1000);                               /* nsyms past the file */
    CHECK(macho_symbol(b, sizeof(b), "_kernproc", &v) == MACHO_EBOUNDS);
}

static void put_proc(uint8_t *mem, uint32_t off, uint32_t next, uint32_t prev, uint32_t pid, uint32_t ppid,
                     uint32_t stat, const char *comm)
{
    st_le32(mem + off, next);
    st_le32(mem + off + XNU_PROC_PREV, prev);
    st_le32(mem + off + XNU_PROC_PID, pid);
    st_le32(mem + off + XNU_PROC_TASK, 0xC0030000u + pid);
    st_le32(mem + off + XNU_PROC_PPID, ppid);
    st_le32(mem + off + XNU_PROC_STAT, stat);
    memcpy(mem + off + XNU_PROC_COMM, comm, strlen(comm));
}

static void test_xnu_pm_procs(void)
{
    static uint8_t mem[0x40000] __attribute__((aligned(4)));   /* phys 0xAF100000.. */
    struct xnu_record r;
    memset(&r, 0, sizeof(r));
    memset(mem, 0, sizeof(mem));
    r.virt_base = 0x80000000;
    r.phys_base = 0xAF100000;
    r.mem_size = sizeof(mem);
    r.kernel_end = 0xAF108000;
    r.top = 0xAF110000;                                  /* boot L1; the runtime one at +0x4000 */
    uint32_t rt = 0x14000;
    st_le32(mem + rt + 0x800 * 4, 0xAF100000u | 0x0C0E | 2);   /* linear kernel sections */
    st_le32(mem + rt + 0x801 * 4, 0xAF200000u | 0x0C0E | 2);
    st_le32(mem + rt + 0xC00 * 4, 0xAF100000u | 0x0C0E | 2);   /* "zone" VA 0xC00xxxxx */
    /* The boot L1 at top: the linear sections only. A decoy with more entries but not the kernel's. */
    st_le32(mem + 0x10000 + 0x800 * 4, 0xAF100000u | 0x0C0E | 2);
    st_le32(mem + 0x10000 + 0x801 * 4, 0xAF200000u | 0x0C0E | 2);
    for (uint32_t i = 0x800; i < 0x900; i++)
        st_le32(mem + 0x2C000 + i * 4, 0xB0000000u | 2);
    uint32_t ents = 0, cands = 0;
    uint32_t l1 = xnu_pm_find_l1(&r, mem, &ents, &cands);
    CHECK(l1 == 0xAF114000u && ents == 3 && cands == 2);
    uint32_t allproc = 0x80001010, kp_var = 0x80001000;
    uint32_t k = 0xC0020000, l = 0xC0020400, b = 0xC0020800;    /* kernel_task, launchd, backboardd */
    st_le32(mem + 0x1010, b);                            /* allproc.lh_first: newest */
    put_proc(mem, 0x20800, l, allproc, 50, 1, 2, "backboardd");
    put_proc(mem, 0x20400, k, b, 1, 0, 2, "launchd");
    put_proc(mem, 0x20000, 0, l, 0, 0, 2, "kernel_task");
    st_le32(mem + 0x1000, k);

    struct xnu_proc p[8];
    uint32_t n = 99;
    CHECK(xnu_pm_procs(&r, mem, l1, kp_var, p, 8, &n) == 3 && n == 3);
    CHECK(p[0].pid == 0 && !strcmp(p[0].comm, "kernel_task") && p[0].va == k);
    CHECK(p[1].pid == 1 && !strcmp(p[1].comm, "launchd") && p[1].ppid == 0);
    CHECK(p[2].pid == 50 && !strcmp(p[2].comm, "backboardd") && p[2].ppid == 1 && p[2].stat == 2);
    CHECK(p[2].task == 0xC0030000u + 50);
    /* A 16-character name has no NUL in p_comm. */
    memcpy(mem + 0x20800 + XNU_PROC_COMM, "abcdefghijklmnopq", 17);
    CHECK(xnu_pm_procs(&r, mem, l1, kp_var, p, 8, &n) == 3 && !strcmp(p[2].comm, "abcdefghijklmnop"));
    /* Too small an array: ELOOP with what fit. */
    CHECK(xnu_pm_procs(&r, mem, l1, kp_var, p, 2, &n) == XNU_PROCS_ELOOP && n == 2);
    /* A cycle never ends on its own. */
    st_le32(mem + 0x20800 + XNU_PROC_PREV, k);
    CHECK(xnu_pm_procs(&r, mem, l1, kp_var, p, 8, &n) == XNU_PROCS_ELOOP && n == 8);
    /* A link to an unmapped VA. */
    st_le32(mem + 0x20800 + XNU_PROC_PREV, 0xD0000000u);
    CHECK(xnu_pm_procs(&r, mem, l1, kp_var, p, 8, &n) == XNU_PROCS_EREAD && n == 3);
    /* Without an L1 only the linear map is readable: kernproc's value, not the procs. */
    st_le32(mem + 0x20800 + XNU_PROC_PREV, allproc);
    CHECK(xnu_pm_procs(&r, mem, 0, kp_var, p, 8, &n) == XNU_PROCS_EREAD && n == 0);
    /* The runtime copy gone: the boot L1 is found, and lacks the zone mapping. */
    memset(mem + rt, 0, 0x4000);
    CHECK(xnu_pm_find_l1(&r, mem, &ents, &cands) == 0xAF110000u && ents == 2 && cands == 1);
    st_le32(mem + 0x10000 + 0xC00 * 4, 0xAF100000u | 0x0C0E | 2);
    l1 = xnu_pm_find_l1(&r, mem, NULL, NULL);
    CHECK(xnu_pm_procs(&r, mem, l1, kp_var, p, 8, &n) == 3);
    /* kernproc unset. */
    st_le32(mem + 0x1000, 0);
    CHECK(xnu_pm_procs(&r, mem, l1, kp_var, p, 8, &n) == XNU_PROCS_EREAD && n == 0);
}

static void test_xnu_pm_scan(void)
{
    static uint8_t k[0x3000];
    static uint8_t mem[0x20000] __attribute__((aligned(4)));   /* kernel RAM: phys 0xAF100000 = VA 0x80000000 */
    static uint8_t pram[0x1000] __attribute__((aligned(4)));
    uint32_t ks = make_macho(k, 0x80001100);
    struct xnu_record r;
    memset(&r, 0, sizeof(r));
    r.virt_base = 0x80000000;
    r.phys_base = 0xAF100000;
    r.mem_size = sizeof(mem);
    r.pram_size = sizeof(pram);
    memset(mem, 0, sizeof(mem));
    memset(pram, 0, sizeof(pram));

    struct xnu_pm_scan sc;
    xnu_pm_scan(&r, mem, pram, k, ks, &sc, NULL);
    CHECK(sc.nframe == 0 && sc.npanic == 0 && sc.pram_nonzero == 0 && sc.pram_first == sizeof(pram));

    /* A frame on a thread stack far from __DATA, and a caller above it. */
    uint32_t fo = 0x12344;                             /* 4-aligned, not 8 */
    uint32_t fva = 0x80000000 + fo;
    st_le32(mem + fo + 0x00, 0xA0);
    st_le32(mem + fo + 0x34, fva + 0x170);
    st_le32(mem + fo + 0x38, 0x80001235);
    st_le32(mem + fo + 0x3C, 0x80001100);
    st_le32(mem + fo + 0x40, 0x60000013);
    st_le32(mem + fo + 0x44, 0x807);
    st_le32(mem + fo + 0x48, 0xC0001000);
    st_le32(mem + fo + 0x170 + 0x10, 0x80001ABD);
    /* The panic text at an odd address, twice (as the kernel prints it), plus noise. */
    const char *pt = "panic(cpu 0 caller 0x8008aff0): \"sleh_abort\"\nDebugger message: panic\n";
    memcpy(mem + 0x9003, pt, strlen(pt));
    memcpy(mem + 0x1A001, pt, strlen(pt));
    memcpy(mem + 0x5000, "panic", 5);                  /* not "panic(" */
    pram[0x10] = 'S';
    pram[0x20] = 1;

    xnu_pm_scan(&r, mem, pram, k, ks, &sc, NULL);
    CHECK_EQ(sc.nframe, 1u);
    CHECK(sc.frame[0].va == fva && sc.frame[0].pc == 0x80001100 && sc.frame[0].fsr == 0x807 &&
          sc.frame[0].far == 0xC0001000 && sc.frame[0].r[0] == 0xA0);
    CHECK(sc.frame[0].ncaller >= 1 && sc.frame[0].caller[0] == 0x80001ABD);
    CHECK_EQ(sc.npanic, 2u);
    CHECK(sc.panic[0].pa == 0xAF100000u + 0x1A001 && sc.panic[0].len == strlen(pt));  /* highest first */
    CHECK(sc.panic[1].pa == 0xAF100000u + 0x9003);
    CHECK(sc.pram_nonzero == 2 && sc.pram_first == 0x10);

    /* "panic(" that is the kernel's own (loaded, unchanged) format string is not counted. */
    memset(mem + 0x1A001, 0, strlen(pt));
    memset(mem + 0x9003, 0, strlen(pt));
    {
        struct macho_image mi;
        CHECK(macho_parse(k, ks, &mi) == 0);
        uint32_t fo2 = mi.seg[0].fileoff + 0x40, va2 = mi.seg[0].vmaddr + 0x40;
        memcpy(k + fo2, "panic(cpu %d", 12);
        memcpy(mem + (va2 - 0x80000000), "panic(cpu %d", 12);
        xnu_pm_scan(&r, mem, pram, k, ks, &sc, NULL);
        CHECK_EQ(sc.npanic, 0u);
        mem[va2 - 0x80000000 + 10] = 'X';   /* same start, but bytes 0..5 still match: still the file's */
        xnu_pm_scan(&r, mem, pram, k, ks, &sc, NULL);
        CHECK_EQ(sc.npanic, 0u);
        memcpy(mem + (va2 - 0x80000000), "panic(", 6);
        k[fo2] = 'P';                       /* memory differs from the file: a real message */
        xnu_pm_scan(&r, mem, pram, k, ks, &sc, NULL);
        CHECK_EQ(sc.npanic, 1u);
    }

    /* No kernel file: frames are still found, callers are not classified. */
    xnu_pm_scan(&r, mem, NULL, NULL, 0, &sc, NULL);
    CHECK(sc.nframe == 1 && sc.frame[0].ncaller == 0 && sc.pram_nonzero == 0);
}

static void test_xnu_postmortem(void)
{
    /* A 4 MiB window standing in for physical memory at 0xAF100000. */
    static uint8_t mem[0x400000];
    struct xnu_record r;
    memset(&r, 0, sizeof(r));
    r.magic = XREC_MAGIC;
    r.magic_inv = ~XREC_MAGIC;
    r.version = XREC_VERSION;
    r.virt_base = 0x80000000;
    r.phys_base = 0xAF100000;
    r.mem_size = sizeof(mem);
    r.kernel_end = 0xAF100000 + 0x100000;
    r.top = 0xAF100000 + 0x200000;
    CHECK(xnu_record_valid(&r));

    /* Before the kernel ran: marker everywhere, msgbuf header with bufx 0. */
    for (uint32_t i = 0; i < 4096; i++)
        st_le32(mem + 0x200000 + 4 * i, XNU_MARKER);
    uint32_t hdr = 0xE8EF8, bufc_va = 0x80000000 + 0x13B50C;
    st_le32(mem + hdr, MSG_MAGIC);
    st_le32(mem + hdr + 4, 0x1000);
    st_le32(mem + hdr + 16, bufc_va);
    struct xnu_pm pm;
    xnu_pm_analyze(&r, mem, &pm);
    CHECK_EQ(pm.l1_marker_left, 4096u);
    CHECK_EQ(pm.l1_sections, 0u);
    CHECK(pm.msgbuf_found && pm.msg_bufx == 0);
    char text[8192];
    CHECK_EQ(xnu_pm_msgbuf_text(&r, mem, &pm, text, sizeof(text)), 0u);

    /* After: tables built, messages printed (ring wrapped once). */
    for (uint32_t i = 0; i < 4096; i++)
        st_le32(mem + 0x200000 + 4 * i, i < 271 ? ((0xAF1u + i) << 20) | 0x1C0E : (i == 4095 ? 0xAF209001 : 0));
    uint8_t *buf = mem + 0x13B50C;
    memset(buf, 'a', 0x1000);
    memcpy(buf, "NEW\n", 4);
    memcpy(buf + 4, "OLD", 3);
    st_le32(mem + hdr + 8, 4);           /* write index just past "NEW\n" */
    /* A decoy header with a buffer pointer outside the window is ignored. */
    st_le32(mem + 0x1000, MSG_MAGIC);
    st_le32(mem + 0x1004, 0x1000);
    st_le32(mem + 0x1008, 0x800);
    st_le32(mem + 0x1010, 0x90000000);
    xnu_pm_analyze(&r, mem, &pm);
    CHECK_EQ(pm.l1_marker_left, 0u);
    CHECK_EQ(pm.l1_sections, 271u);
    CHECK_EQ(pm.l1_tables, 1u);
    CHECK(pm.msgbuf_found);
    CHECK_EQ(pm.msgbuf_pa, 0xAF100000u + hdr);
    CHECK_EQ(pm.bufc_va, 0x80000000u + 0x13B50C);
    uint32_t n = xnu_pm_msgbuf_text(&r, mem, &pm, text, sizeof(text));
    CHECK_EQ(n, 0x1000u);
    CHECK(!memcmp(text, "OLD", 3) && !memcmp(text + n - 4, "NEW\n", 4));
    CHECK_EQ(xnu_pm_msgbuf_text(&r, mem, &pm, text, 10), 9u);

    r.magic_inv = 0;
    CHECK(!xnu_record_valid(&r));
    r.magic_inv = ~XREC_MAGIC;
    r.top = r.phys_base + r.mem_size;
    CHECK(!xnu_record_valid(&r));
}

/* The alignment fault seen on the phone: zero fill from an odd address. */
static void test_copy_fill32(void)
{
    static uint32_t backing[64];
    uint8_t *mem = (uint8_t *)backing;
    uint8_t src[200];
    for (int i = 0; i < 200; i++)
        src[i] = (uint8_t)(i * 7 + 1);
    for (int doff = 0; doff < 4; doff++)
        for (int soff = 0; soff < 4; soff++)
            for (int n = 0; n < 23; n++) {
                memset(mem, 0xCC, sizeof(backing));
                k_copy32(mem + 8 + doff, src + soff, (size_t)n);
                CHECK(!memcmp(mem + 8 + doff, src + soff, (size_t)n));
                CHECK(mem[7 + doff] == 0xCC && mem[8 + doff + n] == 0xCC);
            }
    /* __PRELINK_INFO's tail: filesize 0x83d8d -> fill begins at offset 1 mod 4. */
    for (int off = 0; off < 4; off++)
        for (int n = 0; n < 23; n++) {
            memset(mem, 0xCC, sizeof(backing));
            k_fill32(mem + 16 + off, 0, (size_t)n);
            int ok = 1;
            for (int i = 0; i < n; i++)
                ok &= mem[16 + off + i] == 0;
            CHECK(ok);
            CHECK(mem[15 + off] == 0xCC && mem[16 + off + n] == 0xCC);
        }
    memset(mem, 0, sizeof(backing));
    k_fill32(mem + 1, 0xA5B6C7D8u, 11);   /* pattern stays in phase with aligned words */
    CHECK_EQ(ld_le32(mem + 4), 0xA5B6C7D8u);
    CHECK_EQ(ld_le32(mem + 8), 0xA5B6C7D8u);
    CHECK(mem[1] == 0xC7 && mem[2] == 0xB6 && mem[3] == 0xA5 && mem[0] == 0);
}

/* shim/include/smp.h: the secure call and power sequence, checked bit by bit. */
static void test_smp(void)
{
    /* BOOT (1) / SET_ADDR (1), 2 arguments, register class, IRQs masked. */
    CHECK_EQ(smp_scm_legacy_id(1, 1, 2), 0x00401222u);
    CHECK_EQ(smp_cold_flag(0), 0);
    CHECK_EQ(smp_cold_flag(1) | smp_cold_flag(2) | smp_cold_flag(3), 0x29u);
    /* Each step changes only the bits it means to. */
    CHECK_EQ(smp_pwr_ctl_steps[0], (1u << 5) | (1u << 4) | (1u << 1) | (1u << 0));
    CHECK_EQ(smp_pwr_ctl_steps[0] & ~smp_pwr_ctl_steps[1], 1u << 1);               /* memory clamp off */
    CHECK_EQ(smp_pwr_ctl_steps[2] ^ smp_pwr_ctl_steps[1], 1u << 3);                /* L2DT_SLP on */
    CHECK_EQ(smp_pwr_ctl_steps[3], (smp_pwr_ctl_steps[2] | (1u << 17)) & ~1u);     /* clamp off */
    CHECK_EQ(smp_pwr_ctl_steps[4], smp_pwr_ctl_steps[3] & ~((1u << 4) | (1u << 5))); /* out of reset */
    CHECK_EQ(smp_pwr_ctl_steps[5], smp_pwr_ctl_steps[4] | (1u << 7));               /* powered up */
    /* Layout: pen and mailbox in the last page of the persistent-log region, apart. */
    CHECK_EQ(SMP_PAGE_PHYS, 0xBFF00000u + 0x100000u - 0x1000u);
    CHECK_EQ(SMP_PEN_PHYS + SMP_MBOX_OFF, SMP_MBOX_PHYS);
    CHECK(SMP_PEN_MAX <= SMP_MBOX_OFF);
    CHECK(SMP_MB_PWR_CTL + 16u <= 0x100u);
    CHECK(SMP_PEN_PHYS - SMP_PAGE_PHYS >= 0x100u);   /* above the boot record */
    CHECK(SMP_MB_ENTRY >= SMP_MB_PWR_CTL + 16u && SMP_MB_TTB + 4u <= 0x100u);

    /* Bring-up table: 16 KiB aligned, below the SMP page, inside the log region. */
    CHECK_EQ(SMP_TTB_PHYS & (SMP_TTB_SIZE - 1u), 0u);
    CHECK(SMP_TTB_PHYS >= 0xBFF00000u && SMP_TTB_PHYS + SMP_TTB_SIZE <= SMP_PAGE_PHYS);
    /* The kernel at 0x8C300000 (run 43 layout): identity 0x8C3, window 0x800, same section. */
    CHECK_EQ(smp_ttb_ident_index(0x8C300000u), 0x8C3u);
    CHECK_EQ(smp_ttb_window_index(), 0x800u);
    CHECK_EQ(smp_ttb_entry(0x8C300000u), 0x8C31140Eu);
    /* The whole MMU-on run (0x800863e4..0x80086414, the literal) is in that section. */
    CHECK_EQ((0x80086414u - SMP_KERNEL_VIRT) >> 20, SMP_MMU_ON_CODE >> 20);
    /* Both entries are walked through TTBR1 (TTBCR.N = 2: VAs from 0x40000000). */
    CHECK(smp_ttb_window_index() >= 0x400u && smp_ttb_ident_index(0xAF100000u) >= 0x400u);
    /* Function codes as the device tree stores them (bytes "DIPI", "eroC"). */
    CHECK(memcmp(&(uint32_t){ SMP_FN_IPID }, "DIPI", 4) == 0);
    CHECK(memcmp(&(uint32_t){ SMP_FN_CORE }, "eroC", 4) == 0);
    CHECK(memcmp(&(uint32_t){ SMP_PH_AIC }, "\0\0\0\x0e", 4) == 0);
}

/* /cpus as on N94AP, after xnu_disable_iphone_devices (cpu1 "~pu"). */
static uint32_t make_cpus_adt(struct tb *t, const char *cpu1_type)
{
    static const uint8_t core0[12] = { 0, 0, 0, 0x10, 'e', 'r', 'o', 'C', 1, 0, 0, 0 };
    static const uint8_t core1[12] = { 0, 0, 0, 0x10, 'e', 'r', 'o', 'C', 2, 0, 0, 0 };
    static const uint8_t ipi[4][12] = {
        { 0, 0, 0, 0x0e, 'D', 'I', 'P', 'I', 0xc0, 0, 0, 0 }, { 0, 0, 0, 0x0e, 'D', 'I', 'P', 'I', 0xc1, 0, 0, 0 },
        { 0, 0, 0, 0x0e, 'D', 'I', 'P', 'I', 0xc2, 0, 0, 0 }, { 0, 0, 0, 0x0e, 'D', 'I', 'P', 'I', 0xc3, 0, 0, 0 },
    };
    static const uint8_t idle[8] = { 0, 0, 0, 0x10, 'I', 'u', 'p', 'c' };
    static const uint8_t cache[8] = { 0, 0, 0, 0x12, 'c', 't', 'm', 'p' };
    memset(t, 0, sizeof(*t));
    tb_node(t, 1, 1);
    tb_prop(t, "name", "device-tree", 12, 0);
    tb_node(t, 1, 2);
    tb_prop(t, "name", "cpus", 5, 0);
    for (int c = 0; c < 2; c++) {
        tb_node(t, 8, 0);
        tb_prop(t, "name", c ? "cpu1" : "cpu0", 5, 0);
        tb_prop(t, "device_type", c ? cpu1_type : "cpu", 4, 0);
        tb_prop(t, "function-enable_core", c ? core1 : core0, 12, 0);
        tb_prop(t, "function-ipi_dispatch", ipi[2 * c], 12, 0);
        tb_prop(t, "function-ipi_dispatch_other", ipi[2 * c + 1], 12, 0);
        tb_prop(t, "function-cpu_idle", idle, 8, 0);
        tb_prop(t, "function-platform_cache", cache, 8, 0);
        tb_prop(t, "reg", (uint8_t[4]){ (uint8_t)c, 0, 0, 0 }, 4, 0);
    }
    return t->n;
}

static void test_smp_dt(void)
{
    static struct tb t;
    struct adt a;
    uint32_t n = make_cpus_adt(&t, "~pu");
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    CHECK_EQ(xnu_smp_dt(&a), 0);
    for (uint32_t c = 0; c < 2; c++) {
        int node = adt_find(&a, c ? "/cpus/cpu1" : "/cpus/cpu0");
        CHECK(node > 0);
        CHECK(memcmp(adt_prop_value(&a, adt_prop(&a, node, "device_type")), "cpu", 4) == 0);
        const uint8_t *v = adt_prop_value(&a, adt_prop(&a, node, "function-enable_core"));
        CHECK(ld_le32(v) == SMP_PH_PMGR && ld_le32(v + 4) == SMP_FN_CORE && ld_le32(v + 8) == c);
        v = adt_prop_value(&a, adt_prop(&a, node, "function-ipi_dispatch"));
        CHECK(ld_le32(v) == SMP_PH_AIC && ld_le32(v + 4) == SMP_FN_IPID && ld_le32(v + 8) == (SMP_IPI_SELF | c));
        v = adt_prop_value(&a, adt_prop(&a, node, "function-ipi_dispatch_other"));
        CHECK(ld_le32(v) == SMP_PH_AIC && ld_le32(v + 8) == 0);
        CHECK(adt_prop(&a, node, "function-cpu_idle") < 0 && adt_prop(&a, node, "function-cpu_idle~") > 0);
        CHECK(adt_prop(&a, node, "function-platform_cache") < 0 &&
              adt_prop(&a, node, "function-platform_cache~") > 0);
    }
    CHECK_EQ(adt_open(&a, t.b, n), 0);   /* layout unchanged */
    CHECK_EQ(a.size, n);
    CHECK(xnu_smp_dt(&a) > 0);           /* a second run: already edited, refused */

    /* cpu1 not disabled as expected: nothing is touched. */
    n = make_cpus_adt(&t, "cpu");
    static uint8_t before[sizeof(t.b)];
    memcpy(before, t.b, n);
    CHECK_EQ(adt_open(&a, t.b, n), 0);
    CHECK(xnu_smp_dt(&a) > 0);
    CHECK(memcmp(before, t.b, n) == 0);
}

int main(int argc, char **argv)
{
    fixture_dir = argc > 1 ? argv[1] : "out/host";
    test_printf();
    test_smp();
    test_smp_dt();
    test_crc();
    test_copy_fill32();
    test_fdt_downstream();
    test_fdt_mainline();
    test_memmap();
    test_fb_formats();
    test_fb_logo();
    test_font();
    test_console();
    test_plog();
    test_payload();
    test_mdp_pick();
    test_mdp_vig_plan();
    test_macho();
    test_adt();
    test_xnu_plan();
    test_xnu_plan_hole();
    test_xnu_bootargs_and_dt();
    test_xnu_postmortem();
    test_no_effaceable_storage();
    test_xnu_disable();
    test_lzss();
    test_lzma();
    test_mmu();
    test_xnu_plan_split();
    test_identity_late();
    test_xnu_nvram();
    test_macho_symbol();
    test_xnu_pm_procs();
    test_xnu_pm_diff();
    test_xnu_pm_scan();
    test_xnu_va_walk();
    test_xnu_unpack7();
    render_screen();
    printf("host tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
