/*
 * MSM8916 SDHCI host + SD/eMMC card driver (see sdhc.h).
 *
 * Bring-up follows mainline Linux sdhci-msm (v4, "MCI present"): GCC block
 * reset, iface and core clocks, vendor-spec power-on value, HC_MODE_EN,
 * then a standard SDHCI host. MSM-specific: writes that change bus power
 * (POWER_CONTROL, RESET_ALL) raise a "power request" in CORE_PWRCTL_STATUS
 * that software must acknowledge in CORE_PWRCTL_CTL (Linux does it in the
 * pwr_irq handler; here it is polled). The card clock comes from the GCC
 * RCG with the SDHCI divider at 1, as in Linux.
 *
 * Polled PIO, one 512-byte block per buffer-ready status; multi-block
 * transfers stop with Auto-CMD12. 25 MHz, 4-bit SD / 8-bit eMMC.
 *
 * The eMMC holds Android and the bootloaders; this driver never writes
 * to it (sdhc_write refuses slot 1). The only state it changes on the
 * eMMC is the volatile bus width (EXT_CSD 183).
 *
 * TODO, each with its next step:
 *  - ADMA2 instead of PIO: descriptors (attr | len << 16, addr) in an
 *    IOMallocContiguous page, the host's ADMA system address at 0x58,
 *    HOST_CONTROL DMA select 2, and cache maintenance on the bounce buffer.
 *  - High speed (50 MHz): CMD6 function switch (SD) / HS_TIMING (eMMC),
 *    HOST_CONTROL HISPD, then the 50 MHz RCG entry.
 *  - Card insertion and removal after boot (GPIO 25 interrupt).
 */
#include "hw.h"
#include "iomap.h"
#include "kern.h"
#include "msmfb.h"
#include "sdhc.h"
#include "soc.h"

/* SDHCI registers, offsets in the "hc" region. */
#define SDHCI_BLOCK_SIZE      0x04u
#define SDHCI_BLOCK_COUNT     0x06u
#define SDHCI_ARGUMENT        0x08u
#define SDHCI_TRANSFER_MODE   0x0Cu
#define SDHCI_COMMAND         0x0Eu
#define SDHCI_RESPONSE        0x10u
#define SDHCI_BUFFER          0x20u
#define SDHCI_PRESENT_STATE   0x24u
#define  PRES_CMD_INHIBIT     (1u << 0)
#define  PRES_DAT_INHIBIT     (1u << 1)
#define SDHCI_HOST_CONTROL    0x28u
#define  HCTL_4BIT            0x02u
#define  HCTL_8BIT            0x20u
#define SDHCI_POWER_CONTROL   0x29u
#define  PWR_ON               0x01u
#define  PWR_300              0x0Cu
#define SDHCI_CLOCK_CONTROL   0x2Cu
#define  CLK_INT_EN           0x0001u
#define  CLK_INT_STABLE       0x0002u
#define  CLK_CARD_EN          0x0004u
#define SDHCI_TIMEOUT_CONTROL 0x2Eu
#define SDHCI_SOFTWARE_RESET  0x2Fu
#define  RESET_ALL            0x01u
#define  RESET_CMD            0x02u
#define  RESET_DATA           0x04u
#define SDHCI_INT_STATUS      0x30u
#define SDHCI_INT_ENABLE      0x34u
#define SDHCI_SIGNAL_ENABLE   0x38u
#define SDHCI_CAPABILITIES    0x40u
#define SDHCI_HOST_VERSION    0xFEu
#define INT_CMD_COMPLETE      (1u << 0)
#define INT_XFER_COMPLETE     (1u << 1)
#define INT_SPACE_AVAIL       (1u << 4)
#define INT_DATA_AVAIL        (1u << 5)
#define INT_ERRORS            0xFFFF8000u      /* ERROR summary and every error bit */
#define INT_ENABLE_MASK       0x03FF0033u

/* MSM registers: "core" region, and the vendor-spec register in "hc". */
#define CORE_MCI_VERSION      0x50u
#define CORE_HC_MODE          0x78u
#define  HC_MODE_EN           (1u << 0)
#define  FF_CLK_SW_RST_DIS    (1u << 13)
#define CORE_PWRCTL_STATUS    0xDCu
#define CORE_PWRCTL_MASK      0xE0u
#define CORE_PWRCTL_CLEAR     0xE4u
#define CORE_PWRCTL_CTL       0xE8u
#define  PWRCTL_BUS_MASK      0x3u             /* BUS_OFF | BUS_ON */
#define  PWRCTL_IO_MASK       0xCu             /* IO_LOW | IO_HIGH */
#define  PWRCTL_BUS_SUCCESS   (1u << 0)
#define  PWRCTL_IO_SUCCESS    (1u << 2)
#define VENDOR_SPEC           0x10Cu
#define  VENDOR_SPEC_POR      0x00000A9Cu
#define  IO_PAD_PWR_SWITCH_EN (1u << 15)
#define  IO_PAD_PWR_SWITCH    (1u << 16)       /* pads at 1.8 V */

#define BLOCK 512u
#define CHUNK 128u                             /* blocks per command */

struct slot_cfg {
    uint32_t hc, core, bcr, rcgr, apps_cbcr, ahb_cbcr, pad;
    unsigned width;
    const char *name;
};

static const struct slot_cfg slots[2] = {
    { SDHC1_HC, SDHC1_CORE, GCC_SDCC1_BCR, GCC_SDCC1_APPS_CMD_RCGR, GCC_SDCC1_APPS_CBCR,
      GCC_SDCC1_AHB_CBCR, TLMM_SDC1_HDRV_PULL, 8, "eMMC" },
    { SDHC2_HC, SDHC2_CORE, GCC_SDCC2_BCR, GCC_SDCC2_APPS_CMD_RCGR, GCC_SDCC2_APPS_CBCR,
      GCC_SDCC2_AHB_CBCR, TLMM_SDC2_HDRV_PULL, 4, "SD" },
};

#define LOG(h, fmt, ...) IOLog("msmsd%d: " fmt "\n", (h)->slot, ##__VA_ARGS__)

static const struct slot_cfg *cfg(const struct sdhc *h) { return &slots[h->slot - 1]; }

static uint32_t hr32(struct sdhc *h, uint32_t o) { return msm_readl(h->hc + o); }
static uint16_t hr16(struct sdhc *h, uint32_t o) { return msm_readw(h->hc + o); }
static uint8_t hr8(struct sdhc *h, uint32_t o) { return msm_readb(h->hc + o); }
static void hw32(struct sdhc *h, uint32_t o, uint32_t v) { msm_writel(v, h->hc + o); }
static void hw16(struct sdhc *h, uint32_t o, uint16_t v) { msm_writew(v, h->hc + o); }
static void hw8(struct sdhc *h, uint32_t o, uint8_t v) { msm_writeb(v, h->hc + o); }
static uint32_t cr32(struct sdhc *h, uint32_t o) { return msm_readl(h->core + o); }
static void cw32(struct sdhc *h, uint32_t o, uint32_t v) { msm_writel(v, h->core + o); }

/* Polls a 32-bit register until (v & mask) == want; 0 on success. */
static int poll32(uint32_t phys, uint32_t mask, uint32_t want, uint32_t us)
{
    for (uint32_t t = 0; t <= us; t += 10) {
        if ((msm_readl(phys) & mask) == want)
            return 0;
        IODelay(10);
    }
    return -1;
}

/* ---- clocks ---- */

static int gcc_branch_on(uint32_t cbcr)
{
    msm_writel(msm_readl(cbcr) | 1u, cbcr);
    return poll32(cbcr, GCC_CBCR_CLK_OFF, 0, 10000);
}

static int gcc_set_rate(struct sdhc *h, uint32_t rate)
{
    const struct rcg_setting *s = sd_rcg_for(rate);
    uint32_t r = cfg(h)->rcgr;
    if (!s)
        return -1;
    if (s->mnd) {
        msm_writel(s->m, r + 0x08u);
        msm_writel(s->n, r + 0x0Cu);
        msm_writel(s->d, r + 0x10u);
    }
    msm_writel((msm_readl(r + 0x04u) & ~0x371Fu) | s->cfg, r + 0x04u);
    msm_writel(msm_readl(r) | GCC_RCG_UPDATE, r);
    return poll32(r, GCC_RCG_UPDATE, 0, 10000);
}

static int set_clock(struct sdhc *h, uint32_t rate)
{
    hw16(h, SDHCI_CLOCK_CONTROL, 0);
    if (gcc_set_rate(h, rate)) {
        LOG(h, "GCC clock %u Hz did not take (CMD_RCGR %08x)", rate, msm_readl(cfg(h)->rcgr));
        return -1;
    }
    hw16(h, SDHCI_CLOCK_CONTROL, CLK_INT_EN);          /* divider 0: the GCC rate as is */
    for (int i = 0; i < 2000 && !(hr16(h, SDHCI_CLOCK_CONTROL) & CLK_INT_STABLE); i++)
        IODelay(10);
    if (!(hr16(h, SDHCI_CLOCK_CONTROL) & CLK_INT_STABLE)) {
        LOG(h, "internal clock not stable at %u Hz", rate);
        return -1;
    }
    hw16(h, SDHCI_CLOCK_CONTROL, CLK_INT_EN | CLK_CARD_EN);
    IODelay(1000);                                     /* >= 74 card clocks at 400 kHz */
    h->clock = rate;
    return 0;
}

/* ---- MSM power requests ---- */

/* Acknowledges a pending power request; waits up to `us` for one. */
static uint32_t pwr_ack(struct sdhc *h, uint32_t us)
{
    for (uint32_t t = 0; t <= us; t += 10) {
        uint32_t st = cr32(h, CORE_PWRCTL_STATUS) & 0xFu;
        if (st) {
            cw32(h, CORE_PWRCTL_CLEAR, st);
            cw32(h, CORE_PWRCTL_CTL, ((st & PWRCTL_BUS_MASK) ? PWRCTL_BUS_SUCCESS : 0) |
                                     ((st & PWRCTL_IO_MASK) ? PWRCTL_IO_SUCCESS : 0));
            return st;
        }
        IODelay(10);
    }
    return 0;
}

static int host_reset(struct sdhc *h, uint8_t mask)
{
    hw8(h, SDHCI_SOFTWARE_RESET, mask);
    for (int i = 0; i < 10000; i++) {
        if (!(hr8(h, SDHCI_SOFTWARE_RESET) & mask))
            return 0;
        IODelay(10);
    }
    LOG(h, "reset %x did not complete", mask);
    return -1;
}

/* ---- SD card power (PM8916 L11 = VDD, L12 = I/O) ---- */

static int sd_ldo_on(struct sdhc *h, uint16_t base, const char *name, uint32_t want_uv)
{
    uint8_t type = 0, sub = 0, en = 0, vset = 0;
    int rc = spmi_read(PM8916_SID_1, base + SPMI_REG_TYPE, &type);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_SUBTYPE, &sub);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_ENABLE, &en);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, &vset);
    if (rc) {
        LOG(h, "%s: PMIC read failed (%s)", name, spmi_strerror(rc));
        return -1;
    }
    if (!sd_pldo_type_ok(type, sub)) {
        /* Not the regulator this code knows how to program: leave it alone. */
        LOG(h, "%s: unexpected regulator type %02x/%02x; not touching it", name, type, sub);
        return -1;
    }
    uint32_t uv = sd_pldo_uv(vset);
    LOG(h, "%s: %s, %u uV", name, (en & 0x80u) ? "on" : "off", uv);
    if ((en & 0x80u) && uv >= 2700000u && uv <= want_uv + 100000u)
        return 0;
    int target = sd_pldo_vset(want_uv);
    if (target < 0)
        return -1;
    if (vset != (uint8_t)target)
        rc = spmi_write(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, (uint8_t)target);
    if (!rc && !(en & 0x80u))
        rc = spmi_write(PM8916_SID_1, base + SPMI_REG_ENABLE, (uint8_t)(en | 0x80u));
    if (rc) {
        LOG(h, "%s: cannot set %u uV (%s); TODO(sd-power): RPM",
            name, want_uv, spmi_strerror(rc));
        return -1;
    }
    IOSleep(5);
    spmi_read(PM8916_SID_1, base + SPMI_REG_ENABLE, &en);
    spmi_read(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, &vset);
    LOG(h, "%s: now %s, %u uV", name, (en & 0x80u) ? "on" : "off", sd_pldo_uv(vset));
    return (en & 0x80u) && vset == (uint8_t)target ? 0 : -1;
}

static int sd_card_present(void)
{
    /* GPIO 25: function gpio, input, pull-up (stock DT cd_on); low = card in. */
    msm_writel(0x3u, TLMM_GPIO_CFG(SURNIA_SD_CD_GPIO));
    IODelay(100);
    return !(msm_readl(TLMM_GPIO_IN_OUT(SURNIA_SD_CD_GPIO)) & 1u);
}

/* ---- commands ---- */

enum { DIR_NONE = 0, DIR_READ = 1, DIR_WRITE = 2 };

#define E_INHIBIT 0x1u   /* returned when the controller never became free */
#define E_NOCMPL  0x2u   /* no command-complete */
#define E_NODATA  0x4u   /* no buffer-ready / transfer-complete */

static uint32_t wait_int(struct sdhc *h, uint32_t want, uint32_t us)
{
    for (uint32_t t = 0; t <= us; t += 2) {
        uint32_t st = hr32(h, SDHCI_INT_STATUS);
        if (st & INT_ERRORS)
            return st;
        if (st & want)
            return st;
        IODelay(2);
    }
    return 0;
}

/* The controller finished nothing and reported no error: its state, and any
 * power request it may be waiting on answered. */
static void stalled(struct sdhc *h, unsigned idx)
{
    static uint32_t said;
    if (said++ < 12u)
        LOG(h, "CMD%u stalled: ps %08x pwr %x clk %04x cbcr %08x", idx, hr32(h, SDHCI_PRESENT_STATE),
            cr32(h, CORE_PWRCTL_STATUS), hr16(h, SDHCI_CLOCK_CONTROL), msm_readl(cfg(h)->apps_cbcr));
    pwr_ack(h, 0);
}

/*
 * One command, with an optional PIO data phase of `blocks` 512-byte blocks.
 * Returns 0, or the error interrupt bits (or an E_* code); resp[0..3] get the
 * response (R2: the CID/CSD words).
 */
static uint32_t cmd(struct sdhc *h, unsigned idx, uint32_t arg, enum sd_resp rsp, uint32_t *resp,
                    int dir, uint32_t blocks, void *buf)
{
    uint32_t inhibit = PRES_CMD_INHIBIT | ((dir || rsp == SD_RSP_R1B) ? PRES_DAT_INHIBIT : 0);
    if (poll32(h->hc + SDHCI_PRESENT_STATE, inhibit, 0, 200000)) {
        stalled(h, idx);
        host_reset(h, RESET_CMD | RESET_DATA);
        return E_INHIBIT;
    }
    int slow = h->clock < 1000000u;     /* 400 kHz: let the last command's 8 clocks, and each */
    if (slow)                           /* write's crossing into that clock, pass */
        IODelay(50);
    hw32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
    if (dir) {
        hw16(h, SDHCI_BLOCK_SIZE, BLOCK);
        hw16(h, SDHCI_BLOCK_COUNT, (uint16_t)blocks);
        hw16(h, SDHCI_TRANSFER_MODE, sd_xfer_mode(blocks, dir == DIR_READ));
    } else {
        hw16(h, SDHCI_TRANSFER_MODE, 0);
    }
    hw32(h, SDHCI_ARGUMENT, arg);
    if (slow)
        IODelay(20);
    hw16(h, SDHCI_COMMAND, sd_cmd_reg(idx, rsp, dir != DIR_NONE));

    uint32_t st = wait_int(h, INT_CMD_COMPLETE, 1000000);
    uint32_t err = !st ? E_NOCMPL : (st & INT_ERRORS);
    if (!st)
        stalled(h, idx);
    if (!err) {
        hw32(h, SDHCI_INT_STATUS, INT_CMD_COMPLETE);
        if (rsp == SD_RSP_R2) {
            uint32_t r[4];
            for (int i = 0; i < 4; i++)
                r[i] = hr32(h, SDHCI_RESPONSE + 4u * (uint32_t)i);
            if (resp)
                sd_r2_unpack(r, resp);
        } else if (resp) {
            resp[0] = hr32(h, SDHCI_RESPONSE);
        }
    }

    uint32_t *p = buf;
    for (uint32_t b = 0; !err && b < blocks && dir; b++) {
        uint32_t want = dir == DIR_READ ? INT_DATA_AVAIL : INT_SPACE_AVAIL;
        st = wait_int(h, want, 2000000);
        err = !st ? E_NODATA : (st & INT_ERRORS);
        if (err)
            break;
        hw32(h, SDHCI_INT_STATUS, want);
        volatile uint32_t *port = h->data_port;
        if (dir == DIR_READ)
            for (unsigned w = 0; w < BLOCK / 4u; w++)
                *p++ = *port;
        else
            for (unsigned w = 0; w < BLOCK / 4u; w++)
                *port = *p++;
    }
    if (!err && (dir || rsp == SD_RSP_R1B)) {
        /* Data done (and Auto-CMD12 sent), or the card's busy ended. */
        st = wait_int(h, INT_XFER_COMPLETE, 3000000);
        err = !st ? E_NODATA : (st & INT_ERRORS);
    }
    if (err) {
        hw32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
        host_reset(h, RESET_CMD | RESET_DATA);
    } else {
        hw32(h, SDHCI_INT_STATUS, INT_XFER_COMPLETE);
    }
    return err;
}

static uint32_t status(struct sdhc *h, uint32_t *st)
{
    return cmd(h, 13, h->rca << 16, SD_RSP_R1, st, DIR_NONE, 0, 0);
}

/* Waits until the card is back in the transfer state, ready for data. */
static int wait_ready(struct sdhc *h)
{
    for (int i = 0; i < 1000; i++) {
        uint32_t st = 0;
        if (!status(h, &st) && (st & R1_READY_FOR_DATA) && R1_STATE(st) == R1_STATE_TRAN)
            return 0;
        IOSleep(1);
    }
    return -1;
}

/* ---- controller bring-up ---- */

static int controller_init(struct sdhc *h)
{
    const struct slot_cfg *c = cfg(h);

    /* Block reset (Linux sdhci_msm_gcc_reset), then iface and core clocks. */
    msm_writel(msm_readl(c->bcr) | 1u, c->bcr);
    IODelay(300);
    msm_writel(msm_readl(c->bcr) & ~1u, c->bcr);
    IODelay(300);
    if (gcc_branch_on(c->ahb_cbcr) || gcc_set_rate(h, 400000u) || gcc_branch_on(c->apps_cbcr)) {
        LOG(h, "clocks did not start (AHB %08x, APPS %08x, RCG %08x)", msm_readl(c->ahb_cbcr),
            msm_readl(c->apps_cbcr), msm_readl(c->rcgr));
        return -1;
    }
    msm_writel(sd_pad_ctl(msm_readl(c->pad), h->slot), c->pad);

    /* sdhci_msm_probe: vendor spec to its power-on value, SDHCI mode on. */
    uint32_t vs = VENDOR_SPEC_POR | IO_PAD_PWR_SWITCH_EN;
    if (h->slot == SDHC_SLOT_EMMC)
        vs |= IO_PAD_PWR_SWITCH;                       /* eMMC I/O is L5, 1.8 V */
    hw32(h, VENDOR_SPEC, vs);
    cw32(h, CORE_HC_MODE, HC_MODE_EN);
    cw32(h, CORE_HC_MODE, cr32(h, CORE_HC_MODE) | FF_CLK_SW_RST_DIS);
    cw32(h, CORE_PWRCTL_MASK, 0xFu);
    pwr_ack(h, 0);

    LOG(h, "%s: MCI version %08x, SDHCI version %04x, caps %08x", c->name, cr32(h, CORE_MCI_VERSION),
        hr16(h, SDHCI_HOST_VERSION), hr32(h, SDHCI_CAPABILITIES));
    if (host_reset(h, RESET_ALL))
        return -1;
    pwr_ack(h, 10000);
    hw32(h, SDHCI_INT_ENABLE, INT_ENABLE_MASK);
    hw32(h, SDHCI_SIGNAL_ENABLE, 0);                   /* polled: no interrupts */
    hw8(h, SDHCI_TIMEOUT_CONTROL, 0x0E);
    hw8(h, SDHCI_HOST_CONTROL, 0);                     /* 1-bit, normal speed, no DMA */
    hw8(h, SDHCI_POWER_CONTROL, PWR_300 | PWR_ON);
    if (!(pwr_ack(h, 100000) & 0x2u))
        LOG(h, "no bus-on power request seen (PWRCTL %x); going on", cr32(h, CORE_PWRCTL_STATUS));
    /* Bus and I/O requests can come one after the other: answer them all. */
    while (pwr_ack(h, 5000))
        ;
    h->data_port = iomap_va(h->hc + SDHCI_BUFFER);
    return set_clock(h, 400000u);
}

/* ---- card bring-up ---- */

static int set_bus_width(struct sdhc *h, unsigned width)
{
    uint8_t ctl = hr8(h, SDHCI_HOST_CONTROL) & (uint8_t)~(HCTL_4BIT | HCTL_8BIT);
    if (width == 8)
        ctl |= HCTL_8BIT;
    else if (width == 4)
        ctl |= HCTL_4BIT;
    hw8(h, SDHCI_HOST_CONTROL, ctl);
    h->bus_width = width;
    return 0;
}

static int same_ext_csd(const uint8_t *a, const uint8_t *b)
{
    /* The properties segment [192..511] is read-only; [0..191] has modes. */
    for (unsigned i = 192; i < 512; i++)
        if (a[i] != b[i])
            return 0;
    return 1;
}

static int emmc_init(struct sdhc *h)
{
    uint32_t r = 0, e;
    cmd(h, 0, 0, SD_RSP_NONE, 0, DIR_NONE, 0, 0);
    IOSleep(2);
    for (int i = 0; i < 100; i++) {
        e = cmd(h, 1, 0x40FF8080u, SD_RSP_R3, &r, DIR_NONE, 0, 0);
        if (!e && (r & (1u << 31)))
            break;
        IOSleep(10);
    }
    if (!(r & (1u << 31))) {
        LOG(h, "eMMC did not leave busy (CMD1 OCR %08x)", r);
        return -1;
    }
    h->mmc = 1;
    h->byte_addr = !(r & (1u << 30));
    h->rca = 2;
    if ((e = cmd(h, 2, 0, SD_RSP_R2, h->cid, DIR_NONE, 0, 0)) ||
        (e = cmd(h, 3, h->rca << 16, SD_RSP_R1, &r, DIR_NONE, 0, 0)) ||
        (e = cmd(h, 9, h->rca << 16, SD_RSP_R2, h->csd, DIR_NONE, 0, 0)) ||
        (e = cmd(h, 7, h->rca << 16, SD_RSP_R1B, &r, DIR_NONE, 0, 0))) {
        LOG(h, "eMMC identification failed (%08x)", e);
        return -1;
    }
    if (set_clock(h, 25000000u))
        return -1;

    uint8_t *ext = IOMalloc(2 * BLOCK);
    if (!ext)
        return -1;
    int rc = -1;
    if ((e = cmd(h, 8, 0, SD_RSP_R1, &r, DIR_READ, 1, ext))) {
        LOG(h, "EXT_CSD read failed (%08x)", e);
        goto out;
    }
    if (ext[EXT_CSD_PARTITION_CONFIG] & 7u) {
        /* Switching back would mean writing PARTITION_CONFIG, whose other
         * bits choose the boot partition: not done here. */
        LOG(h, "eMMC is on hardware partition %u, not the user area; leaving it",
            ext[EXT_CSD_PARTITION_CONFIG] & 7u);
        goto out;
    }
    h->sectors = sd_ext_csd_sectors(ext);
    if (!h->sectors)
        h->sectors = sd_csd_sectors(h->csd, 1);

    /* 8-bit bus; checked by reading EXT_CSD again over it. */
    if (!cmd(h, 6, sd_mmc_switch_arg(EXT_CSD_BUS_WIDTH, 2), SD_RSP_R1B, &r, DIR_NONE, 0, 0) &&
        !status(h, &r) && !(r & R1_SWITCH_ERROR)) {
        set_bus_width(h, 8);
        if (cmd(h, 8, 0, SD_RSP_R1, &r, DIR_READ, 1, ext + BLOCK) || !same_ext_csd(ext, ext + BLOCK)) {
            LOG(h, "8-bit bus does not read back; staying 1-bit");
            cmd(h, 6, sd_mmc_switch_arg(EXT_CSD_BUS_WIDTH, 0), SD_RSP_R1B, &r, DIR_NONE, 0, 0);
            set_bus_width(h, 1);
        }
    } else {
        LOG(h, "bus width switch refused; staying 1-bit");
        set_bus_width(h, 1);
    }
    rc = 0;
out:
    IOFree(ext, 2 * BLOCK);
    return rc;
}

static int sd_init(struct sdhc *h)
{
    uint32_t r = 0, ocr = 0, e;
    cmd(h, 0, 0, SD_RSP_NONE, 0, DIR_NONE, 0, 0);
    IOSleep(2);
    int v2 = !cmd(h, 8, 0x1AAu, SD_RSP_R1, &r, DIR_NONE, 0, 0) && (r & 0xFFFu) == 0x1AAu;
    for (int i = 0; i < 100; i++) {
        if (!cmd(h, 55, 0, SD_RSP_R1, &r, DIR_NONE, 0, 0) &&
            !cmd(h, 41, (v2 ? (1u << 30) : 0) | 0x00FF8000u, SD_RSP_R3, &ocr, DIR_NONE, 0, 0) &&
            (ocr & (1u << 31)))
            break;
        IOSleep(10);
    }
    if (!(ocr & (1u << 31))) {
        LOG(h, "SD card did not leave busy (ACMD41 OCR %08x, CMD8 %s)", ocr, v2 ? "ok" : "no answer");
        return -1;
    }
    h->mmc = 0;
    h->byte_addr = !(ocr & (1u << 30));
    if ((e = cmd(h, 2, 0, SD_RSP_R2, h->cid, DIR_NONE, 0, 0)) ||
        (e = cmd(h, 3, 0, SD_RSP_R1, &r, DIR_NONE, 0, 0))) {
        LOG(h, "SD identification failed (%08x)", e);
        return -1;
    }
    h->rca = r >> 16;
    if ((e = cmd(h, 9, h->rca << 16, SD_RSP_R2, h->csd, DIR_NONE, 0, 0))) {
        LOG(h, "SD CSD read (CMD9, RCA %04x) failed (%08x)", h->rca, e);
        return -1;
    }
    if ((e = cmd(h, 7, h->rca << 16, SD_RSP_R1B, &r, DIR_NONE, 0, 0))) {
        LOG(h, "SD select (CMD7, RCA %04x) failed (%08x, present state %08x)", h->rca, e,
            hr32(h, SDHCI_PRESENT_STATE));
        return -1;
    }
    if (set_clock(h, 25000000u))
        return -1;
    if (h->byte_addr && (e = cmd(h, 16, BLOCK, SD_RSP_R1, &r, DIR_NONE, 0, 0))) {
        LOG(h, "SET_BLOCKLEN failed (%08x)", e);
        return -1;
    }
    if (!cmd(h, 55, h->rca << 16, SD_RSP_R1, &r, DIR_NONE, 0, 0) &&
        !cmd(h, 6, 2, SD_RSP_R1, &r, DIR_NONE, 0, 0))
        set_bus_width(h, 4);
    else {
        LOG(h, "4-bit bus refused; staying 1-bit");
        set_bus_width(h, 1);
    }
    h->sectors = sd_csd_sectors(h->csd, 0);
    return 0;
}

/* A warm reset leaves the card powered and half initialised (runs 55-56:
 * CMD7/CMD9 or ACMD41 stuck until it was reseated). L11 (card) and L12
 * (I/O) belong to the RPM, so the power cycle is an RPM request: both off
 * for 200 ms, then back on (the stock DT's loads, 400 and 50 mA). If the
 * RPM cannot be reached the card is used as it is (and retried). */
static void sd_power_cycle(void)
{
    static uint32_t cuts;
    uint8_t en11 = 0, en12 = 0;
    /* Nothing may feed the card through its pins meanwhile: its clock off,
     * CMD and DATA pulled down (controller_init sets them up again). A card
     * Android left in 1.8 V UHS mode leaves it only when fully off. */
    msm_writel(msm_readl(slots[1].apps_cbcr) & ~1u, slots[1].apps_cbcr);
    msm_writel((msm_readl(slots[1].pad) & ~0x1E00u) | 0x0A00u, slots[1].pad);
    if (rpm_ldo(11, 2950000u, 400u, 0) | rpm_ldo(12, 2950000u, 50u, 0))
        IOLog("msmsd2: no power cycle\n");
    else
        IOSleep(300u + 500u * (cuts < 4u ? cuts++ : 4u));
    spmi_read(PM8916_SID_1, PM8916_L11_BASE + SPMI_REG_ENABLE, &en11);
    spmi_read(PM8916_SID_1, PM8916_L12_BASE + SPMI_REG_ENABLE, &en12);
    IOLog("msmsd2: cut: L11 %02x L12 %02x\n", en11, en12);
    rpm_ldo(12, 2950000u, 50u, 1);
    rpm_ldo(11, 2950000u, 400u, 1);
    IOSleep(20);
}

int sdhc_init(struct sdhc *h, int slot)
{
    bzero(h, sizeof(*h));
    if (slot != SDHC_SLOT_EMMC && slot != SDHC_SLOT_SD)
        return -1;
    h->slot = slot;
    h->hc = slots[slot - 1].hc;
    h->core = slots[slot - 1].core;

    if (slot == SDHC_SLOT_SD) {
        if (!sd_card_present()) {
            LOG(h, "no card in the microSD slot");
            return -1;
        }
        sd_power_cycle();
        if (sd_ldo_on(h, PM8916_L11_BASE, "L11 (card)", 2950000u) ||
            sd_ldo_on(h, PM8916_L12_BASE, "L12 (I/O)", 2950000u))
            return -1;
    }
    if (controller_init(h))
        return -1;
    if (slot == SDHC_SLOT_EMMC ? emmc_init(h) : sd_init(h))
        return -1;
    if (!h->sectors) {
        LOG(h, "card reports no capacity");
        return -1;
    }
    sd_cid_decode(h->cid, h->mmc, &h->id);
    LOG(h, "%s %s rev %s, mid %02x, %u MiB, %u-bit, %u kHz%s", h->mmc ? "eMMC" : "SD", h->id.name,
        h->id.rev, h->id.mid, (uint32_t)(h->sectors >> 11), h->bus_width, h->clock / 1000u,
        h->byte_addr ? ", byte addressed" : "");
    return 0;
}

/* ---- block I/O ---- */

static int xfer(struct sdhc *h, uint64_t lba, uint32_t n, void *buf, int dir)
{
    uint32_t arg = h->byte_addr ? (uint32_t)(lba * BLOCK) : (uint32_t)lba;
    unsigned idx = dir == DIR_READ ? (n > 1 ? 18 : 17) : (n > 1 ? 25 : 24);
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t r = 0;
        uint32_t e = cmd(h, idx, arg, SD_RSP_R1, &r, dir, n, buf);
        if (!e && (r & R1_ERRORS))
            e = r;
        if (!e && dir == DIR_WRITE && wait_ready(h))
            e = E_NODATA;
        if (!e)
            return 0;
        LOG(h, "%s of %u at %u failed (%08x)%s", dir == DIR_READ ? "read" : "write", n, (uint32_t)lba, e,
            attempt ? "" : ", retrying");
        wait_ready(h);
    }
    return -1;
}

int sdhc_read(struct sdhc *h, uint64_t lba, uint32_t count, void *buf)
{
    uint8_t *p = buf;
    if (lba + count > h->sectors)
        return -1;
    while (count) {
        uint32_t n = count < CHUNK ? count : CHUNK;
        if (xfer(h, lba, n, p, DIR_READ))
            return -1;
        lba += n;
        count -= n;
        p += n * BLOCK;
    }
    return 0;
}

int sdhc_write(struct sdhc *h, uint64_t lba, uint32_t count, const void *buf)
{
    const uint8_t *p = buf;
    if (h->slot == SDHC_SLOT_EMMC)
        return -1;                                     /* never: see the top of this file */
    if (lba + count > h->sectors)
        return -1;
    while (count) {
        uint32_t n = count < CHUNK ? count : CHUNK;
        if (xfer(h, lba, n, (void *)p, DIR_WRITE))
            return -1;
        lba += n;
        count -= n;
        p += n * BLOCK;
    }
    return 0;
}
