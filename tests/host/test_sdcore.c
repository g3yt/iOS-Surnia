/*
 * Host tests for kext/msmfb/sdcore.c: the hardware-free half of the
 * SD/eMMC driver.
 */
#include <stdio.h>
#include <string.h>

#include "sdcore.h"

static int checks, failures;

#define CHECK(c)                                                                     \
    do {                                                                             \
        checks++;                                                                    \
        if (!(c)) {                                                                  \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c);   \
        }                                                                            \
    } while (0)

#define EQ(a, b)                                                                     \
    do {                                                                             \
        unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b); \
        checks++;                                                                    \
        if (a_ != b_) {                                                              \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: %s = %#llx, expected %#llx\n", __FILE__, __LINE__, #a, a_, b_); \
        }                                                                            \
    } while (0)

/* 16 big-endian bytes (as cards and Linux sysfs print them) -> 4 words. */
static void words(const unsigned char b[16], uint32_t w[4])
{
    for (int i = 0; i < 4; i++)
        w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 | (uint32_t)b[4 * i + 2] << 8 |
               b[4 * i + 3];
}

/* What the SDHCI RESPONSE registers hold for a 136-bit response whose
 * register content (bits 127..0) is `w`: bits 127..8 shifted down by 8. */
static void as_sdhci(const uint32_t w[4], uint32_t regs[4])
{
    regs[0] = w[3] >> 8 | w[2] << 24;
    regs[1] = w[2] >> 8 | w[1] << 24;
    regs[2] = w[1] >> 8 | w[0] << 24;
    regs[3] = w[0] >> 8;
}

static void test_cmd_reg(void)
{
    /* idx << 8 | flags: Linux sdhci_send_command */
    EQ(sd_cmd_reg(0, SD_RSP_NONE, 0), 0x0000);
    EQ(sd_cmd_reg(17, SD_RSP_R1, 1), 0x113A);
    EQ(sd_cmd_reg(7, SD_RSP_R1B, 0), 0x071B);
    EQ(sd_cmd_reg(2, SD_RSP_R2, 0), 0x0209);
    EQ(sd_cmd_reg(41, SD_RSP_R3, 0), 0x2902);
    EQ(sd_cmd_reg(8, SD_RSP_R1, 1), 0x083A);       /* eMMC SEND_EXT_CSD */

    EQ(sd_xfer_mode(1, 1), SDHCI_TRNS_BLK_CNT_EN | SDHCI_TRNS_READ);
    EQ(sd_xfer_mode(1, 0), SDHCI_TRNS_BLK_CNT_EN);
    EQ(sd_xfer_mode(8, 1), SDHCI_TRNS_BLK_CNT_EN | SDHCI_TRNS_READ | SDHCI_TRNS_MULTI | SDHCI_TRNS_AUTO_CMD12);
    EQ(sd_xfer_mode(128, 0), SDHCI_TRNS_BLK_CNT_EN | SDHCI_TRNS_MULTI | SDHCI_TRNS_AUTO_CMD12);
}

static void test_r2_and_csd(void)
{
    /* SanDisk 8 GB SDHC CSD as Linux prints it (CRC byte zeroed). */
    static const unsigned char sdhc[16] = { 0x40, 0x0e, 0x00, 0x32, 0x5b, 0x59, 0x00, 0x00,
                                            0x3b, 0x37, 0x7f, 0x80, 0x0a, 0x40, 0x40, 0x00 };
    uint32_t csd[4], regs[4], back[4];
    words(sdhc, csd);
    as_sdhci(csd, regs);
    sd_r2_unpack(regs, back);
    CHECK(!memcmp(back, csd, sizeof(csd)));
    EQ(sd_bits(csd, 126, 2), 1);                   /* CSD_STRUCTURE 2.0 */
    EQ(sd_bits(csd, 48, 22), 0x3b37);              /* C_SIZE */
    EQ(sd_csd_sectors(csd, 0), (0x3b37ull + 1) * 1024);

    /* SD CSD 1.0: C_SIZE 0xF13, C_SIZE_MULT 7, READ_BL_LEN 10 (2 GB card):
     * (0xF13 + 1) << 9 blocks of 1024 bytes. */
    uint32_t v1[4] = { 0 };
    v1[1] |= 10u << 16;                            /* READ_BL_LEN [83:80] */
    v1[1] |= 0xF13u >> 2;                          /* C_SIZE [73:62]: high 10 bits in [73:64] */
    v1[2] |= (0xF13u & 3u) << 30;                  /*                 low 2 bits in [63:62] */
    v1[2] |= 7u << 15;                             /* C_SIZE_MULT [49:47] */
    EQ(sd_bits(v1, 62, 12), 0xF13);
    EQ(sd_bits(v1, 47, 3), 7);
    EQ(sd_bits(v1, 80, 4), 10);
    EQ(sd_csd_sectors(v1, 0), (0xF13ull + 1) << 9 << 1);

    /* Same fields on an MMC: identical formula; C_SIZE 0xFFF means "see EXT_CSD". */
    EQ(sd_csd_sectors(v1, 1), (0xF13ull + 1) << 9 << 1);
    uint32_t big[4] = { 0x90000000u, 0x000f03ffu, 0xc0000000u | (7u << 15), 0 };
    EQ(sd_bits(big, 62, 12), 0xFFF);
    EQ(sd_csd_sectors(big, 1), 0);

    /* Reserved CSD structure on SD, or a bad block length: no capacity. */
    uint32_t bad[4] = { 0x80000000u, 0, 0, 0 };
    EQ(sd_csd_sectors(bad, 0), 0);
    uint32_t badlen[4] = { 0, 15u << 16, 0, 0 };
    EQ(sd_csd_sectors(badlen, 0), 0);

    /* sd_bits across a word boundary */
    uint32_t r[4] = { 0, 0x00000003u, 0xC0000000u, 0 };
    EQ(sd_bits(r, 62, 4), 0xF);
    EQ(sd_bits(r, 0, 32), 0);
    EQ(sd_bits(r, 64, 2), 3);
}

static void test_ext_csd(void)
{
    uint8_t ext[512] = { 0 };
    /* 7.28 GiB eMMC: SEC_COUNT 0x00E90000, little-endian bytes 212..215 */
    ext[212] = 0x00;
    ext[213] = 0x00;
    ext[214] = 0xE9;
    ext[215] = 0x00;
    EQ(sd_ext_csd_sectors(ext), 0x00E90000u);
    ext[215] = 0x01;
    EQ(sd_ext_csd_sectors(ext), 0x01E90000u);

    /* CMD6 write byte (access 3) BUS_WIDTH := 2 (8-bit) */
    EQ(sd_mmc_switch_arg(EXT_CSD_BUS_WIDTH, 2), 0x03B70200u);
    EQ(sd_mmc_switch_arg(EXT_CSD_BUS_WIDTH, 0), 0x03B70000u);
}

static void test_cid(void)
{
    /* SD: MID 03, OID "SD", PNM "SL08G", PRV 8.0, PSN 12345678, MDT 0x0c5 */
    static const unsigned char sd[16] = { 0x03, 'S', 'D', 'S', 'L', '0', '8', 'G',
                                          0x80, 0x12, 0x34, 0x56, 0x78, 0x00, 0xc5, 0x00 };
    uint32_t cid[4];
    struct sd_ident id;
    words(sd, cid);
    sd_cid_decode(cid, 0, &id);
    EQ(id.mid, 0x03);
    CHECK(!strcmp(id.name, "SL08G"));
    CHECK(!strcmp(id.rev, "8.0"));
    EQ(id.serial, 0x12345678u);

    /* MMC: MID 15, CBX 1, OID 00, PNM "8GTF4R", PRV 2.1, PSN deadbeef */
    static const unsigned char mmc[16] = { 0x15, 0x01, 0x00, '8', 'G', 'T', 'F', '4',
                                           'R', 0x21, 0xde, 0xad, 0xbe, 0xef, 0x7d, 0x00 };
    words(mmc, cid);
    sd_cid_decode(cid, 1, &id);
    EQ(id.mid, 0x15);
    CHECK(!strcmp(id.name, "8GTF4R"));
    CHECK(!strcmp(id.rev, "2.1"));
    EQ(id.serial, 0xdeadbeefu);

    /* Non-printing name bytes */
    static const unsigned char junk[16] = { 0x00, 0, 0, 0x01, 'A', 0xff, 'B', 0x7f };
    words(junk, cid);
    sd_cid_decode(cid, 0, &id);
    CHECK(!strcmp(id.name, "?A?B?"));
}

static void test_rcg(void)
{
    /* gcc-msm8916.c ftbl_gcc_sdcc1_apps_clk; F(rate, src, div, m, n):
     * CFG = (2 div - 1) | src << 8 | dual-edge when m != n; N = ~(n - m),
     * D = ~(2d) with 2d = clamp(n, m, 2 (n - m)) = n here. */
    const struct rcg_setting *s = sd_rcg_for(400000);
    CHECK(s != 0);
    if (s) {
        EQ(s->cfg, 0x2000u | 23u);                 /* XO / 12, dual edge */
        EQ(s->m, 1);
        EQ(s->n, 0xFC);
        EQ(s->d, 0xFB);
        CHECK(s->mnd);
    }
    s = sd_rcg_for(25000000);
    CHECK(s != 0);
    if (s) {
        EQ(s->cfg, 0x2000u | 0x100u | 31u);       /* GPLL0 / 16, 1/2 */
        EQ(s->m, 1);
        EQ(s->n, 0xFE);
        EQ(s->d, 0xFD);
    }
    s = sd_rcg_for(50000000);
    CHECK(s != 0);
    if (s) {
        EQ(s->cfg, 0x100u | 31u);                  /* GPLL0 / 16, no MND */
        CHECK(!s->mnd);
    }
    s = sd_rcg_for(144000);
    CHECK(s != 0);
    if (s) {
        EQ(s->cfg, 0x2000u | 31u);
        EQ(s->m, 3);
        EQ(s->n, (uint8_t)~22u);
        EQ(s->d, (uint8_t)~25u);
    }
    s = sd_rcg_for(20000000);
    CHECK(s && s->cfg == (0x2000u | 0x100u | 19u));
    CHECK(sd_rcg_for(100000000) == 0);
    CHECK(sd_rcg_for(0) == 0);
}

static void test_pldo(void)
{
    EQ(sd_pldo_uv(0), 1750000);
    EQ(sd_pldo_uv(0x60), 2950000);
    EQ(sd_pldo_uv(0x7F), 3337500);
    EQ(sd_pldo_vset(2950000), 0x60);
    EQ(sd_pldo_vset(2955000), 0x60);              /* rounds down */
    EQ(sd_pldo_vset(1800000), 4);
    EQ(sd_pldo_vset(3337500), 0x7F);
    EQ(sd_pldo_vset(1749999), -1);
    EQ(sd_pldo_vset(3400000), -1);

    CHECK(sd_pldo_type_ok(0x21, 0x0A));           /* ULT P300 */
    CHECK(sd_pldo_type_ok(0x21, 0x2A));           /* ULT LV_P300 */
    CHECK(sd_pldo_type_ok(0x21, 0x08));
    CHECK(!sd_pldo_type_ok(0x21, 0x0C));           /* N-type */
    CHECK(!sd_pldo_type_ok(0x04, 0x0A));           /* not an LDO */
    CHECK(!sd_pldo_type_ok(0x00, 0x00));
}

static void test_pads(void)
{
    /* sdc2 from all-zero: clk 16 mA no pull; cmd/data pull-up 10 mA */
    EQ(sd_pad_ctl(0, 2), (7u << 6) | (3u << 11) | (4u << 3) | (3u << 9) | 4u);
    /* sdc2: a clk pull (bit 14) is cleared, unrelated bits kept */
    EQ(sd_pad_ctl((3u << 14) | (1u << 31), 2), (1u << 31) | (7u << 6) | (3u << 11) | (4u << 3) | (3u << 9) | 4u);
    /* sdc1: clk pull at bit 13 */
    EQ(sd_pad_ctl(3u << 13, 1), (7u << 6) | (3u << 11) | (4u << 3) | (3u << 9) | 4u);
    /* sdc1 must not touch bit 14 */
    EQ(sd_pad_ctl(1u << 15, 1) & (1u << 15), 1u << 15);
}

static void test_r1(void)
{
    /* tran state, ready for data, no errors (typical CMD13 answer 0x900) */
    EQ(R1_STATE(0x900u), R1_STATE_TRAN);
    CHECK(0x900u & R1_READY_FOR_DATA);
    EQ(0x900u & R1_ERRORS, 0);
    /* OUT_OF_RANGE, ADDRESS_ERROR, CC_ERROR, ERROR are errors; APP_CMD is not */
    CHECK((1u << 31) & R1_ERRORS);
    CHECK((1u << 30) & R1_ERRORS);
    CHECK((1u << 20) & R1_ERRORS);
    CHECK((1u << 19) & R1_ERRORS);
    EQ((1u << 5) & R1_ERRORS, 0);
    EQ(R1_READY_FOR_DATA & R1_ERRORS, 0);
}

int main(void)
{
    test_cmd_reg();
    test_r2_and_csd();
    test_ext_csd();
    test_cid();
    test_rcg();
    test_pldo();
    test_pads();
    test_r1();
    printf("test_sdcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
