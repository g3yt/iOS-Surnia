/*
 * MSMTouch: surnia's touchscreen, a Synaptics RMI4 ("DSX") controller at
 * I2C address 0x20 on BLSP1 QUP2 (stock DT synaptics_dsx_i2c@20 on
 * i2c@78b6000), powered from PM8916 L16, reset on GPIO 20, attention
 * (interrupt) on GPIO 21, both active low.
 *
 * Bring-up: L16 on (3.1 V), the BLSP1 AHB vote and QUP2's I2C core clock
 * (19.2 MHz XO), the bus pins to function 3, a reset pulse, then the RMI4
 * function table: F01 (device control) and the 2D sensor, F12 (register
 * descriptors) or the older F11. A kernel thread watches the attention
 * line and, when the controller pulls it low, reads F01's interrupt status
 * (which releases the line) and the finger data, and keeps the latest
 * contacts in the service (struct ts_state).
 *
 * The I2C controller runs polled, in FIFO mode (block mode for reads that
 * do not fit the FIFO) with "v1" tags: START+address, DATA, STOP, REC+len,
 * two 16-bit tags a FIFO word, as mainline drivers/i2c/busses/i2c-qup.c
 * (v1 transfers). Each message ends with a STOP: RMI4 over I2C reads a
 * register with a one-byte address write, then a read.
 *
 * TODO, each with its next step:
 *  - A blocking read in the user client (tsuc.c) instead of the daemon
 *    polling it: IOLockSleepDeadline on the report sequence.
 *  - The attention line as an interrupt instead of polling it: TLMM
 *    GPIO 21 INTR_CFG (falling edge, route to the apps summary IRQ, GIC
 *    SPI 208) and an IOInterruptEventSource once the GIC interrupt
 *    controller hands out SPIs.
 *  - Suspend: F01 control 0 sleep mode when the display powers off.
 */
#include "hw.h"
#include "iomap.h"
#include "kern.h"
#include "msmfb.h"
#include "sdcore.h"
#include "soc.h"
#include "tscore.h"
#include "tsuser.h"

#define LOG(fmt, ...) IOLog("msmts: " fmt "\n", ##__VA_ARGS__)

/* ---- QUP (i2c-qup.c) ---- */
#define QUP_CONFIG       0x000u
#define QUP_STATE        0x004u
#define QUP_IO_MODE      0x008u
#define QUP_SW_RESET     0x00Cu
#define QUP_OPERATIONAL  0x018u
#define QUP_ERROR_FLAGS  0x01Cu
#define QUP_HW_VERSION   0x030u
#define QUP_OUT_FIFO     0x110u
#define QUP_MX_INPUT_CNT 0x200u
#define QUP_MX_READ_CNT  0x208u
#define QUP_IN_FIFO      0x218u
#define QUP_I2C_CLK_CTL  0x400u
#define QUP_I2C_STATUS   0x404u

#define ST_RESET 0u
#define ST_RUN   1u
#define ST_PAUSE 3u
#define ST_VALID (1u << 2)
#define ST_MASK  3u

#define OP_OUT_NOT_EMPTY (1u << 4)
#define OP_IN_NOT_EMPTY  (1u << 5)
#define OP_OUT_FULL      (1u << 6)
#define I2C_BUS_ACTIVE   (1u << 8)
#define I2C_ERRORS       0x038000FCu   /* NACK, arbitration lost, bus error, ... */
#define QUP_ERRORS       0x7Cu

#define CFG_I2C_MASTER   ((2u << 8) | 15u)   /* mini-core I2C, N = 16-bit tags */
#define IO_REPACK        (3u << 14)          /* pack and unpack: two tags a word */
#define IO_IN_BLOCK      (1u << 12)

#define TAG_START 0x100u
#define TAG_DATA  0x200u
#define TAG_STOP  0x300u
#define TAG_REC   0x400u

#define QUP_SRC_HZ 19200000u
#define I2C_HZ     400000u   /* stock DT qcom,clk-freq-out */
#define CLK_CTL    ((3u << 8) | ((QUP_SRC_HZ / I2C_HZ) / 2u - 3u))

#define F01_CONFIGURED   0x80u   /* control 0: cleared by the controller on a reset */

struct ts_state {
    void *lock;
    unsigned in_fifo;          /* input FIFO bytes (IO_MODE) */
    int page;                  /* RMI page selected, -1: unknown */
    struct rmi_fn f01, f2d;    /* F01 and the 2D sensor (F11 or F12) */
    unsigned irq_bytes;        /* F01 interrupt status/enable registers */
    uint32_t irq_2d;           /* the 2D function's status bits */
    unsigned slots;            /* finger slots */
    unsigned data_len;         /* bytes read from the 2D data base per report */
    unsigned data1_off;        /* F12: data 1 (fingers) at this offset */
    uint16_t max_x, max_y;
    uint8_t data[160];
    /* latest report and buttons (under lock) */
    uint32_t seq;
    unsigned n;
    struct ts_contact c[TS_MAX_CONTACTS];
    uint8_t buttons;           /* MTS_BTN_* */
    uint8_t ready;             /* bring-up done: max_x/max_y valid */
    /* log pacing */
    uint32_t logged, i2c_errors;
};

struct mts {
    vfn *vptr;
    uint8_t base[SIZEOF_IOSERVICE - sizeof(vfn *)];
    struct ts_state s;
};

static uint32_t qr(uint32_t off) { return msm_readl(BLSP1_QUP2_BASE + off); }
static void qw(uint32_t off, uint32_t v) { msm_writel(v, BLSP1_QUP2_BASE + off); }

static int poll_reg(uint32_t phys, uint32_t mask, uint32_t want, uint32_t us)
{
    for (uint32_t t = 0; t <= us; t += 2) {
        if ((msm_readl(phys) & mask) == want)
            return 0;
        IODelay(2);
    }
    return -1;
}

static int qup_state(uint32_t st)
{
    if (poll_reg(BLSP1_QUP2_BASE + QUP_STATE, ST_VALID, ST_VALID, 2000))
        return -1;
    qw(QUP_STATE, st);
    return poll_reg(BLSP1_QUP2_BASE + QUP_STATE, ST_VALID | ST_MASK, ST_VALID | st, 2000);
}

static int qup_errors(struct ts_state *s, const char *what)
{
    uint32_t i2c = qr(QUP_I2C_STATUS) & I2C_ERRORS, qup = qr(QUP_ERROR_FLAGS) & QUP_ERRORS;
    if (!i2c && !qup)
        return 0;
    if (qup)
        qw(QUP_ERROR_FLAGS, qup);
    if (s->i2c_errors++ < 16)
        LOG("I2C %s failed: status %08x, QUP errors %02x", what, i2c, qup);
    return -1;
}

/* One I2C message: a write of wlen bytes, or a read of rlen. */
static int qup_msg(struct ts_state *s, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen)
{
    int rc = -1;
    if (qup_state(ST_RESET))
        return -1;
    qw(QUP_CONFIG, CFG_I2C_MASTER);
    if (r) {
        if (rlen * 2u < s->in_fifo) {
            qw(QUP_IO_MODE, IO_REPACK);
            qw(QUP_MX_READ_CNT, rlen);
        } else {
            qw(QUP_IO_MODE, IO_REPACK | IO_IN_BLOCK);
            qw(QUP_MX_INPUT_CNT, rlen);
        }
    } else {
        qw(QUP_IO_MODE, IO_REPACK);
    }
    if (qup_state(ST_RUN))
        goto out;
    qw(QUP_I2C_CLK_CTL, CLK_CTL);
    if (qup_state(ST_PAUSE))
        goto out;
    uint32_t addr = SURNIA_TS_I2C_ADDR << 1;
    if (r) {
        qw(QUP_OUT_FIFO, (TAG_REC | (rlen & 0xFFu)) << 16 | TAG_START | addr | 1u);
    } else {
        /* tag stream: START+addr, DATA..., STOP+last byte */
        uint32_t word = TAG_START | addr;
        for (unsigned i = 0; i < wlen; i++) {
            uint32_t tag = (i == wlen - 1 ? TAG_STOP : TAG_DATA) | w[i];
            if ((i & 1u) == 0) {
                word |= tag << 16;
                if (poll_reg(BLSP1_QUP2_BASE + QUP_OPERATIONAL, OP_OUT_FULL, 0, 2000))
                    goto out;
                qw(QUP_OUT_FIFO, word);
                word = 0;
            } else {
                word = tag;
                if (i == wlen - 1)
                    qw(QUP_OUT_FIFO, word);
            }
        }
    }
    if (qup_state(ST_RUN))
        goto out;
    if (r) {
        unsigned pos = 0;
        uint32_t word = 0;
        for (uint32_t t = 0; pos < rlen; ) {
            if (qup_errors(s, "read"))
                goto out;
            if (!(pos & 1u)) {
                if (!(qr(QUP_OPERATIONAL) & OP_IN_NOT_EMPTY)) {
                    if (t++ > 20000u) {
                        LOG("I2C read: %u of %u bytes", pos, rlen);
                        goto out;
                    }
                    IODelay(1);
                    continue;
                }
                word = qr(QUP_IN_FIFO);
                r[pos++] = (uint8_t)word;
            } else {
                r[pos++] = (uint8_t)(word >> 16);
            }
        }
    }
    /* the output FIFO drains and the bus goes idle */
    for (uint32_t t = 0;; t++) {
        if (qup_errors(s, r ? "read" : "write"))
            goto out;
        if (!(qr(QUP_OPERATIONAL) & OP_OUT_NOT_EMPTY) && !(qr(QUP_I2C_STATUS) & I2C_BUS_ACTIVE))
            break;
        if (t > 20000u) {
            LOG("I2C %s: bus stays busy (status %08x)", r ? "read" : "write", qr(QUP_I2C_STATUS));
            goto out;
        }
        IODelay(1);
    }
    rc = 0;
out:
    qup_state(ST_RESET);
    return rc;
}

/* ---- RMI4 registers ---- */

static int rmi_page(struct ts_state *s, uint16_t addr)
{
    uint8_t page = (uint8_t)(addr >> 8);
    if (s->page == page)
        return 0;
    const uint8_t w[2] = { RMI_PAGE_SELECT, page };
    if (qup_msg(s, w, 2, 0, 0)) {
        s->page = -1;
        return -1;
    }
    s->page = page;
    return 0;
}

static int rmi_read(struct ts_state *s, uint16_t addr, uint8_t *buf, unsigned len)
{
    uint8_t a = (uint8_t)addr;
    if (rmi_page(s, addr) || qup_msg(s, &a, 1, 0, 0))
        return -1;
    return qup_msg(s, 0, 0, buf, len);
}

static int rmi_write(struct ts_state *s, uint16_t addr, uint8_t v)
{
    const uint8_t w[2] = { (uint8_t)addr, v };
    if (rmi_page(s, addr))
        return -1;
    return qup_msg(s, w, 2, 0, 0);
}

/* ---- power, clocks, pins ---- */

static int ts_ldo_on(void)
{
    const uint16_t base = PM8916_L16_BASE;
    const uint32_t want = 3100000u;
    uint8_t type = 0, sub = 0, en = 0, vset = 0;
    int rc = spmi_read(PM8916_SID_1, base + SPMI_REG_TYPE, &type);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_SUBTYPE, &sub);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_ENABLE, &en);
    if (!rc)
        rc = spmi_read(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, &vset);
    if (rc) {
        LOG("L16: PMIC read failed (%s)", spmi_strerror(rc));
        return -1;
    }
    if (!sd_pldo_type_ok(type, sub)) {
        LOG("L16: unexpected regulator type %02x/%02x; not touching it", type, sub);
        return -1;
    }
    LOG("L16 (touch VDD): %s, %u uV", (en & 0x80u) ? "on" : "off", sd_pldo_uv(vset));
    if ((en & 0x80u) && sd_pldo_uv(vset) >= 2700000u && sd_pldo_uv(vset) <= 3300000u)
        return 0;
    int target = sd_pldo_vset(want);
    if (target < 0)
        return -1;
    if (vset != (uint8_t)target)
        rc = spmi_write(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, (uint8_t)target);
    if (!rc && !(en & 0x80u))
        rc = spmi_write(PM8916_SID_1, base + SPMI_REG_ENABLE, (uint8_t)(en | 0x80u));
    if (rc == SPMI_ENOTOWNER) {
        /* Run 66: the RPM owns L16's SPMI channel. Ask it, as the stock
         * kernel does (rpm-regulator-ldoa16: resource ldoa, id 16); a load
         * of 10 mA is above its hpm-min-load (5 mA): high-power mode. */
        LOG("L16: owned by the RPM; asking it");
        if (rpm_ldo_on(16, want, 10))
            return -1;
        rc = 0;
    }
    if (rc) {
        LOG("L16: cannot set %u uV / enable (%s)", want, spmi_strerror(rc));
        return -1;
    }
    IOSleep(5);
    spmi_read(PM8916_SID_1, base + SPMI_REG_ENABLE, &en);
    spmi_read(PM8916_SID_1, base + SPMI_REG_VOLTAGE_SET, &vset);
    LOG("L16: now %s, %u uV", (en & 0x80u) ? "on" : "off", sd_pldo_uv(vset));
    return (en & 0x80u) ? 0 : -1;
}

static int ts_clocks(void)
{
    msm_writel(msm_readl(GCC_APCS_CLOCK_BRANCH_ENA_VOTE) | GCC_VOTE_BLSP1_AHB, GCC_APCS_CLOCK_BRANCH_ENA_VOTE);
    if (poll_reg(GCC_BLSP1_AHB_CBCR, GCC_CBCR_CLK_OFF, 0, 10000)) {
        LOG("BLSP1 AHB clock stays off (%08x)", msm_readl(GCC_BLSP1_AHB_CBCR));
        return -1;
    }
    /* QUP2 I2C core: XO, no divider (gcc-msm8916.c ftbl 19.2 MHz) */
    msm_writel(0, GCC_BLSP1_QUP2_I2C_CFG_RCGR);
    msm_writel(msm_readl(GCC_BLSP1_QUP2_I2C_CMD_RCGR) | GCC_RCG_UPDATE, GCC_BLSP1_QUP2_I2C_CMD_RCGR);
    if (poll_reg(GCC_BLSP1_QUP2_I2C_CMD_RCGR, GCC_RCG_UPDATE, 0, 10000))
        LOG("QUP2 I2C clock source update pending (%08x)", msm_readl(GCC_BLSP1_QUP2_I2C_CMD_RCGR));
    msm_writel(msm_readl(GCC_BLSP1_QUP2_I2C_CBCR) | 1u, GCC_BLSP1_QUP2_I2C_CBCR);
    if (poll_reg(GCC_BLSP1_QUP2_I2C_CBCR, GCC_CBCR_CLK_OFF, 0, 10000)) {
        LOG("QUP2 I2C clock stays off (%08x)", msm_readl(GCC_BLSP1_QUP2_I2C_CBCR));
        return -1;
    }
    return 0;
}

#define GPIO_PULL_UP  3u
#define GPIO_OE       (1u << 9)

static void ts_pins(void)
{
    /* SDA/SCL: function 3, 2 mA, no pull (stock pmx_i2c_0 active) */
    msm_writel(SURNIA_TS_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_TS_SDA_GPIO));
    msm_writel(SURNIA_TS_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_TS_SCL_GPIO));
    /* attention: input, pull-up; reset: output, held low */
    msm_writel(GPIO_PULL_UP, TLMM_GPIO_CFG(SURNIA_TS_ATTN_GPIO));
    msm_writel(0, TLMM_GPIO_IN_OUT(SURNIA_TS_RESET_GPIO));
    msm_writel(GPIO_OE | GPIO_PULL_UP, TLMM_GPIO_CFG(SURNIA_TS_RESET_GPIO));
}

static int attn_low(void)
{
    return !(msm_readl(TLMM_GPIO_IN_OUT(SURNIA_TS_ATTN_GPIO)) & 1u);
}

/* ---- RMI4 discovery ---- */

static int ts_scan(struct ts_state *s)
{
    unsigned irq = 0;
    int have01 = 0, have2d = 0;
    for (unsigned page = 0; page < 8; page++) {
        unsigned found = 0;
        for (unsigned a = RMI_PDT_TOP; a >= RMI_PDT_BOTTOM + RMI_PDT_ENTRY_SIZE; a -= RMI_PDT_ENTRY_SIZE) {
            uint8_t e[RMI_PDT_ENTRY_SIZE];
            struct rmi_fn f;
            if (rmi_read(s, (uint16_t)(page << 8 | a), e, sizeof(e)))
                return -1;
            if (!rmi_pdt_entry(e, (uint8_t)page, &f))
                break;
            found++;
            f.irq_first = (uint8_t)irq;
            irq += f.irqs;
            LOG("F%02x v%u: query %03x control %03x data %03x, %u interrupts", f.fn, f.version,
                f.query, f.control, f.data, f.irqs);
            if (f.fn == 0x01 && !have01) {
                s->f01 = f;
                have01 = 1;
            } else if ((f.fn == 0x12 || f.fn == 0x11) && !have2d) {
                s->f2d = f;
                have2d = 1;
            }
        }
        if (!found)
            break;
    }
    s->irq_bytes = (irq + 7) / 8;
    if (!have01 || !have2d || !s->irq_bytes || s->irq_bytes > 4) {
        LOG("no F01 and 2D sensor (F11/F12) in the function table");
        return -1;
    }
    s->irq_2d = ((1u << s->f2d.irqs) - 1u) << s->f2d.irq_first;
    return 0;
}

/* Reads an F12 register descriptor whose size byte is at `addr`. */
static int f12_desc(struct ts_state *s, uint16_t addr, struct rmi_desc *d)
{
    uint8_t len, buf[36];
    if (rmi_read(s, addr, &len, 1) || len < 2 || len > sizeof(buf) ||
        rmi_read(s, (uint16_t)(addr + 1), buf, len) || rmi_desc_presence(buf, len, d))
        return -1;
    uint8_t st[64];
    if (d->struct_size > sizeof(st) || rmi_read(s, (uint16_t)(addr + 2), st, d->struct_size) ||
        rmi_desc_structure(st, d->struct_size, d))
        return -1;
    return 0;
}

static int ts_sensor(struct ts_state *s)
{
    const struct rmi_fn *f = &s->f2d;
    if (f->fn == 0x12) {
        struct rmi_desc ctrl, data;
        if (f12_desc(s, (uint16_t)(f->query + 4), &ctrl) || f12_desc(s, (uint16_t)(f->query + 7), &data)) {
            LOG("F12: cannot read the register descriptors");
            return -1;
        }
        int i8 = rmi_desc_index(&ctrl, 8), off1 = rmi_desc_offset(&data, 1);
        uint32_t size1 = rmi_desc_size(&data, 1);
        uint8_t c8[4];
        if (i8 < 0 || rmi_desc_size(&ctrl, 8) < 4 || rmi_read(s, (uint16_t)(f->control + i8), c8, 4) ||
            off1 < 0 || size1 < 8 || off1 + size1 > sizeof(s->data)) {
            LOG("F12: no sensor tuning (control 8) or finger data (data 1)");
            return -1;
        }
        s->max_x = (uint16_t)(c8[0] | c8[1] << 8);
        s->max_y = (uint16_t)(c8[2] | c8[3] << 8);
        s->data1_off = (unsigned)off1;
        s->slots = size1 / 8;
        s->data_len = (unsigned)off1 + size1;
    } else {
        uint8_t q1, c[4];
        if (rmi_read(s, (uint16_t)(f->query + 1), &q1, 1) ||
            rmi_read(s, (uint16_t)(f->control + 6), c, 4))
            return -1;
        s->slots = rmi_f11_fingers(q1);
        s->max_x = (uint16_t)(c[0] | (c[1] & 0xFu) << 8);
        s->max_y = (uint16_t)(c[2] | (c[3] & 0xFu) << 8);
        s->data1_off = 0;
        s->data_len = rmi_f11_size(s->slots);
        if (!s->slots || s->data_len > sizeof(s->data))
            return -1;
    }
    LOG("F%02x: %u finger slots, %u x %u", f->fn, s->slots, s->max_x + 1u, s->max_y + 1u);
    return 0;
}

/* F01: product id, mark configured, enable the 2D sensor's interrupts. */
static int ts_device(struct ts_state *s)
{
    uint8_t id[11] = { 0 }, st = 0, c0 = 0, en[4] = { 0 };
    rmi_read(s, (uint16_t)(s->f01.query + 11), id, 10);
    for (int i = 0; i < 10; i++)
        if (id[i] < 0x20u || id[i] > 0x7Eu)
            id[i] = 0;
    if (rmi_read(s, s->f01.data, &st, 1) || rmi_read(s, s->f01.control, &c0, 1))
        return -1;
    LOG("F01: product \"%s\", status %02x, control %02x", (char *)id, st, c0);
    if (rmi_write(s, s->f01.control, (uint8_t)(c0 | F01_CONFIGURED)))
        return -1;
    uint16_t ie = (uint16_t)(s->f01.control + 1);
    if (rmi_read(s, ie, en, s->irq_bytes))
        return -1;
    for (unsigned i = 0; i < s->irq_bytes; i++) {
        uint8_t want = (uint8_t)(en[i] | (s->irq_2d >> (8 * i)));
        if (want != en[i] && rmi_write(s, (uint16_t)(ie + i), want))
            return -1;
    }
    return 0;
}

static int ts_bringup(struct mts *t)
{
    struct ts_state *s = &t->s;
    ts_pins();
    if (ts_ldo_on() || ts_clocks())
        return -1;
    IOSleep(10);
    msm_writel(2u, TLMM_GPIO_IN_OUT(SURNIA_TS_RESET_GPIO));   /* out of reset */
    IOSleep(200);
    qw(QUP_SW_RESET, 1);
    if (poll_reg(BLSP1_QUP2_BASE + QUP_STATE, ST_VALID | ST_MASK, ST_VALID | ST_RESET, 10000)) {
        LOG("QUP2 does not come out of reset (state %08x)", qr(QUP_STATE));
        return -1;
    }
    uint32_t io = qr(QUP_IO_MODE), blk = (io >> 5) & 3u;
    s->in_fifo = (blk ? blk * 16u : 16u) * (2u << ((io >> 7) & 7u));
    LOG("QUP2 v%08x, input FIFO %u bytes, attention %s", qr(QUP_HW_VERSION), s->in_fifo,
        attn_low() ? "low" : "high");
    s->page = -1;
    if (ts_scan(s) || ts_sensor(s) || ts_device(s))
        return -1;
    IORegistryEntry_setPropertyNum(t, "touch-function", s->f2d.fn, 32);
    IORegistryEntry_setPropertyNum(t, "touch-max-x", s->max_x, 32);
    IORegistryEntry_setPropertyNum(t, "touch-max-y", s->max_y, 32);
    IORegistryEntry_setPropertyNum(t, "touch-slots", s->slots, 32);
    return 0;
}

/* ---- reports ---- */

static void ts_log(struct ts_state *s, unsigned before)
{
    /* Contact count changes: the first 64, then every 256th, for the post-mortem log. */
    if (s->n == before || (s->logged >= 64 && (s->logged & 255u)))
        goto count;
    if (s->n)
        LOG("report %u: %u contact%s, first slot %u at %u,%u z %u", s->seq, s->n, s->n == 1 ? "" : "s",
            s->c[0].slot, s->c[0].x, s->c[0].y, s->c[0].z);
    else
        LOG("report %u: released", s->seq);
count:
    if (s->n != before)
        s->logged++;
}

static void ts_report(struct ts_state *s)
{
    uint8_t st[4];
    if (rmi_read(s, (uint16_t)(s->f01.data + 1), st, s->irq_bytes))
        return;
    uint32_t bits = 0;
    for (unsigned i = 0; i < s->irq_bytes; i++)
        bits |= (uint32_t)st[i] << (8 * i);
    if (bits & (1u << s->f01.irq_first)) {   /* F01 status: the controller reset or lost its configuration */
        uint8_t ds = 0;
        rmi_read(s, s->f01.data, &ds, 1);
        LOG("F01 status %02x (interrupts %x): configuring again", ds, bits);
        ts_device(s);
    }
    if (!(bits & s->irq_2d) || rmi_read(s, s->f2d.data, s->data, s->data_len))
        return;
    struct ts_contact c[TS_MAX_CONTACTS];
    unsigned n = s->f2d.fn == 0x12
        ? rmi_f12_contacts(s->data + s->data1_off, s->slots * 8u, c, TS_MAX_CONTACTS)
        : rmi_f11_contacts(s->data, s->slots, c, TS_MAX_CONTACTS);
    lck_mtx_lock(s->lock);
    unsigned before = s->n;
    for (unsigned i = 0; i < n; i++)
        s->c[i] = c[i];
    s->n = n;
    s->seq++;
    ts_log(s, before);
    lck_mtx_unlock(s->lock);
}

/* ---- buttons ---- */

/* Power and Volume Down are PMIC inputs (PON real-time status, a read the
 * SPMI arbiter allows); Volume Up is GPIO 107, active low (stock DT
 * gpio_keys/vol_up), set here as an input with a pull-up. */
static uint8_t read_buttons(void)
{
    uint8_t pon = 0, b = 0;
    if (!spmi_read(PM8916_SID_0, PON_RT_STS, &pon)) {
        if (pon & PON_KPDPWR_N_SET)
            b |= MTS_BTN_POWER;
        if (pon & PON_RESIN_N_SET)
            b |= MTS_BTN_VOLDN;
    }
    if (!(msm_readl(TLMM_GPIO_IN_OUT(SURNIA_GPIO_VOL_UP)) & 1u))
        b |= MTS_BTN_VOLUP;
    return b;
}

static void poll_buttons(struct ts_state *s)
{
    uint8_t b = read_buttons();
    if (b == s->buttons)
        return;
    lck_mtx_lock(s->lock);
    LOG("buttons %02x -> %02x", s->buttons, b);
    s->buttons = b;
    s->seq++;
    lck_mtx_unlock(s->lock);
}

static void ts_thread(void *arg, int wait_result)
{
    struct mts *t = arg;
    struct ts_state *s = &t->s;
    msm_writel(3u, TLMM_GPIO_CFG(SURNIA_GPIO_VOL_UP));   /* input, function 0, pull-up */
    int touch = !ts_bringup(t);
    LOG("%s", touch ? "touchscreen ready" : "touchscreen not available; buttons only");
    if (touch) {
        lck_mtx_lock(s->lock);
        s->ready = 1;
        lck_mtx_unlock(s->lock);
    }
    /* Attention polled every 4 ms (2 ms after a report), buttons every 16 ms.
     * The attention interrupt would replace this polling: TODO at the top. */
    for (unsigned tick = 0;; tick++) {
        if (touch && attn_low()) {
            ts_report(s);
            IOSleep(2);
        } else {
            IOSleep(4);
        }
        if (!(tick & 3u))
            poll_buttons(s);
    }
}

/* The latest state, for the user client (tsuc.c). */
void ts_copy_report(void *svc, struct mts_report *r)
{
    struct ts_state *s = &((struct mts *)svc)->s;
    bzero(r, sizeof(*r));
    r->version = MTS_REPORT_VERSION;
    lck_mtx_lock(s->lock);
    r->seq = s->seq;
    r->ready = s->ready;
    if (s->ready) {
        r->max_x = s->max_x;
        r->max_y = s->max_y;
    }
    r->buttons = s->buttons;
    r->n = (uint8_t)(s->n < MTS_MAX_CONTACTS ? s->n : MTS_MAX_CONTACTS);
    for (unsigned i = 0; i < r->n; i++) {
        r->c[i].slot = s->c[i].slot;
        r->c[i].type = s->c[i].type;
        r->c[i].z = s->c[i].z;
        r->c[i].w = s->c[i].w;
        r->c[i].x = s->c[i].x;
        r->c[i].y = s->c[i].y;
    }
    lck_mtx_unlock(s->lock);
}

/* ---- IOService ---- */

static int mts_start(struct mts *t, void *provider)
{
    if (!IOService_start(t, provider))
        return 0;
    t->s.lock = IOLockAlloc();
    void *thread = 0;
    if (!t->s.lock || kernel_thread_start(ts_thread, t, &thread) != 0) {
        LOG("cannot start");
        IOService_stop(t, provider);
        return 0;
    }
    thread_deallocate(thread);
    IOService_registerService(t, 0);
    return 1;
}

static IOReturn mts_newUserClient(struct mts *t, task_t task, void *security, uint32_t type, void **handler)
{
    void *u = tsuc_alloc();
    if (!u)
        return kIOReturnNoMemory;
    if (!VCALL(u, VT_INITWITHTASK3, int (*)(void *, task_t, void *, uint32_t))(u, task, security, type) ||
        !IOService_attach(u, t)) {
        os_release(u);
        return kIOReturnError;
    }
    if (!VCALL(u, VT_START, int (*)(void *, void *))(u, t)) {
        IOService_detach(u, t);
        os_release(u);
        return kIOReturnError;
    }
    *handler = u;
    return kIOReturnSuccess;
}

static struct { vfn *vptr; uint32_t fields[5]; } mts_meta;
static vfn mts_meta_vt[VT_META_SLOTS];
static vfn *mts_vt;   /* VT_IOSERVICE_SLOTS slots, kmod_vt_alloc */

static const void *mts_getMetaClass(const void *self) { return &mts_meta; }

static struct mts *mts_d1(struct mts *t)
{
    IOService_dtor(t);
    return t;
}

static void mts_d0(struct mts *t)
{
    IOService_dtor(t);
    OSObject_delete(t, sizeof(*t));
}

static void mts_free(struct mts *t)
{
    /* Reached only when start failed: a started thread keeps the service. */
    if (t->s.lock)
        IOLockFree(t->s.lock);
    IOService_free(t);
}

static void *mts_alloc(const void *meta)
{
    struct mts *t = OSObject_new(sizeof(*t));
    if (!t)
        return 0;
    bzero(t, sizeof(*t));
    IOService_ctor(t, &mts_meta);
    t->vptr = mts_vt;
    OSMetaClass_instanceConstructed(&mts_meta);
    return t;
}

void ts_meta_init(void)
{
    vfn *base = VT_SLOTS(IOService_vtable);
    mts_vt = kmod_vt_alloc(VT_IOSERVICE_SLOTS);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        mts_vt[i] = base[i];
    mts_vt[VT_D1] = (vfn)mts_d1;
    mts_vt[VT_D0] = (vfn)mts_d0;
    mts_vt[VT_GETMETACLASS] = (vfn)mts_getMetaClass;
    mts_vt[VT_FREE] = (vfn)mts_free;
    mts_vt[VT_START] = (vfn)mts_start;
    mts_vt[VT_NEWUSERCLIENT4] = (vfn)mts_newUserClient;

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        mts_meta_vt[i] = mvt[i];
    mts_meta_vt[VT_META_ALLOC] = (vfn)mts_alloc;
    OSMetaClass_ctor(&mts_meta, "MSMTouch", IOService_gMetaClass, sizeof(struct mts));
    mts_meta.vptr = mts_meta_vt;
}

void ts_meta_fini(void)
{
    OSMetaClass_dtor(&mts_meta);
}
