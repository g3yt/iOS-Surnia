/*
 * Motorola's sensor hub: an STM32L0 on SPI (BLSP1 QUP3) that owns the
 * accelerometer, the CT406 light and proximity sensor and the headset
 * detection. Its firmware is in its own flash, put there by the factory;
 * nothing here writes it (the boot loader pin BSLEN stays low).
 *
 * Pins, from the stock device tree (stml0xx@0, "gpios" in the order of
 * Motorola's driver): 115 interrupt, 120 reset (low), 121 BSLEN, 113 wake
 * interrupt, 4 ready for a message, 38 last message was good, 110 keep
 * awake; SPI on 8 (out), 9 (in), 10 (select), 11 (clock), function 1. Its
 * supplies L6 and L17 are always on.
 *
 * One thread does everything: brings the hub up (reset, wait for "init
 * complete" on the wake interrupt, answer it, send the settings), then
 * polls both interrupt lines and hands samples to sens.c. The lines are
 * edges, so they are caught by the TLMM's edge latch, which is not routed to
 * any processor.
 *
 * The select line is driven by hand, so a 96-byte message can be sent as two
 * FIFO loads: the FIFOs hold 64 bytes.
 */
#include "kern.h"
#include "soc.h"
#include "hubcore.h"
#include "msmio.h"

#define LOG(fmt, ...) IOLog("msmhub: " fmt "\n", ##__VA_ARGS__)

#define P_INT     115u
#define P_RESET   120u
#define P_BSLEN   121u
#define P_WAKE    113u
#define P_READY   4u
#define P_ACK     38u
#define P_AWAKE   110u
#define P_MOSI    8u
#define P_MISO    9u
#define P_CS      10u
#define P_CLK     11u

/* ---- register windows ---- */
#define QUP3_PHYS 0x078B7000u
#define GCC_PHYS  (GCC_BASE + 0x4000u)      /* QUP3's clocks: 0x401c, 0x4024 */
#define LOW_PINS  40u
#define HIGH_FROM 110u
#define HIGH_PINS 12u

static volatile uint32_t *qup, *gcc, *lo, *hi;

static uint32_t rd(volatile uint32_t *p)
{
    uint32_t v = *p;
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

static void wr(volatile uint32_t *p, uint32_t v)
{
    __asm__ volatile("dsb sy" ::: "memory");
    *p = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static volatile uint32_t *pin(unsigned n, uint32_t off)     /* 0 cfg, 4 in/out, 8 interrupt cfg, 0xc latch */
{
    volatile uint32_t *b = n < LOW_PINS ? lo : hi;
    return b + ((n < LOW_PINS ? n : n - HIGH_FROM) * 0x1000u + off) / 4u;
}

#define GPIO_OE (1u << 9)
static int pin_in(unsigned n) { return rd(pin(n, 4)) & 1u; }
static void pin_out(unsigned n, int v) { wr(pin(n, 4), v ? 2u : 0u); }
static void pin_output(unsigned n, int v) { pin_out(n, v); wr(pin(n, 0), GPIO_OE); }

/* Latch rising edges: raw status on, edge detection, active high, sent to
 * no processor (target 7), interrupt itself off. */
static void pin_latch(unsigned n)
{
    wr(pin(n, 0), 0);
    wr(pin(n, 8), 7u << 5 | 1u << 4 | 1u << 2 | 1u << 1);
    wr(pin(n, 0xc), 0);
}
static int pin_latched(unsigned n) { return rd(pin(n, 0xc)) & 1u; }
static void pin_unlatch(unsigned n) { wr(pin(n, 0xc), 0); }

/* ---- SPI (spi-qup.c in Linux describes the controller) ---- */
#define Q_CONFIG   0x000u
#define Q_STATE    0x004u
#define Q_IO_MODES 0x008u
#define Q_SW_RESET 0x00Cu
#define Q_OPER     0x018u
#define Q_ERR      0x01Cu
#define Q_ERR_EN   0x020u
#define Q_OPER_MASK 0x028u
#define Q_OUT_CNT  0x100u
#define Q_OUT_FIFO 0x110u
#define Q_WR_CNT   0x150u
#define Q_IN_CNT   0x200u
#define Q_RD_CNT   0x208u
#define Q_IN_FIFO  0x218u
#define S_CONFIG   0x300u
#define S_IO       0x304u
#define S_ERR      0x308u
#define S_ERR_EN   0x30Cu
#define ST_VALID   4u
enum { ST_RESET = 0, ST_RUN = 1, ST_CLEAR = 2, ST_PAUSE = 3 };

#define Q(off) (qup + (off) / 4u)

static int poll(volatile uint32_t *r, uint32_t mask, uint32_t want, uint32_t us)
{
    for (uint32_t t = 0; t <= us; t += 2) {
        if ((rd(r) & mask) == want)
            return 0;
        IODelay(2);
    }
    return -1;
}

static int state(uint32_t st)
{
    if (poll(Q(Q_STATE), ST_VALID, ST_VALID, 2000))
        return -1;
    if (st == ST_RESET && (rd(Q(Q_STATE)) & 3u) == ST_PAUSE) {
        wr(Q(Q_STATE), ST_CLEAR);
        wr(Q(Q_STATE), ST_CLEAR);
    } else {
        wr(Q(Q_STATE), st);
    }
    return poll(Q(Q_STATE), ST_VALID | 3u, ST_VALID | st, 2000);
}

static int spi_open(void)
{
    uint32_t vote = msm_readl(GCC_APCS_CLOCK_BRANCH_ENA_VOTE);
    if (!(vote & GCC_VOTE_BLSP1_AHB))       /* on for the touchscreen already */
        msm_writel(vote | GCC_VOTE_BLSP1_AHB, GCC_APCS_CLOCK_BRANCH_ENA_VOTE);
    /* 19.2 MHz / 5 = 3.84 MHz (Motorola: 4 MHz): divider 2 * 5 - 1, source XO, no M/N */
    volatile uint32_t *cmd = gcc + 0x24 / 4, *cbcr = gcc + 0x1c / 4;
    wr(cmd + 1, 9u);
    wr(cmd, rd(cmd) | 1u);
    if (poll(cmd, 1u, 0, 10000))
        LOG("SPI clock source: update pending (%08x)", rd(cmd));
    wr(cbcr, rd(cbcr) | 1u);
    if (poll(cbcr, 1u << 31, 0, 10000)) {
        LOG("SPI clock stays off (%08x)", rd(cbcr));
        return -1;
    }
    wr(Q(Q_SW_RESET), 1);
    if (poll(Q(Q_STATE), ST_VALID | 3u, ST_VALID | ST_RESET, 10000)) {
        LOG("SPI controller does not come out of reset (%08x)", rd(Q(Q_STATE)));
        return -1;
    }
    wr(Q(Q_OPER), 0);
    wr(Q(Q_IO_MODES), 0);
    wr(Q(Q_OPER_MASK), 0);
    wr(Q(S_ERR_EN), 3u);
    wr(Q(Q_ERR_EN), 0x3Cu);
    wr(Q(S_CONFIG), 1u << 9);               /* mode 0: sample on the first edge */
    wr(Q(S_IO), 1u);                        /* drive the lines between transfers */
    return 0;
}

static struct {
    uint32_t good, not_ready, nack, spi, crc, dead;
} stat;

/* n bytes (a multiple of 4, up to 64) both ways, the select line as it is. */
static int fifo_xfer(const uint8_t *tx, uint8_t *rx, unsigned n)
{
    int rc = -1;
    if (state(ST_RESET))
        return -1;
    wr(Q(Q_RD_CNT), n / 4);
    wr(Q(Q_WR_CNT), n / 4);
    wr(Q(Q_IN_CNT), 0);
    wr(Q(Q_OUT_CNT), 0);
    wr(Q(Q_IO_MODES), 0);
    wr(Q(Q_CONFIG), 1u << 8 | 31u);         /* SPI, 32-bit words, both directions */
    if (state(ST_RUN) || state(ST_PAUSE))
        goto out;
    for (unsigned i = 0; i < n; i += 4)
        wr(Q(Q_OUT_FIFO), tx ? (uint32_t)tx[i] << 24 | (uint32_t)tx[i + 1] << 16 | (uint32_t)tx[i + 2] << 8 | tx[i + 3] : 0);
    if (state(ST_RUN))
        goto out;
    for (unsigned i = 0; i < n; i += 4) {
        if (poll(Q(Q_OPER), 1u << 5, 1u << 5, 2000))        /* input FIFO not empty */
            goto out;
        uint32_t w = rd(Q(Q_IN_FIFO));
        for (unsigned k = 0; k < 4; k++)
            rx[i + k] = (uint8_t)(w >> (24 - 8 * k));
    }
    rc = (rd(Q(Q_ERR)) & 0x3Cu) || (rd(Q(S_ERR)) & 3u) ? -1 : 0;
out:
    wr(Q(Q_ERR), 0x3Cu);
    wr(Q(S_ERR), 3u);
    state(ST_RESET);
    return rc;
}

static int ready(void)
{
    for (uint32_t t = 0; t < 5000u; t += 10) {
        if (pin_in(P_READY))
            return 1;
        IODelay(10);
    }
    return 0;
}

static int transfer(const uint8_t *tx, uint8_t *rx)
{
    if (!ready()) {
        stat.not_ready++;
        return -1;
    }
    pin_out(P_CS, 0);
    IODelay(2);
    int rc = fifo_xfer(tx, rx, 48);
    if (!rc)
        rc = fifo_xfer(tx ? tx + 48 : 0, rx + 48, 48);
    IODelay(2);
    pin_out(P_CS, 1);
    if (rc) {
        stat.spi++;
        return -1;
    }
    ready();                                /* it has looked at the message */
    if (!pin_in(P_ACK)) {
        stat.nack++;
        return -1;
    }
    return 0;
}

static uint8_t tx[HUB_MSG], rx[HUB_MSG];    /* the hub's thread only */

#define TRIES 5
static int hub_write(uint8_t reg, const uint8_t *data, unsigned n)
{
    hub_message(tx, HUB_WRITE_REG, reg, data, n);
    for (int i = 0; i < TRIES; i++)
        if (!transfer(tx, rx)) {
            stat.good++;
            return 0;
        }
    return -1;
}

static int hub_read(uint8_t type, uint8_t reg, unsigned n)   /* the answer is in rx */
{
    hub_message(tx, type, reg, 0, n);
    for (int i = 0; i < TRIES; i++) {
        if (transfer(tx, rx) || transfer(0, rx))
            continue;
        int rc = hub_reply(rx);
        if (!rc) {
            stat.good++;
            return 0;
        }
        if (rc > 0)
            stat.dead++;
        else
            stat.crc++;
    }
    return -1;
}

/* ---- bring-up ---- */

static int hub_map(void)
{
    qup = (volatile uint32_t *)ml_io_map(QUP3_PHYS, 0x1000u);
    gcc = (volatile uint32_t *)ml_io_map(GCC_PHYS, 0x1000u);
    lo = (volatile uint32_t *)ml_io_map(TLMM_BASE, LOW_PINS * 0x1000u);
    hi = (volatile uint32_t *)ml_io_map(TLMM_BASE + HIGH_FROM * 0x1000u, HIGH_PINS * 0x1000u);
    return qup && gcc && lo && hi ? 0 : -1;
}

static void hub_reset(void)
{
    pin_output(P_BSLEN, 0);                 /* its own program, not its boot loader */
    pin_output(P_AWAKE, 1);
    pin_output(P_RESET, 1);
    IOSleep(200);
    pin_out(P_RESET, 0);
    IOSleep(200);
    pin_unlatch(P_INT);
    pin_unlatch(P_WAKE);
    pin_out(P_RESET, 1);
    IOSleep(50);
}

static const uint8_t prox_settings[20] = {
    /* stock device tree: detect 0xc8, undetect 0xa5, recalibrate 0x64, 4 pulses;
     * the driver's defaults: gain 2 and the light formula's factors */
    0x00, 0xc8, 0x00, 0xa5, 0x00, 0x64, 0x04, 0x02, 0x02, 0x94, 0x05, 0x5A, 0x00, 0x64, 0x00, 0xDA, 0x01, 0x86, 0x00, 0x64,
};
static const uint8_t headset_settings[16] = {
    /* insertion 500, removal 0x80, button down and up 50 ms; four button thresholds */
    0x01, 0xf4, 0x00, 0x80, 0x00, 0x32, 0x00, 0x32, 0x00, 0x9d, 0x01, 0x45, 0x02, 0x01, 0x03, 0xb0,
};

static volatile uint32_t want_us[4];        /* by SENS_* */
static uint32_t applied_us[4];
static struct hub_scale scale;
static uint32_t samples, reads, quiet_reads, resets;
static int prox_on, headset = -1;

void hub_set_interval(int kind, uint32_t us)
{
    if (kind >= SENS_ACCEL && kind <= SENS_PROX)
        want_us[kind] = us;
}

static uint32_t ms_of(uint32_t us, uint32_t least, uint32_t most)
{
    uint32_t ms = us / 1000u;
    return ms < least ? least : ms > most ? most : ms;
}

#define ALS_MS 500u

/* What iOS asked for, sent when it changes. */
static int hub_apply(int force)
{
    uint32_t a = want_us[SENS_ACCEL], p = want_us[SENS_PROX];
    if (!force && a == applied_us[SENS_ACCEL] && p == applied_us[SENS_PROX])
        return 0;
    uint8_t b[3] = { 0 };
    int bad = 0;
    if (a) {
        b[0] = (uint8_t)ms_of(a, 10, 200);
        bad |= hub_write(HUB_ACCEL_RATE, b, 1);
    }
    uint32_t m = HUB_M_ALS | (a ? HUB_M_ACCEL : 0);
    b[0] = (uint8_t)m; b[1] = (uint8_t)(m >> 8); b[2] = (uint8_t)(m >> 16);
    bad |= hub_write(HUB_NONWAKE_CONFIG, b, 3);
    m = HUB_M_HEADSET | (p ? HUB_M_PROX : 0);
    b[0] = (uint8_t)m; b[1] = (uint8_t)(m >> 8); b[2] = (uint8_t)(m >> 16);
    bad |= hub_write(HUB_WAKE_CONFIG, b, 3);
    if (bad)
        return -1;
    applied_us[SENS_ACCEL] = a;
    applied_us[SENS_PROX] = p;
    if (!p && prox_on) {
        prox_on = 0;
        sens_prox(0);
    }
    return 0;
}

static int hub_configure(void)
{
    int bad = 0;
    const uint8_t als[2] = { ALS_MS >> 8, ALS_MS & 0xFF }, hw = 2, one = 1;
    bad |= hub_write(HUB_ALS_RATE, als, 2);
    bad |= hub_write(HUB_PROX_SETTINGS, prox_settings, 20);
    bad |= hub_write(HUB_HEADSET_SETTINGS, headset_settings, 16);
    bad |= hub_write(HUB_HEADSET_HW_VER, &hw, 1);
    bad |= hub_write(HUB_HEADSET_CONTROL, &one, 1);
    bad |= hub_apply(1);
    return bad ? -1 : 0;
}

static void hub_wake_data(const struct hub_wake *w)
{
    if ((w->status & HUB_M_PROX) && applied_us[SENS_PROX]) {
        int near = w->prox != 0;
        LOG("proximity %u", w->prox);
        prox_on = near;
        sens_prox(near);
    }
    if ((w->status & HUB_M_HEADSET) && w->headset != headset) {
        headset = w->headset;
        jack_hub = w->headset;
        LOG("headset state %02x", w->headset);
        sens_note(SENS_PROX, "msm-headset", w->headset);
    }
}

/* 0 when the hub answered "init complete" and took its settings. */
static int hub_up(void)
{
    struct hub_wake w;
    hub_reset();
    unsigned t;
    for (t = 0; t < 3000 && !pin_latched(P_WAKE) && !pin_in(P_WAKE); t += 10)
        IOSleep(10);
    LOG("after reset: wake line %s (%u ms), ready %d, ack %d, int %d", t < 3000 ? "came" : "never came", t,
        pin_in(P_READY), pin_in(P_ACK), pin_in(P_INT));
    /* Without the line, ask all the same: it may have been missed. */
    for (int i = 0; i < 20; i++) {
        pin_unlatch(P_WAKE);
        if (!hub_read(HUB_READ_WAKE, 0, HUB_BODY)) {
            hub_parse_wake(rx, &w);
            if (w.status & HUB_M_INIT_COMPLETE)
                break;
            LOG("wake status %06x while waiting for init complete", w.status);
        }
        if (i == 19) {
            LOG("no init complete (not ready %u, refused %u, SPI errors %u, bad CRC %u, all-zero %u)", stat.not_ready,
                stat.nack, stat.spi, stat.crc, stat.dead);
            return -1;
        }
        IOSleep(100);
    }
    const uint8_t one = 1;
    if (hub_write(HUB_INIT_COMPLETE, &one, 1))
        return -1;
    if (!hub_read(HUB_READ_REG, HUB_REV_ID, 1)) {
        LOG("firmware version %02x", rx[0]);
        sens_note(SENS_ACCEL, "msm-hub-version", rx[0]);
    }
    return hub_configure();
}

static int hub_read_irq(void)
{
    static struct hub_event e;              /* this thread only */
    if (hub_read(HUB_READ_IRQ, 0, HUB_BODY))
        return -1;
    hub_parse_irq(rx, &e);
    reads++;
    if (!(e.status & (HUB_M_ACCEL | HUB_M_ALS)))
        quiet_reads++;
    for (unsigned i = 0; i < e.accels; i++) {
        int32_t g[3];
        if (hub_scale_add(&scale, e.accel[i])) {
            LOG("accelerometer: %u units per g (at rest %d %d %d)", scale.lsb, e.accel[i][0], e.accel[i][1], e.accel[i][2]);
            sens_note(SENS_ACCEL, "msm-units-per-g", scale.lsb);
        }
        hub_to_ios(&scale, e.accel[i], g);
        if (samples++ < 4)
            LOG("sample %d %d %d", e.accel[i][0], e.accel[i][1], e.accel[i][2]);
        sens_accel(g);
    }
    if (e.status & HUB_M_ALS) {
        static uint32_t logged;
        if (logged < 8 && ++logged)
            LOG("light %u lux", e.lux);
        sens_lux(e.lux);
    }
    return 0;
}

static void hub_run(void)       /* returns when the hub must be reset */
{
    unsigned bad = 0, idle_ms = 0, since_log = 0;
    for (;;) {
        uint32_t a = applied_us[SENS_ACCEL];
        unsigned nap = a ? ms_of(a / 2, 5, 20) : applied_us[SENS_PROX] ? 30 : 100;
        IOSleep(nap);
        idle_ms += nap;
        since_log += nap;
        if (hub_apply(0))
            bad++;
        if (pin_latched(P_WAKE) || pin_in(P_WAKE)) {
            struct hub_wake w;
            pin_unlatch(P_WAKE);
            if (hub_read(HUB_READ_WAKE, 0, HUB_BODY)) {
                bad++;
            } else {
                bad = 0;
                hub_parse_wake(rx, &w);
                if (w.status & (HUB_M_HUB_RESET | HUB_M_INIT_COMPLETE)) {
                    LOG("the hub restarted (%06x)", w.status);
                    return;
                }
                hub_wake_data(&w);
            }
        }
        /* The line, or (in case edges get lost) a look every second. */
        if (pin_latched(P_INT) || pin_in(P_INT) || idle_ms >= 1000) {
            pin_unlatch(P_INT);
            idle_ms = 0;
            if (hub_read_irq())
                bad++;
            else
                bad = 0;
        }
        if (since_log >= 60000) {
            since_log = 0;
            sens_note(SENS_ACCEL, "msm-samples", samples);
            LOG("%u samples in %u reads (%u empty), %u good messages, not ready %u, refused %u, SPI errors %u, CRC %u, zero %u",
                samples, reads, quiet_reads, stat.good, stat.not_ready, stat.nack, stat.spi, stat.crc, stat.dead);
        }
        if (bad >= 4) {
            LOG("the hub stopped answering");
            return;
        }
    }
}

static void hub_thread(void *arg, int wait_result)
{
    IOSleep(3000);                          /* after the display, touch and SD bring-up */
    if (hub_map()) {
        LOG("cannot map the registers");
        return;
    }
    /* SPI pins: function 1, 2 mA, no pull; the select line by hand */
    pin_output(P_CS, 1);
    wr(pin(P_MOSI, 0), 1u << 2);
    wr(pin(P_MISO, 0), 1u << 2);
    wr(pin(P_CLK, 0), 1u << 2);
    wr(pin(P_READY, 0), 0);
    wr(pin(P_ACK, 0), 0);
    pin_latch(P_INT);
    pin_latch(P_WAKE);
    if (spi_open())
        return;
    /* A hub that keeps failing is asked less and less often, then left alone. */
    for (unsigned fails = 0; fails < 6; ) {
        resets++;
        if (hub_up()) {
            fails++;
            IOSleep(2000u << fails);
            continue;
        }
        LOG("running (reset %u)", resets);
        uint32_t before = stat.good;
        hub_run();
        fails = stat.good - before > 1000 ? 0 : fails + 1;
        IOSleep(1000);
    }
    LOG("given up; no sensors until the next start");
}

void hub_start(void)
{
    void *th;
    if (kernel_thread_start(hub_thread, 0, &th) == 0)
        thread_deallocate(th);
}
