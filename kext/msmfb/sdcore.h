/*
 * SD/MMC pieces of the MSM8916 SDHCI driver that need no hardware: command
 * register encoding, 136-bit response unpacking, CSD/CID/EXT_CSD decoding,
 * the GCC SDCC clock settings and the PM8916 LDO voltage encoding.
 * Host-tested by tests/host/test_sdcore.c.
 */
#ifndef MSMFB_SDCORE_H
#define MSMFB_SDCORE_H

#include <stdint.h>

/* ---- SDHCI command register (upper half of the 0x0C word) ---- */
enum sd_resp {
    SD_RSP_NONE = 0,
    SD_RSP_R1,      /* 48 bit, CRC, index (also R5, R6, R7) */
    SD_RSP_R1B,     /* R1 with busy on DAT0 */
    SD_RSP_R2,      /* 136 bit (CID, CSD), CRC */
    SD_RSP_R3,      /* 48 bit OCR, no CRC, no index */
};

#define SDHCI_CMD_RESP_NONE   0x00u
#define SDHCI_CMD_RESP_136    0x01u
#define SDHCI_CMD_RESP_48     0x02u
#define SDHCI_CMD_RESP_48_BSY 0x03u
#define SDHCI_CMD_CRC         0x08u
#define SDHCI_CMD_INDEX       0x10u
#define SDHCI_CMD_DATA        0x20u

/* Command register value for command `idx`. */
uint16_t sd_cmd_reg(unsigned idx, enum sd_resp rsp, int data);

/* SDHCI transfer mode bits (lower half of the 0x0C word). */
#define SDHCI_TRNS_BLK_CNT_EN 0x02u
#define SDHCI_TRNS_AUTO_CMD12 0x04u
#define SDHCI_TRNS_READ       0x10u
#define SDHCI_TRNS_MULTI      0x20u

uint16_t sd_xfer_mode(uint32_t blocks, int read);

/*
 * A 136-bit response as the SDHCI registers hold it (RESPONSE0..3 = bits
 * 8..127 of the response, CRC stripped) -> the CID/CSD as four words,
 * out[0] = bits 127..96 ... out[3] = bits 31..0 (bit 0, the end bit, 0).
 */
void sd_r2_unpack(const uint32_t regs[4], uint32_t out[4]);

/* Bits [start + size - 1 : start] of a 128-bit register held as above. */
uint32_t sd_bits(const uint32_t r[4], unsigned start, unsigned size);

/*
 * Capacity from a CSD, in 512-byte sectors. SD: CSD versions 1 and 2.
 * MMC: the CSD C_SIZE form; 0 when C_SIZE is 0xFFF (capacity is then in
 * EXT_CSD SEC_COUNT, sd_ext_csd_sectors).
 */
uint64_t sd_csd_sectors(const uint32_t csd[4], int mmc);

/* EXT_CSD (512 bytes) fields. */
#define EXT_CSD_PARTITION_CONFIG 179
#define EXT_CSD_BUS_WIDTH        183
#define EXT_CSD_REV              192
#define EXT_CSD_SEC_COUNT        212
uint32_t sd_ext_csd_sectors(const uint8_t ext[512]);

/* CMD6 (MMC SWITCH) argument writing `value` to EXT_CSD byte `index`. */
uint32_t sd_mmc_switch_arg(unsigned index, unsigned value);

/*
 * Card identity from the CID: manufacturer id, product name (5 chars for
 * SD, 6 for MMC; NUL-terminated, non-printing chars become '?') and
 * revision as "major.minor".
 */
struct sd_ident {
    uint32_t mid;
    char name[8];
    char rev[8];
    uint32_t serial;
};
void sd_cid_decode(const uint32_t cid[4], int mmc, struct sd_ident *id);

/* ---- R1 card status ---- */
#define R1_SWITCH_ERROR   (1u << 7)
#define R1_READY_FOR_DATA (1u << 8)
#define R1_STATE(s)       (((s) >> 9) & 0xFu)
#define R1_STATE_TRAN     4u
#define R1_ERRORS         0xFDF90008u   /* bits that mean the last command failed */

/* ---- GCC SDCC apps clock (gcc-msm8916.c ftbl_gcc_sdcc*_apps_clk) ---- */
struct rcg_setting {
    uint32_t rate;
    uint32_t cfg;       /* CFG_RCGR: SRC_DIV [4:0], SRC_SEL [10:8], MODE [13:12] */
    uint32_t m, n, d;   /* M/N/D registers (only written when mnd) */
    int mnd;
};
/* The setting for `rate` (144 kHz, 400 kHz, 20, 25 or 50 MHz), or 0. */
const struct rcg_setting *sd_rcg_for(uint32_t rate);

/* ---- PM8916 ULT P-type LDO (qcom_spmi-regulator.c ult_pldo_ranges) ---- */
#define PLDO_MIN_UV  1750000u
#define PLDO_MAX_UV  3337500u
#define PLDO_STEP_UV 12500u
uint32_t sd_pldo_uv(uint8_t vset);
/* VOLTAGE_SET value for the highest setting <= uv; -1 if out of range. */
int sd_pldo_vset(uint32_t uv);
/* TYPE 0x21 (ULT LDO) with a P-type subtype: ult_pldo encoding applies. */
int sd_pldo_type_ok(uint8_t type, uint8_t subtype);

/* ---- TLMM SDC pad control (pinctrl-msm8916.c SDC_PINGROUP) ---- */
/*
 * HDRV_PULL_CTL value with the default (active) configuration of the
 * mainline device tree: clk no pull 16 mA, cmd and data pull-up 10 mA.
 * `slot` 1 (sdc1: clk pull bit 13) or 2 (sdc2: clk pull bit 14); other
 * bits of `old` are kept.
 */
uint32_t sd_pad_ctl(uint32_t old, int slot);

#endif
