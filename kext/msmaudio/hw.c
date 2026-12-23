/*
 * The speaker path on surnia, driven from the CPU without the DSP, as
 * mainline Linux does on MSM8916 (lpass-apq8016.c, lpass-cpu.c,
 * lpass-platform.c, msm8916-wcd-digital.c, msm8916-wcd-analog.c; the
 * speaker routing of postmarketOS's MSM8916 UCM):
 *
 *   ring (RAM) -> LPAIF read DMA 0 -> primary MI2S (16-bit stereo, 48 kHz)
 *   -> digital codec (LPASS, 0x771c000): RX3 = RX1 + RX2 -> PDM
 *   -> GPIO 63-68 -> PM8916 analog codec (SPMI USID 1, 0xf000/0xf100):
 *   speaker DAC -> class-D PA -> speaker.
 *
 * The stock DT (0231000.dtb) agrees: msm-codec-type "internal", no
 * external PA, codec MCLK 9.6 MHz, PDM lines GPIO 63-68 (function 1, 8 mA).
 * Its supplies (L5, S4) are the board's 1.8 V rails, already on.
 *
 * 48 kHz because its clocks come from the 19.2 MHz crystal alone (bit
 * clock 1.536 MHz = XO * 2/25); 44.1 kHz would need GPLL1.
 *
 * The analog codec is reached through the display kext's SPMI driver
 * (spmi_read/spmi_write, linked by address) so that both kexts share its
 * lock. Every step is logged; LPAIF is touched only once its clocks run.
 */
#include "kern.h"
#include "soc.h"
#include "msmaudio.h"

int spmi_read(uint8_t sid, uint16_t addr, uint8_t *val);    /* kext/msmfb (shim/src/spmi.c) */
int spmi_write(uint8_t sid, uint16_t addr, uint8_t val);

/* ---- windows ---- */
#define GCC_UA_PHYS   (GCC_BASE + 0x1c000u)   /* ultaudio and codec clocks */
#define LPAIF_PHYS    0x07708000u
#define LPAIF_SIZE    0x10000u
#define LPASS_MUX_PHYS 0x07702000u
#define CDC_DIG_PHYS  0x0771c000u
#define PDM_GPIO0     63u                     /* .. 68 */
#define PDM_NGPIO     6u

static volatile uint32_t *gcc, *lpaif, *cdc, *tlmm, *mux;
static int ready;
static uint32_t spmi_errors;

/* The bring-up's result, repeated by hw_report() in the status lines: the
 * kernel log wraps before it is saved (run H1 lost every early line). */
static struct {
    uint32_t stage;         /* the last step reached (enum below) */
    uint32_t bad_reg;       /* the GCC register that failed, if any */
    uint32_t bad_val;
    uint32_t rev;           /* PM8916 codec REVISION1 << 8 | PERPH_SUBTYPE */
    uint32_t spk;           /* SPKR DRV << 16 | PWRSTG << 8 | DAC */
    int32_t pos0, pos1;     /* the test tone's DMA positions */
} rep;
enum { ST_NONE, ST_STARTED, ST_MAPPED, ST_CLOCKS, ST_DIGITAL, ST_ANALOG, ST_READY, ST_TONE };

static int gain_db = 0, gain_mute = 0;   /* the output level set (hw_gain) */

static uint32_t mux_was[2];
void hw_report(uint32_t ring_phys, uint32_t ring_len)
{
    IOLog("MSMAudio hw: routing was %08x %08x, ring %08x+%x, stage %u, GCC %x=%08x, codec %04x, SPMI errors %u, spk %06x, tone DMA %d -> %d, "
          "gain %d dB%s\n", mux_was[0], mux_was[1], ring_phys, ring_len, rep.stage, rep.bad_reg, rep.bad_val, rep.rev, spmi_errors, rep.spk,
          rep.pos0, rep.pos1, gain_db, gain_mute ? " muted" : "");
}

#define R32(base, off) ((base)[(off) / 4])

/* ---- GCC (gcc-msm8916.c) ---- */
#define CMD_UPDATE   (1u << 0)
#define CBCR_OFF     (1u << 31)

static volatile uint32_t *ua(uint32_t off) { return &gcc[(off - 0x1c000u) / 4]; }

static int poll_clear(volatile uint32_t *r, uint32_t bits)
{
    for (int i = 0; i < 1000; i++) {
        if (!(*r & bits))
            return 0;
        IODelay(10);
    }
    return -1;
}

static int branch_on(uint32_t cbcr)
{
    volatile uint32_t *r = ua(cbcr);
    *r |= 1u;
    int rc = poll_clear(r, CBCR_OFF);
    if (rc) {
        IOLog("MSMAudio hw: GCC branch %x stays off (%08x)\n", cbcr, *r);
        if (!rep.bad_reg) {
            rep.bad_reg = cbcr;
            rep.bad_val = *r;
        }
    }
    return rc;
}

/* An RCG with an 8-bit M/N/D: source, pre-divider field (2h - 1), m/n. */
static int rcg_set(uint32_t cmd, uint32_t src, uint32_t hid, uint32_t m, uint32_t n)
{
    volatile uint32_t *r = ua(cmd);
    if (n) {
        uint32_t d = n < 2 * (n - m) ? n : 2 * (n - m);
        if (d < m)
            d = m;
        r[2] = m & 0xffu;
        r[3] = ~(n - m) & 0xffu;
        r[4] = ~d & 0xffu;
    }
    r[1] = (src << 8) | hid | (n ? (2u << 12) : 0);   /* dual-edge mode with M/N */
    r[0] |= CMD_UPDATE;
    int rc = poll_clear(r, CMD_UPDATE);
    if (rc) {
        IOLog("MSMAudio hw: RCG %x did not update (%08x %08x)\n", cmd, r[0], r[1]);
        if (!rep.bad_reg) {
            rep.bad_reg = cmd;
            rep.bad_val = r[0];
        }
    }
    return rc;
}

static int clocks_on(void)
{
    int bad = 0;
    bad |= rcg_set(0x1c010, 1, 15, 0, 0);       /* ultaudio AHB fabric: GPLL0 / 8 = 100 MHz */
    bad |= branch_on(0x1c028);                  /* gcc_ultaudio_ahbfabric_ixfabric_clk */
    bad |= branch_on(0x1c000);                  /* gcc_ultaudio_pcnoc_mport_clk */
    bad |= branch_on(0x1c004);                  /* gcc_ultaudio_pcnoc_sway_clk */
    bad |= rcg_set(0x1c054, 0, 1, 2, 25);       /* primary MI2S bit clock: XO * 2/25 = 1.536 MHz */
    bad |= branch_on(0x1c068);                  /* gcc_ultaudio_lpaif_pri_i2s_clk */
    bad |= rcg_set(0x1c09c, 0, 3, 0, 0);        /* codec MCLK: XO / 2 = 9.6 MHz */
    bad |= branch_on(0x1c0b0);                  /* gcc_codec_digcodec_clk */
    return bad;
}

/* ---- PDM pins: function 1, 8 mA, pull down, as Android has them ---- */
static void pins_on(void)
{
    for (uint32_t i = 0; i < PDM_NGPIO; i++)
        tlmm[i * 0x1000u / 4] = 1u | (1u << 2) | (3u << 6);
}

/* ---- digital codec (msm8916-wcd-digital.c) ---- */
static void cdc_bits(uint32_t off, uint32_t mask, uint32_t val)
{
    R32(cdc, off) = (R32(cdc, off) & ~mask) | val;
}

static void digital_on(void)
{
    cdc_bits(0x024, 1u, 1u);            /* CLK_MCLK_CTL: MCLK enable */
    cdc_bits(0x028, 2u, 2u);            /* CLK_PDM_CTL: PDM clock from feedback */
    cdc_bits(0x0a4, 1u, 1u);            /* TOP_CTL: MCLK is 9.6 MHz */
    cdc_bits(0x00c, 0x27u, 0x20u | 3u); /* CLK_RX_I2S_CTL: 16-bit, 48 kHz */
    cdc_bits(0x00c, 0x10u, 0x10u);      /*   and its clock */
    cdc_bits(0x01c, 4u, 4u);            /* CLK_OTHR_CTL: connection clock */
    cdc_bits(0x028, 1u, 1u);            /* CLK_PDM_CTL: PDM enable */
    R32(cdc, 0x198) = 3u;               /* CONN_RX3_B1: RX3 = RX1 (left); adding RX2 overflows on loud sound */
    cdc_bits(0x020, 4u, 4u);            /* CLK_RX_B1_CTL: RX3 interpolator */
    IOSleep(10);
    R32(cdc, 0x09c) = R32(cdc, 0x09c);  /* RX3 gain applied after the interpolator starts (0 dB) */
    cdc_bits(0x094, 1u, 0);             /* RX3_B6: unmute */
}

/* ---- analog codec on PM8916 (msm8916-wcd-analog.c), SPMI USID 1 ---- */
#define CDC_SID 1u

static void aw(uint16_t addr, uint8_t val)
{
    int rc = spmi_write(CDC_SID, addr, val);
    if (rc && spmi_errors++ < 4)
        IOLog("MSMAudio hw: SPMI write %x = %02x failed (%d)\n", addr, val, rc);
}

static uint8_t ar(uint16_t addr)
{
    uint8_t v = 0;
    int rc = spmi_read(CDC_SID, addr, &v);
    if (rc && spmi_errors++ < 4)
        IOLog("MSMAudio hw: SPMI read %x failed (%d)\n", addr, rc);
    return v;
}

static void abits(uint16_t addr, uint8_t mask, uint8_t val) { aw(addr, (ar(addr) & ~mask) | val); }

static const struct { uint16_t reg; uint8_t val; } analog_defaults[] = {   /* wcd_reg_defaults_2_0 */
    { 0xf191, 0xd1 }, { 0xf192, 0xff }, { 0xf0d0, 0xa5 }, { 0xf0da, 0x0f },
    { 0xf165, 0x4f }, { 0xf183, 0x28 }, { 0xf1b2, 0x69 }, { 0xf1b7, 0x01 },
    { 0xf1c3, 0xdf }, { 0xf1c4, 0x88 }, { 0xf1d0, 0xa5 }, { 0xf1da, 0x0f },
    { 0xf1c0, 0x82 }, { 0xf1b0, 0x03 }, { 0xf1b4, 0xe1 }, { 0xf146, 0x30 },
    /* stock Android's, over mainline's: bias, current limit, boost (0xf1c3 bit 7) */
    { 0xf1b1, 0x91 }, { 0xf1b3, 0x4d }, { 0xf1c1, 0x14 },
};

static int analog_on(void)
{
    uint8_t rev = ar(0xf000), sub = ar(0xf005);     /* CDC_D_REVISION1, PERPH_SUBTYPE */
    IOLog("MSMAudio hw: PM8916 codec rev %u subtype %u\n", rev, sub);
    rep.rev = (uint32_t)rev << 8 | sub;
    if (spmi_errors)
        return -1;
    aw(0xf0db, 0x01);                               /* CDC_D_PERPH_RESET_CTL4 */
    aw(0xf1db, 0x01);                               /* CDC_A_PERPH_RESET_CTL4 */
    for (unsigned i = 0; i < sizeof(analog_defaults) / sizeof(analog_defaults[0]); i++)
        aw(analog_defaults[i].reg, analog_defaults[i].val);
    abits(0xf046, 0x80, 0x80);                      /* CDC_RST_CTL: digital out of reset */

    /* the speaker path's supplies, as DAPM powers them */
    abits(0xf048, 0x04, 0x04);                      /* TOP_CLK_CTL: A_MCLK */
    abits(0xf048, 0x08, 0x08);                      /*   A_MCLK2 */
    abits(0xf04a, 0xa4, 0xa4);                      /* DIG_CLK_CTL: RXD PDM clock, boost clock, RXD3 */
    abits(0xf193, 0x01, 0x01);                      /* RX_COM_BIAS_DAC: DAC reference */
    abits(0xf193, 0x80, 0x80);                      /*   RX bias */
    abits(0xf049, 0x10, 0x10);                      /* ANA_CLK_CTL: speaker clock */
    abits(0xf1b0, 0x80, 0x80);                      /* SPKR_DAC_CTL: "SPK DAC Switch" */
    /* SPK PA: pre-power-up, power-up (CAL_EN, the widget's bit), post-power-up */
    abits(0xf1b5, 0xe1, 0xe1);                      /* SPKR_PWRSTG_CTL: DAC, BBM, H-bridge, clamp */
    abits(0xf19e, 0x13, 0x13);                      /* RX_EAR_CTL: speaker VBAT LDO */
    abits(0xf1b2, 0x40, 0x40);
    abits(0xf1b2, 0xef, 0xef);                      /* SPKR_DRV_CTL: the driver's defaults */
    abits(0xf1b2, 0x80, 0x80);                      /*   class-D PA on */
    rep.spk = (uint32_t)ar(0xf1b2) << 16 | (uint32_t)ar(0xf1b5) << 8 | ar(0xf1b0);
    IOLog("MSMAudio hw: speaker %06x, %u SPMI errors\n", rep.spk, spmi_errors);
    return spmi_errors ? -1 : 0;
}

/*
 * LPASS's own pin and clock routing ("mic-iomux", "spkr-iomux" in apq8016_sbc.c): bits
 * 17:16 of the second pick where the codec's frame sync (left/right clock) for primary
 * MI2S comes from. Both are stock Android's values while it plays (2026-12-23). Never
 * set before that day: the codec then may cut the bit stream into samples wrongly.
 */
void hw_routing(int android)            /* 0: as we found it (the LAT=4 tune compares) */
{
    R32(mux, 0) = android ? 0x00220002u : mux_was[0];
    R32(mux, 4) = android ? 0x00010002u : mux_was[1];
}

#ifdef LAT
/* What is set now, for a comparison with Android's (non-zero registers only). */
void hw_dump(const char *what)
{
    char b[160];
    snprintf(b, sizeof b, "REG %s i2s %08x rdma %08x pin %08x mux %08x %08x (was %08x %08x)\n", what, R32(lpaif, 0x1000),
             R32(lpaif, 0x8400), tlmm[0], R32(mux, 0), R32(mux, 4), mux_was[0], mux_was[1]);
    gpu_ramlog(b);
    for (uint32_t a = 0; a < 0x200; a += 4)
        if (R32(cdc, a)) {
            snprintf(b, sizeof b, "REG %s c%03x %02x\n", what, a, R32(cdc, a));
            gpu_ramlog(b);
        }
    for (uint32_t a = 0xf000; a < 0xf200; a++) {
        uint8_t v = ar((uint16_t)a);
        if (v) {
            snprintf(b, sizeof b, "REG %s %04x %02x\n", what, a, v);
            gpu_ramlog(b);
        }
    }
}
#endif

/* ---- LPAIF (lpass-cpu.c, lpass-platform.c; apq8016 variant) ---- */
#define I2SCTL_PRI   0x1000u
#define I2S_SPKEN    (1u << 14)
#define I2S_SD0      (1u << 10)          /* SPKMODE SD0; stereo, 16-bit, internal WS: 0 */
#define I2S_ALL      (I2S_SD0 | 0xf0000u) /* bits 19:16 as Android sets them */
#define IRQ_EN       0x6000u             /* STAT +4, CLEAR +0xc; channel 0: period 1, underrun 2, error 4 */
#define RDMA0        0x8400u             /* CTL, BASE +4, BUFF +8, CURR +0xc, PER +0x10 */
#define RDMA_CFG     ((1u << 12) | (1u << 11) | (1u << 4) | (7u << 1))   /* dynamic clock, INCR4 bursts, interface 1 (pri MI2S), FIFO wm 8 */
#define RDMA_ON      1u

void hw_play(uint32_t phys, uint32_t bytes, uint32_t period_bytes)
{
    if (!ready)
        return;
    R32(lpaif, RDMA0) = 0;
    R32(lpaif, RDMA0 + 0x4) = phys;
    R32(lpaif, RDMA0 + 0x8) = bytes / 4 - 1;
    R32(lpaif, RDMA0 + 0x10) = period_bytes / 4 - 1;
    R32(lpaif, RDMA0) = RDMA_CFG;
    R32(lpaif, IRQ_EN + 0xc) = 7u;
    R32(lpaif, IRQ_EN) = 6u;            /* only read by hw_dry(): the GIC has this line off */
    R32(lpaif, RDMA0) = RDMA_CFG | RDMA_ON;
    R32(lpaif, I2SCTL_PRI) = I2S_ALL | I2S_SPKEN;
}

void hw_stop(void)
{
    if (!ready)
        return;
    R32(lpaif, I2SCTL_PRI) = I2S_ALL;
    R32(lpaif, RDMA0) = RDMA_CFG;
}

/* Bytes into the ring the DMA has read, or -1 without hardware. */
int32_t hw_position(void)
{
    if (!ready)
        return -1;
    return (int32_t)(R32(lpaif, RDMA0 + 0xc) - R32(lpaif, RDMA0 + 0x4));
}

/* Did the DMA run dry (or fail to read) since the last call? */
int hw_dry(void)
{
    uint32_t v = ready ? R32(lpaif, IRQ_EN + 4) & 6u : 0;
    if (v)
        R32(lpaif, IRQ_EN + 0xc) = v;
    return (int)v;
}

int hw_ready(void) { return ready; }

/* Output level: RX3 digital volume (signed, 1 dB a step, 0 = 0 dB, as
 * msm8916-wcd-digital.c's "RX3 Digital Volume") and RX3 mute. */
void hw_gain(int db, int mute)
{
    if (db > 0)
        db = 0;
    if (db < -84)
        db = -84;
    gain_db = db;
    gain_mute = mute;
    if (!ready)
        return;
    R32(cdc, 0x09c) = (uint32_t)(uint8_t)(int8_t)db;
    cdc_bits(0x094, 1u, mute ? 1u : 0);
}

#ifdef MSMAUDIO_TEST_TONE
/* 750 Hz (64 samples a cycle, so a ring of 8192 frames loops seamlessly), -12 dBFS. */
static const int16_t sine64[64] = {
    0, 803, 1598, 2378, 3135, 3862, 4551, 5197, 5793, 6333, 6811, 7225, 7568, 7839, 8035, 8153,
    8192, 8153, 8035, 7839, 7568, 7225, 6811, 6333, 5793, 5197, 4551, 3862, 3135, 2378, 1598, 803,
    0, -803, -1598, -2378, -3135, -3862, -4551, -5197, -5793, -6333, -6811, -7225, -7568, -7839, -8035, -8153,
    -8192, -8153, -8035, -7839, -7568, -7225, -6811, -6333, -5793, -5197, -4551, -3862, -3135, -2378, -1598, -803,
};
#endif

/* Bring the path up; then, if ring is given, a half-second tone through it. */
int hw_init(int16_t *ring, uint32_t phys, uint32_t frames)
{
    rep.stage = ST_STARTED;
    gcc = (volatile uint32_t *)ml_io_map(GCC_UA_PHYS, 0x1000);
    lpaif = (volatile uint32_t *)ml_io_map(LPAIF_PHYS, LPAIF_SIZE);
    cdc = (volatile uint32_t *)ml_io_map(CDC_DIG_PHYS, 0x1000);
    mux = (volatile uint32_t *)ml_io_map(LPASS_MUX_PHYS, 0x1000);
    tlmm = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(PDM_GPIO0), PDM_NGPIO * 0x1000u);
    if (!gcc || !lpaif || !cdc || !tlmm || !mux) {
        IOLog("MSMAudio hw: no mappings\n");
        return -1;
    }
    rep.stage = ST_MAPPED;
    if (clocks_on()) {
        IOLog("MSMAudio hw: clocks failed, LPASS left alone\n");
        return -1;
    }
    rep.stage = ST_CLOCKS;
    mux_was[0] = R32(mux, 0);
    mux_was[1] = R32(mux, 4);
    hw_routing(1);
    pins_on();
    digital_on();
    rep.stage = ST_DIGITAL;
    IOLog("MSMAudio hw: clocks on; digital codec RX_I2S %02x PDM %02x RX3 conn %02x\n", R32(cdc, 0x00c),
          R32(cdc, 0x028), R32(cdc, 0x198));
    R32(lpaif, RDMA0) = 0;
    R32(lpaif, I2SCTL_PRI) = I2S_SD0;
    if (analog_on()) {
        IOLog("MSMAudio hw: analog codec failed\n");
        return -1;
    }
    rep.stage = ST_READY;
    ready = 1;
    /* The 0.5 s test tone (runs H1d-H1p) is off: iOS's own sounds reach the
     * speaker now. Build with -DMSMAUDIO_TEST_TONE to bring it back. */
#ifndef MSMAUDIO_TEST_TONE
    (void)ring;
    (void)phys;
    (void)frames;
    return 0;
#else
    if (!ring || !phys)
        return 0;

    for (uint32_t i = 0; i < frames; i++)
        ring[2 * i] = ring[2 * i + 1] = sine64[i & 63];
    flush_dcache((uint32_t)ring, frames * 4, 0);
    hw_play(phys, frames * 4, frames);
    IOSleep(10);
    int32_t p0 = hw_position();
    IOSleep(500);
    int32_t p1 = hw_position();
    hw_stop();
    rep.pos0 = p0;
    rep.pos1 = p1;
    rep.stage = ST_TONE;
    for (uint32_t i = 0; i < frames * 2; i++)
        ring[i] = 0;
    flush_dcache((uint32_t)ring, frames * 4, 0);
    IOLog("MSMAudio hw: test tone played; DMA position %d then %d (ring %u bytes at %08x), I2S %08x\n", p0, p1,
          frames * 4, phys, R32(lpaif, I2SCTL_PRI));
    return 0;
#endif
}
