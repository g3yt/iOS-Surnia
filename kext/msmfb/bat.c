/*
 * Battery status for iOS: an IOPMPowerSource fed from surnia's MAX17050
 * fuel gauge and FAN54046 charger (both on BLSP1 QUP4, soc.h).
 *
 * SpringBoard matches IOPMPowerSource and reads CurrentCapacity /
 * MaxCapacity (here percent / 100, as Apple's iPhone charger reports them),
 * IsCharging, ExternalConnected and FullyCharged; updateStatus() copies the
 * changed values into the registry and sends the battery-changed message.
 * The kernel's own IOPMPowerSource class is used unchanged.
 *
 * Gauge (Motorola max17042_battery.c): RepSOC 0x06 (high byte %,
 * rounded up), VCELL 0x09 (x 625/8 uV), Current 0x0A (signed, 1.5625 uV /
 * 10 mOhm = 156.25 uA, positive = charging), DevName 0x21. Charger
 * (fan5404x-charger.c): CONTROL0 0x00 (STAT[5:4]: 0 ready, 1 charging,
 * 2 done, 3 fault; FAULT[2:0]), OREG 0x02 (target [7:2]: 3.5 V + 20 mV
 * steps), MONITOR0 0x10 (bit 1 VBUS valid).
 *
 * AtCriticalLevel is never set: SpringBoard shuts the phone down on it.
 *
 * Charger: the FAN54046 has a 32 s watchdog (T32). Without a TMR_RST
 * write (CONTROL0 bit 7) in time it goes back to its reset defaults, OREG
 * 3.54 V, and stops charging a ~4.1 V battery (battery run 1). Android's
 * driver turns T32 off and sets its own values. This keeps the watchdog
 * on, resets it every poll, and keeps the bootloader's settings: CONTROL1,
 * OREG, IBAT and VBUS_CONTROL are saved at start and written back whenever
 * OREG no longer reads the saved value. Never invented values; OREG is
 * capped at 4.20 V (code 35), and IBAT's bit 7 (reset all) is cleared.
 */
#include "iomap.h"
#include "kern.h"
#include "msmfb.h"
#include "qup.h"
#include "soc.h"

#define LOG(fmt, ...) IOLog("msmbat: " fmt "\n", ##__VA_ARGS__)

static struct qup bus = { "QUP4", BLSP1_QUP4_BASE, GCC_BLSP1_QUP4_I2C_CMD_RCGR, GCC_BLSP1_QUP4_I2C_CBCR, 0, 0, 0 };

static int rd(uint8_t addr, uint8_t reg, uint8_t *v, unsigned n)
{
    return qup_xfer(&bus, addr, &reg, 1, 0, 0) || qup_xfer(&bus, addr, 0, 0, v, n) ? -1 : 0;
}

#define OREG_MAX (35u << 2)   /* 3.5 V + 35 x 20 mV = 4.20 V */

static int wr(uint8_t reg, uint8_t v)
{
    const uint8_t w[2] = { reg, v };
    return qup_xfer(&bus, SURNIA_CHG_I2C_ADDR, w, 2, 0, 0);
}

static int fg16(uint8_t reg)   /* -1 on failure, else the 16-bit value */
{
    uint8_t b[2];
    return rd(SURNIA_FG_I2C_ADDR, reg, b, 2) ? -1 : b[0] | b[1] << 8;
}

static void bat_thread(void *provider, int wait_result)
{
    msm_writel(SURNIA_BAT_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_BAT_SDA_GPIO));
    msm_writel(SURNIA_BAT_I2C_FUNC << 2, TLMM_GPIO_CFG(SURNIA_BAT_SCL_GPIO));
    int id = qup_open(&bus) ? -1 : fg16(0x21);
    void *ps = id < 0 ? 0 : IOPMPowerSource_alloc(IOPMPowerSource_gMetaClass);
    LOG("gauge %x", id);
    if (!ps || !IOPMPowerSource_init(ps) || !IOService_attach(ps, provider))
        return;
    IOPMPowerSource_setMaxCapacity(ps, 100);
    IOPMPowerSource_setBatteryInstalled(ps, 1);
    IOPMPowerSource_setExternalChargeCapable(ps, 1);
    uint8_t keep[6];   /* the bootloader's CONTROL0..VBUS_CONTROL; [0] unused */
    int saved = !rd(SURNIA_CHG_I2C_ADDR, 0x00, keep, 6);
    if (saved && (keep[2] & 0xFCu) > OREG_MAX)
        keep[2] = (uint8_t)(OREG_MAX | (keep[2] & 3u));
    keep[4] &= 0x7Fu;
    LOG("charger %d: %02x %02x %02x %02x %02x", saved, keep[1], keep[2], keep[3], keep[4], keep[5]);
    uint32_t last = ~0u;
    unsigned restores = 0;
    for (int registered = 0, n = 0;; n++) {
        if (n == 12)
            smp_report();
        int soc = fg16(0x06), mv = fg16(0x09), cur = fg16(0x0A);
        uint8_t c[3] = { 0, 0, 0 }, mon = 0;
        int chg = rd(SURNIA_CHG_I2C_ADDR, 0x00, c, 3) | rd(SURNIA_CHG_I2C_ADDR, 0x10, &mon, 1);
        if (!chg) {
            wr(0x00, (uint8_t)(0x80u | (c[0] & 0x40u)));   /* TMR_RST, EN_STAT kept */
            if (saved && c[2] != keep[2]) {
                int e = wr(0x01, keep[1]) | wr(0x04, keep[4]) | wr(0x05, keep[5]) | wr(0x02, keep[2]);
                if (restores++ < 4)
                    LOG("charger reset (OREG %02x): restored, %d", c[2], e);
            }
        }
        if (soc >= 0 && mv >= 0 && cur >= 0) {
            unsigned pct = (soc >> 8) + ((soc & 0xFF) != 0);
            int ma = (int16_t)cur * 625 / 4000;   /* 156.25 uA steps */
            unsigned st = (c[0] >> 4) & 3u;
            int ext = chg ? ma > 0 : (mon >> 1) & 1;
            int charging = chg ? ma > 0 : st == 1;
            pct = pct > 100 ? 100 : pct;
            IOPMPowerSource_setCurrentCapacity(ps, pct);
            IOPMPowerSource_setExternalConnected(ps, ext);
            IOPMPowerSource_setIsCharging(ps, charging);
            IOPMPowerSource_setVoltage(ps, (unsigned)mv * 5 / 64);
            IOPMPowerSource_setAmperage(ps, ma);
            IORegistryEntry_setPropertyBool(ps, "FullyCharged", !chg && st == 2);
            uint32_t key = pct | (uint32_t)ext << 8 | (uint32_t)charging << 9 | (uint32_t)c[0] << 16;
            if (key != last)
                LOG("%u%% %umV %dmA chg %d %02x %02x %02x", pct, (unsigned)mv * 5 / 64, ma, chg, c[0], c[2], mon);
            last = key;
            IOPMPowerSource_updateStatus(ps);
            if (!registered++)
                IOService_registerService(ps, 0);
        }
        IOSleep(5000);
    }
}

void bat_start(void *provider)
{
    void *thread = 0;
    if (kernel_thread_start(bat_thread, provider, &thread) == 0)
        thread_deallocate(thread);
}
