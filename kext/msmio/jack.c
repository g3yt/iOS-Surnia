/*
 * Headphones. The jack hangs on a Fairchild FSA8500 (I2C 0x23 on the
 * backlight's bus), which finds out by itself what was plugged in and
 * connects it; Motorola's driver (fsa8500.c) only sets it up and listens.
 * The sensor hub can tell too on some boards, so either counts.
 *
 * While something is plugged in, the PM8916's headphone amplifiers play the
 * same stream (left on RX1, right on RX2) and the speaker's is off. iOS is
 * not told: for it the sound still goes to the speaker, so its volume is the
 * speaker's, copied here with the same ceiling (audio.c, GAIN_CAP_DB).
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "hubcore.h"
#include "../msmaudio/msmaudio.h"
#include "../msmfb/qup.h"

#define LOG(fmt, ...) IOLog("msmjack: " fmt "\n", ##__VA_ARGS__)

extern struct qup bl_bus;
uint32_t bl_level(void);

volatile uint32_t jack_hub;

#define FSA_ADDR   0x23u
#define FSA_ID     0x01u
#define FSA_INT1   0x02u        /* .. 0x06; cleared by reading, but for the last: what is plugged in */
#define FSA_CTL2   0x12u
#define FSA_RESET  0x15u
#define FSA_PLUGGED   0x07u     /* INT1: 3 poles, 4 poles OMTP, 4 poles CTIA */
#define FSA_UNPLUGGED 0x18u     /* INT1: serial cable, disconnected */

static volatile uint32_t *cdc;
static uint32_t errors;

static int fsa_read(uint8_t reg, uint8_t *v, unsigned n)
{
    return qup_xfer(&bl_bus, FSA_ADDR, &reg, 1, 0, 0) || qup_xfer(&bl_bus, FSA_ADDR, 0, 0, v, n) ? -1 : 0;
}

static int fsa_write(uint8_t reg, uint8_t v)
{
    const uint8_t w[2] = { reg, v };
    return qup_xfer(&bl_bus, FSA_ADDR, w, 2, 0, 0);
}

static void a(uint16_t addr, uint8_t mask, uint8_t v)
{
    uint8_t was = 0;
    if (spmi_read(PM8916_SID_1, addr, &was) || spmi_write(PM8916_SID_1, addr, (uint8_t)((was & ~mask) | v)))
        if (errors++ < 4)
            LOG("PMIC register %04x failed", addr);
}

#define C(off) cdc[(off) / 4u]
static void c(uint32_t off, uint32_t mask, uint32_t v) { C(off) = (C(off) & ~mask) | v; }

/* The speaker's level and mute (hw_gain, RX3) for RX1 and RX2. */
static void follow_volume(void)
{
    uint32_t v = C(0x09c) & 0xffu, m = C(0x094) & 1u;
    if ((C(0x05c) & 0xffu) != v || (C(0x07c) & 0xffu) != v) {
        C(0x05c) = v;
        C(0x07c) = v;
    }
    if ((C(0x054) & 1u) != m || (C(0x074) & 1u) != m) {
        c(0x054, 1u, m);
        c(0x074, 1u, m);
    }
}

/* Motorola's order (msm8x16-wcd.c): charge pump, DACs, amplifiers, unmute. */
static void headphones(int on)
{
    if (on) {
        a(0xf1b2, 0x80, 0);                     /* speaker amplifier off */
        a(0xf1b0, 0x80, 0);
        c(0x054, 1u, 1u);                       /* RX1, RX2 muted */
        c(0x074, 1u, 1u);
        C(0x180) = 3u;                          /* RX1 = left */
        C(0x18c) = 4u;                          /* RX2 = right */
        c(0x020, 3u, 3u);                       /* their interpolators */
        a(0xf04a, 0xc0, 0xc0);                  /* charge pump and PDM clocks */
        a(0xf180, 0x01, 0x01);                  /* negative charge pump */
        IOSleep(2);
        a(0xf19b, 0x02, 0x02);                  /* DACs held in reset */
        a(0xf19d, 0x02, 0x02);
        a(0xf04a, 0x03, 0x03);
        a(0xf049, 0x03, 0x03);
        a(0xf052, 0x01, 0x01);                  /* right DAC from RX2 */
        a(0xf19b, 0x08, 0x08);
        a(0xf19d, 0x08, 0x08);
        a(0xf19b, 0x02, 0);
        a(0xf19d, 0x02, 0);
        a(0xf183, 0x20, 0x20);
        a(0xf197, 0x30, 0x30);                  /* both amplifiers */
        IOSleep(7);
        a(0xf19a, 0x04, 0x04);
        a(0xf19c, 0x04, 0x04);
        follow_volume();
    } else {
        c(0x054, 1u, 1u);
        c(0x074, 1u, 1u);
        IOSleep(20);
        a(0xf19a, 0x04, 0);
        a(0xf19c, 0x04, 0);
        a(0xf197, 0x30, 0);
        IOSleep(5);
        a(0xf19b, 0x08, 0);
        a(0xf19d, 0x08, 0);
        a(0xf049, 0x03, 0);
        a(0xf04a, 0x43, 0);                     /* not 0x80: the speaker's clock too */
        a(0xf180, 0x01, 0);
        c(0x020, 3u, 0);
        a(0xf1b0, 0x80, 0x80);
        a(0xf1b2, 0x80, 0x80);
    }
}

static int fsa_setup(void)
{
    static const uint8_t init[][2] = {          /* stock device tree, fsa8500-init-regs */
        { 0x0c, 0x41 }, { 0x0f, 0xf9 }, { 0x11, 0x84 }, { 0x13, 0xbf }, { 0x14, 0x69 },
    };
    uint8_t id = 0, ctl2 = 0;
    if (fsa_read(FSA_ID, &id, 1)) {
        LOG("no FSA8500 answers");
        return -1;
    }
    int bad = fsa_write(FSA_RESET, 0x03);
    IOSleep(10);
    for (unsigned i = 0; i < sizeof(init) / sizeof(init[0]); i++)
        bad |= fsa_write(init[i][0], init[i][1]);
    bad |= fsa_read(FSA_CTL2, &ctl2, 1) || fsa_write(FSA_CTL2, ctl2 | 0x08u);   /* no serial cable detection */
    LOG("FSA8500 id %02x%s", id, bad ? ", setting it up FAILED" : "");
    return bad ? -1 : 0;
}

static void jack_thread(void *arg, int wait_result)
{
    for (int i = 0; i < 600 && !hw_ready(); i++)
        IOSleep(100);
    cdc = (volatile uint32_t *)ml_io_map(0x0771c000u, 0x1000u);
    if (!hw_ready() || !cdc)
        return;
    bl_level();                                 /* opens the bus if nothing has */
    int fsa = !fsa_setup(), in = 0, now = 0;
    for (unsigned n = 0, fails = 0;; n++) {
        IOSleep(in ? 100 : 300);
        if (fsa && (!in || n % 3 == 0)) {
            uint8_t s[5] = { 0 };
            if (fsa_read(FSA_INT1, s, 5)) {
                if (++fails == 20) {
                    LOG("the FSA8500 stopped answering");
                    fsa = 0;
                    now = 0;
                }
            } else {
                fails = 0;
                if (s[0])
                    LOG("event %02x, keys %02x %02x %02x, plugged in %02x", s[0], s[1], s[2], s[3], s[4]);
                if (s[0] & FSA_UNPLUGGED)
                    now = 0;
                if (s[0] & FSA_PLUGGED)
                    now = 1;
            }
        }
        int want = now || (jack_hub & HUB_HS_DETECTED);
        if (want != in) {
            in = want;
            headphones(in);
            LOG("sound on the %s%s", in ? "headphones" : "speaker", errors ? " (PMIC errors)" : "");
        } else if (in) {
            follow_volume();
        }
    }
}

void jack_start(void)
{
    void *th;
    if (kernel_thread_start(jack_thread, 0, &th) == 0)
        thread_deallocate(th);
}
