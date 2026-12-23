/*
 * BLSP1 QUP I2C controllers, polled, in FIFO mode (block mode for reads that
 * do not fit the FIFO) with "v1" tags: START+address, DATA, STOP, REC+len,
 * two 16-bit tags a FIFO word, as mainline drivers/i2c/busses/i2c-qup.c
 * (v1 transfers) describes the hardware. Each message ends with a STOP.
 */
#include "qup.h"
#include "iomap.h"
#include "kern.h"
#include "soc.h"

#define LOG(fmt, ...) IOLog("msmi2c: " fmt "\n", ##__VA_ARGS__)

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
#define I2C_HZ     400000u   /* stock DT qcom,clk-freq-out on both buses */
#define CLK_CTL    ((3u << 8) | ((QUP_SRC_HZ / I2C_HZ) / 2u - 3u))

static uint32_t qr(const struct qup *q, uint32_t off) { return msm_readl(q->base + off); }
static void qw(const struct qup *q, uint32_t off, uint32_t v) { msm_writel(v, q->base + off); }

int qup_poll(uint32_t phys, uint32_t mask, uint32_t want, uint32_t us)
{
    for (uint32_t t = 0; t <= us; t += 2) {
        if ((msm_readl(phys) & mask) == want)
            return 0;
        IODelay(2);
    }
    return -1;
}

static int qup_state(const struct qup *q, uint32_t st)
{
    if (qup_poll(q->base + QUP_STATE, ST_VALID, ST_VALID, 2000))
        return -1;
    qw(q, QUP_STATE, st);
    return qup_poll(q->base + QUP_STATE, ST_VALID | ST_MASK, ST_VALID | st, 2000);
}

static int qup_errors(struct qup *q, const char *what)
{
    uint32_t i2c = qr(q, QUP_I2C_STATUS) & I2C_ERRORS, err = qr(q, QUP_ERROR_FLAGS) & QUP_ERRORS;
    if (!i2c && !err)
        return 0;
    if (err)
        qw(q, QUP_ERROR_FLAGS, err);
    if (q->errors++ < 16)
        LOG("%s: I2C %s failed: status %08x, QUP errors %02x", q->name, what, i2c, err);
    return -1;
}

int qup_open(struct qup *q)
{
    msm_writel(msm_readl(GCC_APCS_CLOCK_BRANCH_ENA_VOTE) | GCC_VOTE_BLSP1_AHB, GCC_APCS_CLOCK_BRANCH_ENA_VOTE);
    if (qup_poll(GCC_BLSP1_AHB_CBCR, GCC_CBCR_CLK_OFF, 0, 10000)) {
        LOG("BLSP1 AHB clock stays off (%08x)", msm_readl(GCC_BLSP1_AHB_CBCR));
        return -1;
    }
    /* I2C core clock: XO, no divider (gcc-msm8916.c ftbl 19.2 MHz) */
    msm_writel(0, q->cmd_rcgr + 4u);
    msm_writel(msm_readl(q->cmd_rcgr) | GCC_RCG_UPDATE, q->cmd_rcgr);
    if (qup_poll(q->cmd_rcgr, GCC_RCG_UPDATE, 0, 10000))
        LOG("%s: I2C clock source update pending (%08x)", q->name, msm_readl(q->cmd_rcgr));
    msm_writel(msm_readl(q->cbcr) | 1u, q->cbcr);
    if (qup_poll(q->cbcr, GCC_CBCR_CLK_OFF, 0, 10000)) {
        LOG("%s: I2C clock stays off (%08x)", q->name, msm_readl(q->cbcr));
        return -1;
    }
    qw(q, QUP_SW_RESET, 1);
    if (qup_poll(q->base + QUP_STATE, ST_VALID | ST_MASK, ST_VALID | ST_RESET, 10000)) {
        LOG("%s: does not come out of reset (state %08x)", q->name, qr(q, QUP_STATE));
        return -1;
    }
    uint32_t io = qr(q, QUP_IO_MODE), blk = (io >> 5) & 3u;
    q->in_fifo = (blk ? blk * 16u : 16u) * (2u << ((io >> 7) & 7u));
    LOG("%s v%08x, input FIFO %u bytes", q->name, qr(q, QUP_HW_VERSION), q->in_fifo);
    return 0;
}

static int xfer(struct qup *q, uint8_t addr7, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen)
{
    int rc = -1;
    if ((!r && !wlen) || (r && !rlen))
        return -1;
    if (qup_state(q, ST_RESET))
        return -1;
    qw(q, QUP_CONFIG, CFG_I2C_MASTER);
    if (r) {
        if (rlen * 2u < q->in_fifo) {
            qw(q, QUP_IO_MODE, IO_REPACK);
            qw(q, QUP_MX_READ_CNT, rlen);
        } else {
            qw(q, QUP_IO_MODE, IO_REPACK | IO_IN_BLOCK);
            qw(q, QUP_MX_INPUT_CNT, rlen);
        }
    } else {
        qw(q, QUP_IO_MODE, IO_REPACK);
    }
    if (qup_state(q, ST_RUN))
        goto out;
    qw(q, QUP_I2C_CLK_CTL, CLK_CTL);
    if (qup_state(q, ST_PAUSE))
        goto out;
    uint32_t addr = (uint32_t)addr7 << 1;
    if (r) {
        qw(q, QUP_OUT_FIFO, (TAG_REC | (rlen & 0xFFu)) << 16 | TAG_START | addr | 1u);
    } else {
        /* tag stream: START+addr, DATA..., STOP+last byte */
        uint32_t word = TAG_START | addr;
        for (unsigned i = 0; i < wlen; i++) {
            uint32_t tag = (i == wlen - 1 ? TAG_STOP : TAG_DATA) | w[i];
            if ((i & 1u) == 0) {
                word |= tag << 16;
                if (qup_poll(q->base + QUP_OPERATIONAL, OP_OUT_FULL, 0, 2000))
                    goto out;
                qw(q, QUP_OUT_FIFO, word);
                word = 0;
            } else {
                word = tag;
                if (i == wlen - 1)
                    qw(q, QUP_OUT_FIFO, word);
            }
        }
    }
    if (qup_state(q, ST_RUN))
        goto out;
    if (r) {
        unsigned pos = 0;
        uint32_t word = 0;
        for (uint32_t t = 0; pos < rlen; ) {
            if (qup_errors(q, "read"))
                goto out;
            if (!(pos & 1u)) {
                if (!(qr(q, QUP_OPERATIONAL) & OP_IN_NOT_EMPTY)) {
                    if (t++ > 20000u) {
                        LOG("%s: I2C read: %u of %u bytes", q->name, pos, rlen);
                        goto out;
                    }
                    IODelay(1);
                    continue;
                }
                word = qr(q, QUP_IN_FIFO);
                r[pos++] = (uint8_t)word;
            } else {
                r[pos++] = (uint8_t)(word >> 16);
            }
        }
    }
    /* the output FIFO drains and the bus goes idle */
    for (uint32_t t = 0;; t++) {
        if (qup_errors(q, r ? "read" : "write"))
            goto out;
        if (!(qr(q, QUP_OPERATIONAL) & OP_OUT_NOT_EMPTY) && !(qr(q, QUP_I2C_STATUS) & I2C_BUS_ACTIVE))
            break;
        if (t > 20000u) {
            LOG("%s: I2C %s: bus stays busy (status %08x)", q->name, r ? "read" : "write",
                qr(q, QUP_I2C_STATUS));
            goto out;
        }
        IODelay(1);
    }
    rc = 0;
out:
    qup_state(q, ST_RESET);
    return rc;
}

int qup_xfer(struct qup *q, uint8_t addr7, const uint8_t *w, unsigned wlen, uint8_t *r, unsigned rlen)
{
    while (__atomic_exchange_n(&q->busy, 1u, __ATOMIC_ACQUIRE))
        IOSleep(1);
    int rc = xfer(q, addr7, w, wlen, r, rlen);
    __atomic_store_n(&q->busy, 0u, __ATOMIC_RELEASE);
    return rc;
}
