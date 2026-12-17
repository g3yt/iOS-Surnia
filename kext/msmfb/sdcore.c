#include "sdcore.h"

uint16_t sd_cmd_reg(unsigned idx, enum sd_resp rsp, int data)
{
    uint16_t f;
    switch (rsp) {
    case SD_RSP_R1:  f = SDHCI_CMD_RESP_48 | SDHCI_CMD_CRC | SDHCI_CMD_INDEX; break;
    case SD_RSP_R1B: f = SDHCI_CMD_RESP_48_BSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX; break;
    case SD_RSP_R2:  f = SDHCI_CMD_RESP_136 | SDHCI_CMD_CRC; break;
    case SD_RSP_R3:  f = SDHCI_CMD_RESP_48; break;
    default:         f = SDHCI_CMD_RESP_NONE; break;
    }
    if (data)
        f |= SDHCI_CMD_DATA;
    return (uint16_t)(((idx & 0x3Fu) << 8) | f);
}

uint16_t sd_xfer_mode(uint32_t blocks, int read)
{
    uint16_t m = SDHCI_TRNS_BLK_CNT_EN;
    if (blocks > 1)
        m |= SDHCI_TRNS_MULTI | SDHCI_TRNS_AUTO_CMD12;
    if (read)
        m |= SDHCI_TRNS_READ;
    return m;
}

void sd_r2_unpack(const uint32_t regs[4], uint32_t out[4])
{
    /* Linux sdhci_read_rsp_136: shift the 120 bits up by one byte. */
    for (int i = 0; i < 4; i++) {
        out[i] = regs[3 - i] << 8;
        if (i != 3)
            out[i] |= regs[2 - i] >> 24;
    }
}

uint32_t sd_bits(const uint32_t r[4], unsigned start, unsigned size)
{
    /* Linux UNSTUFF_BITS: r[0] holds bits 127..96. */
    unsigned off = 3 - start / 32, shift = start & 31;
    uint32_t mask = size < 32 ? (1u << size) - 1u : 0xFFFFFFFFu;
    uint32_t v = r[off] >> shift;
    if (size + shift > 32)
        v |= r[off - 1] << ((32 - shift) & 31);
    return v & mask;
}

uint64_t sd_csd_sectors(const uint32_t csd[4], int mmc)
{
    unsigned structure = sd_bits(csd, 126, 2);
    if (!mmc && structure == 1) {
        uint64_t c_size = sd_bits(csd, 48, 22);
        return (c_size + 1) * 1024u;
    }
    if (!mmc && structure != 0)
        return 0;
    uint32_t c_size = sd_bits(csd, 62, 12);
    uint32_t mult = sd_bits(csd, 47, 3);
    uint32_t bl_len = sd_bits(csd, 80, 4);
    if (mmc && c_size == 0xFFFu)
        return 0;
    if (bl_len < 9 || bl_len > 11)
        return 0;
    uint64_t blocks = (uint64_t)(c_size + 1) << (mult + 2);
    return blocks << (bl_len - 9);
}

uint32_t sd_ext_csd_sectors(const uint8_t ext[512])
{
    const uint8_t *p = ext + EXT_CSD_SEC_COUNT;
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

uint32_t sd_mmc_switch_arg(unsigned index, unsigned value)
{
    /* Access 3 = write byte; command set 0. */
    return (3u << 24) | ((index & 0xFFu) << 16) | ((value & 0xFFu) << 8);
}

static char printable(uint32_t c)
{
    return (c >= 0x20 && c < 0x7F) ? (char)c : '?';
}

static void rev_string(char *out, unsigned major, unsigned minor)
{
    out[0] = (char)('0' + major % 10);
    out[1] = '.';
    out[2] = (char)('0' + minor % 10);
    out[3] = 0;
}

void sd_cid_decode(const uint32_t cid[4], int mmc, struct sd_ident *id)
{
    if (mmc) {
        /* MMC: MID [127:120], PNM [103:56], PRV [55:48], PSN [47:16] */
        id->mid = sd_bits(cid, 120, 8);
        for (int i = 0; i < 6; i++)
            id->name[i] = printable(sd_bits(cid, 96 - 8 * (unsigned)i, 8));
        id->name[6] = 0;
        rev_string(id->rev, sd_bits(cid, 52, 4), sd_bits(cid, 48, 4));
        id->serial = sd_bits(cid, 16, 32);
    } else {
        /* SD: MID [127:120], PNM [103:64], PRV [63:56], PSN [55:24] */
        id->mid = sd_bits(cid, 120, 8);
        for (int i = 0; i < 5; i++)
            id->name[i] = printable(sd_bits(cid, 96 - 8 * (unsigned)i, 8));
        id->name[5] = 0;
        rev_string(id->rev, sd_bits(cid, 60, 4), sd_bits(cid, 56, 4));
        id->serial = sd_bits(cid, 24, 32);
    }
}

/*
 * F(rate, src, div, m, n): CFG = (2 * div - 1) | src << 8 | (m != n ? 2 << 12),
 * M = m, N = ~(n - m), D = ~n (clk-rcg2.c), 8-bit MND fields. XO = 0,
 * GPLL0 (800 MHz) = 1.
 */
#define RCG(rate, src, div2, m, n)                                              \
    { rate, ((div2) - 1u) | ((uint32_t)(src) << 8) | ((n) && (m) != (n) ? 2u << 12 : 0u), \
      (m), (uint32_t)(~((n) - (m))) & 0xFFu, (uint32_t)(~(n)) & 0xFFu, (n) != 0 }

static const struct rcg_setting rcg_table[] = {
    RCG(144000u, 0, 32u, 3u, 25u),
    RCG(400000u, 0, 24u, 1u, 4u),
    RCG(20000000u, 1, 20u, 1u, 4u),
    RCG(25000000u, 1, 32u, 1u, 2u),
    RCG(50000000u, 1, 32u, 0u, 0u),
};

const struct rcg_setting *sd_rcg_for(uint32_t rate)
{
    for (unsigned i = 0; i < sizeof(rcg_table) / sizeof(rcg_table[0]); i++)
        if (rcg_table[i].rate == rate)
            return &rcg_table[i];
    return 0;
}

uint32_t sd_pldo_uv(uint8_t vset)
{
    return PLDO_MIN_UV + (uint32_t)vset * PLDO_STEP_UV;
}

int sd_pldo_vset(uint32_t uv)
{
    if (uv < PLDO_MIN_UV || uv > PLDO_MAX_UV)
        return -1;
    return (int)((uv - PLDO_MIN_UV) / PLDO_STEP_UV);
}

int sd_pldo_type_ok(uint8_t type, uint8_t subtype)
{
    if (type != 0x21)
        return 0;
    switch (subtype) {
    case 0x08: case 0x09: case 0x0a: case 0x0b:             /* P50 P150 P300 P600 */
    case 0x28: case 0x29: case 0x2a: case 0x2d:             /* LV_P50 LV_P150 LV_P300 LV_P450 */
        return 1;
    default:
        return 0;
    }
}

static uint32_t set_field(uint32_t v, unsigned shift, unsigned width, uint32_t val)
{
    uint32_t mask = ((1u << width) - 1u) << shift;
    return (v & ~mask) | ((val << shift) & mask);
}

uint32_t sd_pad_ctl(uint32_t old, int slot)
{
    /* pull: 0 none, 3 up; drive: mA / 2 - 1 */
    uint32_t v = old;
    v = set_field(v, slot == 1 ? 13u : 14u, 2, 0);   /* clk: no pull */
    v = set_field(v, 6, 3, 7);                      /* clk: 16 mA */
    v = set_field(v, 11, 2, 3);                     /* cmd: pull-up */
    v = set_field(v, 3, 3, 4);                      /* cmd: 10 mA */
    v = set_field(v, 9, 2, 3);                      /* data: pull-up */
    v = set_field(v, 0, 3, 4);                      /* data: 10 mA */
    return v;
}
