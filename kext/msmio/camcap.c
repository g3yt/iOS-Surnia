/*
 * The front camera's picture into memory: sensor (MT9V113, 640 x 480 YUV
 * 4:2:2) -> CSIPHY1 -> CSID1 -> ISPIF, raw interface 0 -> VFE write master
 * 0. The VFE's image processing is not used. Included by cam.c.
 *
 * Register use: Linux's msm camera_v2 (csiphy 3.1, csid 3.1, ispif v2,
 * isp40). The receiver's values are the ones this phone's Android has while
 * its front camera runs (read 2026-12-23; docs/CAMERA-PLAN.md). Reading the
 * ISPIF without all of its clocks hangs the phone, so CSI0's are on too.
 */
#define CAP_W 640u
#define CAP_H 480u
#define CAP_LINE (CAP_W * 2u)
#define CAP_BYTES (CAP_LINE * CAP_H)

static volatile uint32_t *cap_regs, *cap_smmu;      /* 0x01b00000 + 0x11000; 0x01845000 */
#define MUX(off)   (cap_regs + (off) / 4u)
#define PHY(off)   (cap_regs + (0xb000u + (off)) / 4u)
#define CSID(off)  (cap_regs + (0x8400u + (off)) / 4u)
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
    0x4e040, 0x4e03c, 0x4e050, 0x4e058,                 /* CSI0: registers, core, raw, pixel */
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
    if (rcg(0x4e020, 1, 7, 0, 0) || rcg(0x4f020, 1, 7, 0, 0) || rcg(0x4f000, 1, 7, 0, 0) ||     /* 200 MHz */
        rcg(0x58000, 1, 5, 0, 0))                                                               /* 266.7 MHz */
        return -1;
    for (uint32_t i = 0; i < NBRANCH; i++)
        if (branch(cap_branch[i], 1))
            return -1;
    return 0;
}

static int cap_receiver(void)
{
    wr(MUX(0x38), (rd(MUX(0x38)) & ~0xfu) | 1u);        /* PHY 1 with decoder 1 */
    wr(PHY(0x140), 1);
    IOSleep(8);
    wr(PHY(0x140), 0);
    STEP("PHY version %08x", rd(PHY(0x188)));
    wr(PHY(0x1ec), 1);
    wr(PHY(0x1f4), 1);
    wr(PHY(0x144), 3u << 1 | 1u);                       /* clock lane, one data lane */
    for (uint32_t l = 0; l < 2; l++) {
        wr(PHY(0x40 * l + 4), 0x10);
        wr(PHY(0x40 * l + 8), 0x14);                    /* settle count */
        wr(PHY(0x1ac + 4 * l), 0x3f);
        wr(PHY(0x1cc + 4 * l), 0x3f);
    }
    wr(CSID(0x0c), 0x7fff);
    if (wait(CSID(0x68), 1u << 11, 1u << 11))
        STEP("decoder: no end of reset (%08x)", rd(CSID(0x68)));
    wr(CSID(0x60), 0xffffffffu);
    wr(CSID(0x04), 0x43200);
    wr(CSID(0x08), 1u << 17 | 0xfu);                    /* PHY 1 */
    wr(CSID(0x10), 0x121e);                             /* type 1e, YUV 4:2:2, is channel 0 */
    wr(CSID(0x20), 0x13);
    wr(CSID(0x24), 0x13);
    wr(CSID(0x64), 0x7fffffffu);
    STEP("receiver set; decoder version %08x", rd(CSID(0)));

    wr(MUX(0x28), (rd(MUX(0x28)) & ~0xfu) | 1u);        /* raw interface 0 on decoder 1's clock */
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
    wr(ISPIF(0x244), 1u << 4);                          /* raw 0 from decoder 1 */
    wr(ISPIF(0x264), 1);                                /* channel 0 */
    wr(ISPIF(0x208), 0x0a493249u);
    wr(ISPIF(0x01c), 1);
    STEP("router set");
    return 0;
}

static int cap_writer(uint32_t a, uint32_t b)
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
    uint32_t words = CAP_LINE / 8u;
    wr(VFE(0x6c), 0);                                   /* line by line */
    wr(VFE(0x70), a);
    wr(VFE(0x74), b);
    wr(VFE(0x78), 0);
    wr(VFE(0x7c), 0x0ff);                               /* its share of the write buffer: 256 from 0 */
    wr(VFE(0x80), ((words + 1u) / 2u - 1u) << 16 | (CAP_H - 1u));
    wr(VFE(0x84), words << 16 | (CAP_H - 1u) << 4 | 2u);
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

/* The picture, small and grey, for ramoops: "CAM:" lines of hex digits, 160 x 120. */
static void cap_show(const volatile uint8_t *p)
{
    static char s[168];
    for (uint32_t y = 0; y < CAP_H; y += 4) {
        char *q = s;
        q += snprintf(q, 8, "CAM:");
        for (uint32_t x = 0; x < CAP_W; x += 4)
            *q++ = "0123456789abcdef"[p[y * CAP_LINE + x * 2u + 1u] >> 4];
        *q++ = '\n';
        *q = 0;
        gpu_ramlog(s);
    }
}

/* One look at the stream: buffers a and b filled in turn for two seconds. */
static void cap_test(void)
{
    uint32_t phys[2] = { 0, 0 };
    uint8_t *va[2];
    for (int i = 0; i < 2; i++) {
        va[i] = IOMallocContiguous(CAP_BYTES, 4096, &phys[i]);
        if (!va[i]) {
            STEP("no memory");
            return;
        }
        for (uint32_t k = 0; k < CAP_BYTES / 4u; k++)
            ((uint32_t *)(void *)va[i])[k] = 0x5a5a5a5au;
        flush_dcache((uint32_t)(uintptr_t)va[i], CAP_BYTES, 0);
    }
    STEP("buffers at %08x %08x", phys[0], phys[1]);
    cap_regs = (volatile uint32_t *)ml_io_map(0x01b00000u, 0x11000u);
    cap_smmu = (volatile uint32_t *)ml_io_map(0x01845000u, 0x1000u);
    if (!cap_regs || !cap_smmu || cap_power(1))
        return;
    STEP("camera blocks on; clock muxes %08x %08x", rd(MUX(0x20)), rd(MUX(0x28)));
    cap_receiver();
    cap_writer(phys[0], phys[1]);
    STEP("VFE set");
    if (front_configure() || sensor_write(FRONT_ADDR, 0x3400, 0x7a24)) {
        STEP("front: setup failed");
    } else {
        /* Its first frame is a piece, and the write master only counts lines: let
         * whole frames come before the router opens, or every picture is shifted. */
        IOSleep(300);
        wr(ISPIF(0x248), 0xfffffdffu);                  /* raw 0, channel 0: on at the next frame */
        STEP("front: sending");
        uint32_t frames = 0, err = 0;
        for (int t = 0; t < 200; t++) {
            uint32_t s0 = rd(VFE(0x38)), s1 = rd(VFE(0x3c));
            wr(VFE(0x30), s0);
            wr(VFE(0x34), s1);
            wr(VFE(0x24), 1);
            frames += s0 >> 8 & 1u;
            err |= s1;
            if (t == 20 || t == 199)
                STEP("after %d ms: %u frames; VFE %08x %08x pp %08x; ISPIF %08x %08x; decoder %08x, packets %u; PHY %08x %08x",
                     t * 10, frames, s0, err, rd(VFE(0x268)), rd(ISPIF(0x21c)), rd(ISPIF(0x2d0)), rd(CSID(0x68)),
                     rd(CSID(0x90)), rd(PHY(0x18c)), rd(PHY(0x190)));
            IOSleep(10);
        }
        for (int i = 0; i < 2; i++) {
            flush_dcache((uint32_t)(uintptr_t)va[i], CAP_BYTES, 0);
            uint32_t same = 0, sum = 0, cb = 0, cr = 0;
            for (uint32_t k = 0; k < CAP_BYTES; k += 64) {
                same += va[i][k] == 0x5a;
                sum += va[i][k + 1];
                cb += va[i][k];
                cr += va[i][k + 2];
            }
            STEP("buffer %d: %u of %u samples untouched, mean Y %u Cb %u Cr %u", i, same,
                 CAP_BYTES / 64u, sum / (CAP_BYTES / 64u), cb / (CAP_BYTES / 64u), cr / (CAP_BYTES / 64u));
        }
        cap_show(va[0]);
    }
    wr(ISPIF(0x248), 0xfffffcffu);        /* stop at the frame's end */
    IOSleep(80);
    wr(VFE(0x6c), 0);
    wr(VFE(0x4c), 1);
    IOSleep(40);
    cap_power(0);
    STEP("camera blocks off");
}
