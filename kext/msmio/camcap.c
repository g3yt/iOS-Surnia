/*
 * A camera's picture into memory: sensor -> CSIPHY -> CSID -> ISPIF, raw
 * interface 0 -> VFE write master 0. The VFE's image processing is not used.
 * Front (MT9V113): 640 x 480 YUV 4:2:2, PHY and decoder 1, one lane. Rear
 * (S5K5E2): raw Bayer, ten bits packed, PHY and decoder 0, two lanes.
 * Included by cam.c.
 *
 * Register use: Linux's msm camera_v2 (csiphy 3.1, csid 3.1, ispif v2,
 * isp40). The receiver's values are the ones this phone's Android has while
 * its cameras run (read 2026-12-23; docs/CAMERA-PLAN.md). Reading the
 * ISPIF without all of its clocks hangs the phone, so CSI0's are on too.
 */
static uint32_t cap_unit;       /* PHY and decoder: 1 front, 0 rear */

static volatile uint32_t *cap_regs, *cap_smmu;      /* 0x01b00000 + 0x11000; 0x01845000 */
#define MUX(off)   (cap_regs + (off) / 4u)
#define PHY(off)   (cap_regs + (0xac00u + 0x400u * cap_unit + (off)) / 4u)
#define CSID(off)  (cap_regs + (0x8000u + 0x400u * cap_unit + (off)) / 4u)
#define ISPIF(off) (cap_regs + (0xa000u + (off)) / 4u)
#define VFE(off)   (cap_regs + (0x10000u + (off)) / 4u)

/* Also straight into ramoops: a hang then tells its step. */
#define STEP(fmt, ...) do { char b_[240]; snprintf(b_, sizeof b_, "msmcam: " fmt "\n", ##__VA_ARGS__); gpu_ramlog(b_); } while (0)

static int sensor_write(uint8_t addr7, uint16_t reg, uint16_t v)
{
    wr(C(LOAD(0)), CMD_PARAM | (uint32_t)addr7 << 4);
    wr(C(LOAD(0)), CMD_WRITE | 4u << 4 | (uint32_t)(reg >> 8) << 8 | (uint32_t)(reg & 0xff) << 16 | (uint32_t)(v >> 8) << 24);
    wr(C(LOAD(0)), v & 0xffu);
    wr(C(LOAD(0)), CMD_REPORT | 1u << 8);
    return cci_run(0, ST_REPORT0);
}

/* The rear sensor's registers have eight bits. */
static int sensor_write8(uint8_t addr7, uint16_t reg, uint8_t v)
{
    wr(C(LOAD(0)), CMD_PARAM | (uint32_t)addr7 << 4);
    wr(C(LOAD(0)), CMD_WRITE | 3u << 4 | (uint32_t)(reg >> 8) << 8 | (uint32_t)(reg & 0xff) << 16 | (uint32_t)v << 24);
    wr(C(LOAD(0)), CMD_REPORT | 1u << 8);
    return cci_run(0, ST_REPORT0);
}

#include "s5k5e2_setup.h"
#define REAR_ADDR 0x10u

static int rear_table(const struct s5k_reg *t, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (sensor_write8(REAR_ADDR, t[i].reg, t[i].val)) {
            STEP("rear: register %04x not written, status %08x", t[i].reg, last_status);
            return -1;
        }
    return 0;
}

static int rear_configure(int full)
{
    if (sensor_write8(REAR_ADDR, 0x0103, 1))
        return -1;
    IOSleep(50);
    if (rear_table(s5k_init, sizeof s5k_init / sizeof s5k_init[0]) ||
        (full ? rear_table(s5k_full, sizeof s5k_full / sizeof s5k_full[0])
              : rear_table(s5k_half, sizeof s5k_half / sizeof s5k_half[0])))
        return -1;
    return 0;
}

/* Lines of exposure, gain in 1/32, lines a frame: all from the same frame on. */
static int rear_exposure(uint32_t lines, uint32_t gain, uint32_t frame)
{
    const struct s5k_reg t[] = {
        { 0x0104, 1 }, { 0x0340, (uint8_t)(frame >> 8) }, { 0x0341, (uint8_t)frame },
        { 0x0202, (uint8_t)(lines >> 8) }, { 0x0203, (uint8_t)lines },
        { 0x0204, (uint8_t)(gain >> 8) }, { 0x0205, (uint8_t)gain }, { 0x0104, 0 },
    };
    return rear_table(t, sizeof t / sizeof t[0]);
}

enum { OP_W, OP_SET, OP_CLR, OP_WAIT1, OP_WAIT0, OP_MCU };
static const struct { uint16_t reg, val; uint8_t op; } front_setup[] = {
#define W(r, v)     { r, v, OP_W }
#define SET(r, v)   { r, v, OP_SET }
#define CLR(r, v)   { r, v, OP_CLR }
#define WAIT1(r, v) { r, v, OP_WAIT1 }
#define WAIT0(r, v) { r, v, OP_WAIT0 }
#define MCU(r, v)   { r, v, OP_MCU }
#include "mt9v113_setup.h"
#undef W
#undef SET
#undef CLR
#undef WAIT1
#undef WAIT0
#undef MCU
};
#define FRONT_ADDR 0x3du

static int front_mcu(uint16_t var, uint16_t v)
{
    return sensor_write(FRONT_ADDR, 0x098c, var) || sensor_write(FRONT_ADDR, 0x0990, v) ? -1 : 0;
}

static int front_configure(void)
{
    uint16_t v;
    for (uint32_t i = 0; i < sizeof front_setup / sizeof front_setup[0]; i++) {
        uint16_t r = front_setup[i].reg, x = front_setup[i].val;
        int rc = 0;
        switch (front_setup[i].op) {
        case OP_W:
            rc = sensor_write(FRONT_ADDR, r, x);
            break;
        case OP_MCU:
            rc = front_mcu(r, x);
            break;
        case OP_SET:
        case OP_CLR:
            rc = sensor_read(FRONT_ADDR, r, &v) ||
                 sensor_write(FRONT_ADDR, r, front_setup[i].op == OP_SET ? v | x : v & (uint16_t)~x);
            break;
        default:
            /* a controller variable (0990) is read anew only when its address is written again */
            for (int t = 0; !(rc = (r == 0x0990 && sensor_write(FRONT_ADDR, 0x098c, 0xa103)) ||
                                   sensor_read(FRONT_ADDR, r, &v)); t++) {
                if (!(v & x) == (front_setup[i].op == OP_WAIT0))
                    break;
                if (t == 100) {
                    STEP("front: register %04x stays %04x", r, v);     /* Linux goes on too */
                    break;
                }
                IOSleep(5);
            }
        }
        if (rc) {
            STEP("front: setup entry %u (register %04x) failed, status %08x", i, r, last_status);
            return -1;
        }
    }
    /* the sensor's controller takes the new mode over, then 0 */
    if (front_mcu(0xa103, 6))
        return -1;
    for (int t = 0; t < 60; t++) {
        if (sensor_write(FRONT_ADDR, 0x098c, 0xa103) || sensor_read(FRONT_ADDR, 0x0990, &v))
            return -1;
        if (!v)
            return 0;
        IOSleep(10);
    }
    STEP("front: the sensor's controller still works on its mode (%u)", v);
    return 0;
}

static const uint32_t cap_branch[] = {
    0x50004,                                            /* ISPIF's registers */
    0x4e040, 0x4e03c, 0x4e048, 0x4e050, 0x4e058, 0x4e01c,   /* CSI0: registers, core, PHY, raw, pixel, PHY timer */
    0x4f040, 0x4f03c, 0x4f048, 0x4f050, 0x4f058, 0x4f01c,   /* CSI1: + its PHY and the PHY's timer */
    0x58044, 0x58048, 0x58038, 0x58050,                 /* VFE: registers, memory, core, CSI side */
};
#define NBRANCH (sizeof cap_branch / sizeof cap_branch[0])

static int cap_power(int on)
{
    if (!on) {
        for (uint32_t i = NBRANCH; i--;)
            branch(cap_branch[i], 0);
        wr(G(0x58034), rd(G(0x58034)) | 1u);            /* the VFE's power switch: off */
        wr(cap_smmu + 3, rd(cap_smmu + 3) & ~(1u << 9));
        return 0;
    }
    wr(G(0x58034), rd(G(0x58034)) & ~1u);
    if (wait(G(0x58034), 1u << 31, 1u << 31)) {
        STEP("the VFE's power does not come (%08x)", rd(G(0x58034)));
        return -1;
    }
    wr(cap_smmu + 3, rd(cap_smmu + 3) | 1u << 9 | 1u << 12);    /* the VFE's way to memory */
    if (rcg(0x4e020, 1, 7, 0, 0) || rcg(0x4f020, 1, 7, 0, 0) || rcg(0x4f000, 1, 7, 0, 0) || rcg(0x4e000, 1, 7, 0, 0) ||     /* 200 MHz */
        rcg(0x58000, 1, 5, 0, 0))                                                               /* 266.7 MHz */
        return -1;
    for (uint32_t i = 0; i < NBRANCH; i++)
        if (branch(cap_branch[i], 1))
            return -1;
    return 0;
}

static int cap_receiver(void)
{
    wr(MUX(0x30 + 8 * cap_unit), (rd(MUX(0x30 + 8 * cap_unit)) & ~0xfu) | cap_unit);     /* the PHY with its decoder */
    wr(PHY(0x140), 1);
    IOSleep(8);
    wr(PHY(0x140), 0);
    STEP("PHY version %08x", rd(PHY(0x188)));
    wr(PHY(0x1ec), 1);
    wr(PHY(0x1f4), 1);
    wr(PHY(0x144), cap_unit ? 7u : 0xfu);               /* clock lane, one data lane or two */
    for (uint32_t l = 0; l < 3u - cap_unit; l++) {
        wr(PHY(0x40 * l + 4), 0x10);
        wr(PHY(0x40 * l + 8), cap_unit ? 0x14 : 0x1b);  /* settle count */
        wr(PHY(0x1ac + 4 * l), 0x3f);
        wr(PHY(0x1cc + 4 * l), 0x3f);
    }
    wr(CSID(0x0c), 0x7fff);
    if (wait(CSID(0x68), 1u << 11, 1u << 11))
        STEP("decoder: no end of reset (%08x)", rd(CSID(0x68)));
    wr(CSID(0x60), 0xffffffffu);
    wr(CSID(0x04), cap_unit ? 0x43200 : 0x43201);
    wr(CSID(0x08), cap_unit << 17 | 0xfu);              /* which PHY */
    wr(CSID(0x10), cap_unit ? 0x121e : 0x122b);         /* channel 0: type 1e, YUV 4:2:2, or 2b, raw 10 */
    wr(CSID(0x20), cap_unit ? 0x13 : 0x23);
    wr(CSID(0x24), 0x13);
    wr(CSID(0x64), 0x7fffffffu);
    STEP("receiver set; decoder version %08x", rd(CSID(0)));

    wr(MUX(0x28), (rd(MUX(0x28)) & ~0xfu) | cap_unit);  /* raw interface 0 on the decoder's clock */
    wr(ISPIF(0x08), 0xfe0f1fffu);
    IOSleep(10);
    wr(ISPIF(0x200), 1u << 6);
    for (uint32_t i = 0; i < 3; i++) {
        wr(ISPIF(0x208 + 4 * i), 0);
        wr(ISPIF(0x230 + 4 * i), 0xffffffffu);
    }
    wr(ISPIF(0x248), 0xaaaaaaaau);
    wr(ISPIF(0x24c), 0xaaaaaaaau);
    wr(ISPIF(0x254), 0);
    wr(ISPIF(0x258), 0);
    wr(ISPIF(0x268), 0);
    wr(ISPIF(0x26c), 0);
    wr(ISPIF(0x244), cap_unit << 4);                    /* raw 0 from the decoder */
    wr(ISPIF(0x264), 1);                                /* channel 0 */
    wr(ISPIF(0x208), 0x0a493249u);
    wr(ISPIF(0x01c), 1);
    STEP("router set");
    return 0;
}

static int cap_writer(uint32_t line, uint32_t rows, uint32_t a, uint32_t b)
{
    wr(VFE(0x28), 1u << 31);
    wr(VFE(0x2c), 0);
    wr(VFE(0x0c), 0x1ff);
    if (wait(VFE(0x38), 1u << 31, 1u << 31))
        STEP("VFE: no end of reset (%08x)", rd(VFE(0x38)));
    wr(VFE(0x30), 0xffffffffu);
    wr(VFE(0x34), 0xffffffffu);
    wr(VFE(0x24), 1);
    STEP("VFE version %08x", rd(VFE(0)));
    for (uint32_t i = 0; i < 7; i++)
        wr(VFE(0x2c4 + 4 * i), 0xaaa5aaa5u);
    wr(VFE(0x2e0), 0x0001aaa5u);
    wr(VFE(0x4c), 0x3ffff);
    wr(VFE(0x50), 0x10000001u);
    wr(VFE(0x28), 0xe0000000u | 1u << 8 | 0xf0u);       /* write master 0 done, register updates */
    wr(VFE(0x2c), 0xfeffffffu);
    uint32_t words = line / 8u;
    wr(VFE(0x6c), 0);                                   /* line by line */
    wr(VFE(0x70), a);
    wr(VFE(0x74), b);
    wr(VFE(0x78), 0);
    wr(VFE(0x7c), 0x0ff);                               /* its share of the write buffer: 256 from 0 */
    wr(VFE(0x80), ((words + 1u) / 2u - 1u) << 16 | (rows - 1u));
    wr(VFE(0x84), words << 16 | (rows - 1u) << 4 | 2u);
    wr(VFE(0x88), 1);
    wr(VFE(0x8c), 0xffffffffu);
    wr(VFE(0x58), (rd(VFE(0x58)) & ~0xffffu) | 0x500u); /* from raw interface 0 */
    wr(VFE(0x2e8), (rd(VFE(0x2e8)) & 0x60003u) | 4u);   /* channel 0, on */
    wr(VFE(0x974), rd(VFE(0x974)) | 1u);
    wr(VFE(0x6c), 1);
    wr(VFE(0x4c), 1);
    wr(VFE(0x378), 0xf);
    return 0;
}

