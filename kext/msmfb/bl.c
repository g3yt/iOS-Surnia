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
 * The brightness restored is the one the bootloader set, read back from
 * ILED the first time; 255 (full, the stock driver's default) if that
 * read fails or reads 0.
 *
 * TODO(backlight): iOS's brightness setting (AppleARMBacklight's
 * IODisplay parameters) does not reach ILED yet; the next step is a
 * service iOS's display brightness code finds (/backlight is disabled in
 * the device tree, xnu_prep.c) that maps its level onto ILED.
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
static uint8_t level;      /* brightness to restore */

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
    level = (!rc && v) ? v : 255u;
    if (rc)
        LOG("BD65B60: brightness not readable; will restore %u", level);
    else
        LOG("BD65B60: brightness %u (set by the bootloader)", v);
    ready = 1;
    return 0;
}

void bl_power(int on)
{
    if (bl_open())
        return;
    int rc;
    if (on) {
        rc = bd_write(BD_PON, 1);
        if (!rc)
            rc = bd_write(BD_ILED, level);
    } else {
        rc = bd_write(BD_ILED, 0);
        if (!rc)
            rc = bd_write(BD_PON, 0);
    }
    if (rc)
        LOG("BD65B60: switching %s failed", on ? "on" : "off");
    else
        LOG("backlight %s", on ? "on" : "off");
}
