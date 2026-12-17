/*
 * surnia's backlight: a ROHM BD65B60 white-LED driver at I2C address 0x64 on
 * BLSP1 QUP1 (stock DT i2c@78b5000/bd65b60@64). The bootloader switches it
 * on and leaves it lit; this turns it off and on with the display
 * (IOMobileFramebuffer RequestPowerChange, fb.c).
 *
 * Registers, one byte each, written as <register, value> (as Motorola's
 * leds-bd65b60.c drives it): PON (0x0E) bit 0 runs the LED driver; ILED
 * (0x05) is the brightness, 0..255. ILED 0 is still 1/256 of full current,
 * so off is ILED 0 then PON 0, and on is PON 1 then the brightness.
 *
 * iOS sets the brightness through this driver's registry entry (fb.c): the
 * HID event system's display code (IOKit's IOHIDDisplay) finds the service
 * that has backlight-control, reads IODisplayParameters' brightness
 * min/max/value, and writes setProperties({brightness, FadePeriod}). The
 * lock button blanks the screen by scaling that brightness to 0. The level
 * is ILED itself (0..255); 0 turns the driver off.
 *
 * Until iOS sets one, the level is the bootloader's, read back from ILED
 * (255, the stock driver's default, if that read fails or reads 0).
 *
 * TODO(backlight): FadePeriod is not followed; each level is set at once
 * (the HID code already steps fades in small increments).
 * TODO(display power): the panel itself keeps scanning out while the
 * backlight is off; DSI sleep-in (0x10) and display-off (0x28) would save
 * its power too.
 */
#include "iomap.h"
#include "kern.h"
#include "msmfb.h"
#include "qup.h"
#include "soc.h"

#define LOG(fmt, ...) IOLog("msmbl: " fmt "\n", ##__VA_ARGS__)

#define BD_ILED 0x05u
#define BD_PON  0x0Eu

static struct qup bus = { "QUP1", BLSP1_QUP1_BASE, GCC_BLSP1_QUP1_I2C_CMD_RCGR, GCC_BLSP1_QUP1_I2C_CBCR, 0, 0 };
static int ready;          /* 1: bus up, 0: not tried, -1: failed */
static uint8_t level;      /* brightness while the display is on (nonzero) */
static uint8_t lit;        /* what ILED/PON hold now: 0 = off */
static int display_on = 1; /* the bootloader leaves it on */
static uint32_t changes;   /* brightness writes, for log pacing */

static int bd_write(uint8_t reg, uint8_t v)
{
    const uint8_t w[2] = { reg, v };
    return qup_xfer(&bus, SURNIA_BL_I2C_ADDR, w, 2, 0, 0);
}

static int bl_open(void)
{
    if (ready)
        return ready > 0 ? 0 : -1;
    ready = -1;
    /* SDA/SCL: function 3, 2 mA, no pull (stock pmx_i2c_1 active) */
    msm_writel(SURNIA_BL_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_BL_SDA_GPIO));
    msm_writel(SURNIA_BL_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_BL_SCL_GPIO));
    if (qup_open(&bus))
        return -1;
    uint8_t reg = BD_ILED, v = 0;
    int rc = qup_xfer(&bus, SURNIA_BL_I2C_ADDR, &reg, 1, 0, 0);
    if (!rc)
        rc = qup_xfer(&bus, SURNIA_BL_I2C_ADDR, 0, 0, &v, 1);
    level = lit = (!rc && v) ? v : 255u;
    if (rc)
        LOG("BD65B60: brightness not readable; using %u", level);
    else
        LOG("BD65B60: brightness %u (set by the bootloader)", v);
    ready = 1;
    return 0;
}

/* ILED and PON to v: 0 is off (ILED 0 is still 1/256 of full current). */
static void bl_set(uint8_t v)
{
    if (v == lit)
        return;
    int rc;
    if (!v) {
        rc = bd_write(BD_ILED, 0);
        if (!rc)
            rc = bd_write(BD_PON, 0);
    } else {
        rc = lit ? 0 : bd_write(BD_PON, 1);
        if (!rc)
            rc = bd_write(BD_ILED, v);
    }
    if (rc) {
        LOG("BD65B60: setting %u failed", v);
        return;
    }
    if (!lit || !v || changes++ < 16)
        LOG("backlight %u%s", v, v ? "" : " (off)");
    lit = v;
}

void bl_power(int on)
{
    if (bl_open())
        return;
    display_on = on;
    bl_set(on ? level : 0);
}

int bl_brightness(uint32_t v)
{
    if (bl_open())
        return -1;
    if (v > BL_MAX)
        v = BL_MAX;
    if (v)
        level = (uint8_t)v;
    /* 0 is the screen blanked (lock button, dim to off); otherwise it shows
     * once the display is on */
    bl_set(display_on || !v ? (uint8_t)v : 0);
    return 0;
}

uint32_t bl_level(void)
{
    return bl_open() ? 0 : lit;
}
