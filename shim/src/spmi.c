/*
 * SPMI PMIC arbiter v2 (msm8916), apps execution environment 0.
 * Follows drivers/spmi/spmi-pmic-arb.c (v2 ops): the APID map lives at
 * core + 0x800 + 4*apid as (sid << 8 | periph) << 8, ownership at
 * cnfg + 0x700 + 4*apid, and each channel at 0x1000*ee + 0x8000*apid in
 * the "chnls" (write) and "obsrvr" (read) regions.
 *
 * Writes are restricted to a whitelist: this code runs blind on a phone
 * with no recovery console, and a stray PMIC write can change a
 * regulator voltage. The LDO entries are for the kernel's SD card
 * driver (L11/L12, kext/msmfb/sdhc.c) and touchscreen driver (L16,
 * kext/msmfb/ts.c), which check the regulator type and the value before
 * writing; the shim itself never writes them. The audio codec's two
 * peripherals are allowed whole (write_periphs).
 */
#include "hw.h"
#include "io.h"
#include "soc.h"

/* The kext (-DSPMI_LOCKED) has several threads on the arbiter: the SD card
 * and touchscreen bring-up threads ran together in run 65 and each read
 * another peripheral's TYPE/SUBTYPE (L11 "00/04", L16 "21/21") through the
 * unguarded APID cache. There every access takes the kext's SPMI lock
 * (kext/msmfb/iomap.c). The shim runs on one CPU with no threads. */
#ifdef SPMI_LOCKED
void spmi_lock(void);
void spmi_unlock(void);
#else
static inline void spmi_lock(void) {}
static inline void spmi_unlock(void) {}
#endif

#define ARB_CMD     0x00u
#define ARB_STATUS  0x08u
#define ARB_WDATA0  0x10u
#define ARB_RDATA0  0x18u

#define ARB_OP_EXT_WRITEL 0u
#define ARB_OP_EXT_READL  1u

#define ARB_STATUS_DONE    (1u << 0)
#define ARB_STATUS_FAILURE (1u << 1)
#define ARB_STATUS_DENIED  (1u << 2)
#define ARB_STATUS_DROPPED (1u << 3)

static const struct {
    uint8_t sid;
    uint16_t addr;
} write_whitelist[] = {
    { PM8916_SID_0, PON_PS_HOLD_RST_CTL },
    { PM8916_SID_0, PON_PS_HOLD_RST_CTL2 },
    { PM8916_SID_0, PON_KPDPWR_S1_TIMER },
    { PM8916_SID_0, PON_KPDPWR_S2_TIMER },
    { PM8916_SID_0, PON_KPDPWR_S2_CNTL },
    { PM8916_SID_0, PON_KPDPWR_S2_CNTL2 },
    { PM8916_SID_1, VIB_DRV },
    { PM8916_SID_1, VIB_EN },
    { PM8916_SID_1, PM8916_L11_BASE + SPMI_REG_VOLTAGE_SET },
    { PM8916_SID_1, PM8916_L11_BASE + SPMI_REG_ENABLE },
    { PM8916_SID_1, PM8916_L12_BASE + SPMI_REG_VOLTAGE_SET },
    { PM8916_SID_1, PM8916_L12_BASE + SPMI_REG_ENABLE },
    { PM8916_SID_1, PM8916_L16_BASE + SPMI_REG_VOLTAGE_SET },
    { PM8916_SID_1, PM8916_L16_BASE + SPMI_REG_ENABLE },
};

#define APID_CACHE 8
static struct {
    uint16_t ppid;
    uint16_t apid;
    uint8_t owner;
    uint8_t valid;
} cache[APID_CACHE];

static int find_apid(uint8_t sid, uint8_t periph, uint32_t *apid, uint32_t *owner)
{
    uint16_t ppid = (uint16_t)((sid << 8) | periph);

    for (int i = 0; i < APID_CACHE; i++)
        if (cache[i].valid && cache[i].ppid == ppid) {
            *apid = cache[i].apid;
            *owner = cache[i].owner;
            return 0;
        }

    for (uint32_t n = 0; 0x800u + 4u * n < SPMI_CORE_SIZE; n++) {
        uint32_t v = readl(SPMI_CORE + 0x800u + 4u * n);
        if (!v || ((v >> 8) & 0xFFFu) != ppid)
            continue;
        *apid = n;
        *owner = readl(SPMI_CNFG + 0x700u + 4u * n) & 7u;
        for (int i = 0; i < APID_CACHE; i++)
            if (!cache[i].valid) {
                cache[i].ppid = ppid;
                cache[i].apid = (uint16_t)n;
                cache[i].owner = (uint8_t)*owner;
                cache[i].valid = 1;
                break;
            }
        return 0;
    }
    return SPMI_ENOAPID;
}

static int wait_done(uint32_t chan)
{
    for (int i = 0; i < 1000; i++) {
        uint32_t st = readl(chan + ARB_STATUS);
        if (st & ARB_STATUS_DONE) {
            if (st & ARB_STATUS_DENIED)
                return SPMI_EDENIED;
            if (st & ARB_STATUS_FAILURE)
                return SPMI_EFAILURE;
            if (st & ARB_STATUS_DROPPED)
                return SPMI_EDROPPED;
            return SPMI_OK;
        }
        udelay(1);
    }
    return SPMI_ETIMEOUT;
}

static uint32_t chan_offset(uint32_t apid)
{
    return 0x1000u * SPMI_APPS_EE + 0x8000u * apid;
}

static int read_locked(uint8_t sid, uint16_t addr, uint8_t *val)
{
    uint32_t apid, owner;
    int rc = find_apid(sid, (uint8_t)(addr >> 8), &apid, &owner);
    if (rc)
        return rc;

    uint32_t chan = SPMI_OBSRVR + chan_offset(apid);
    writel((ARB_OP_EXT_READL << 27) | ((uint32_t)(addr & 0xFF) << 4) | 0u /* 1 byte */, chan + ARB_CMD);
    rc = wait_done(chan);
    if (rc)
        return rc;
    *val = (uint8_t)readl(chan + ARB_RDATA0);
    return SPMI_OK;
}

/* Whole peripherals writes may go to: the PM8916 audio codec's digital
 * (0xf0xx) and analog (0xf1xx) parts, for the kernel's speaker driver
 * (kext/msmaudio/hw.c). They hold only codec functions, no regulator. */
static const struct {
    uint8_t sid;
    uint8_t periph;
} write_periphs[] = {
    { PM8916_SID_1, 0xF0 },
    { PM8916_SID_1, 0xF1 },
};

static int write_locked(uint8_t sid, uint16_t addr, uint8_t val)
{
    int allowed = 0;
    for (unsigned i = 0; i < sizeof(write_whitelist) / sizeof(write_whitelist[0]); i++)
        if (write_whitelist[i].sid == sid && write_whitelist[i].addr == addr)
            allowed = 1;
    for (unsigned i = 0; i < sizeof(write_periphs) / sizeof(write_periphs[0]); i++)
        if (write_periphs[i].sid == sid && write_periphs[i].periph == (uint8_t)(addr >> 8))
            allowed = 1;
    if (!allowed)
        return SPMI_EBLOCKED;

    uint32_t apid, owner;
    int rc = find_apid(sid, (uint8_t)(addr >> 8), &apid, &owner);
    if (rc)
        return rc;
    if (owner != SPMI_APPS_EE)
        return SPMI_ENOTOWNER;

    uint32_t chan = SPMI_CHNLS + chan_offset(apid);
    writel(val, chan + ARB_WDATA0);
    writel((ARB_OP_EXT_WRITEL << 27) | ((uint32_t)(addr & 0xFF) << 4) | 0u, chan + ARB_CMD);
    return wait_done(chan);
}

int spmi_read(uint8_t sid, uint16_t addr, uint8_t *val)
{
    spmi_lock();
    int rc = read_locked(sid, addr, val);
    spmi_unlock();
    return rc;
}

int spmi_write(uint8_t sid, uint16_t addr, uint8_t val)
{
    spmi_lock();
    int rc = write_locked(sid, addr, val);
    spmi_unlock();
    return rc;
}

const char *spmi_strerror(int rc)
{
    switch (rc) {
    case SPMI_OK: return "ok";
    case SPMI_ENOAPID: return "no channel";
    case SPMI_ETIMEOUT: return "timeout";
    case SPMI_EDENIED: return "denied";
    case SPMI_EFAILURE: return "failure";
    case SPMI_EDROPPED: return "dropped";
    case SPMI_ENOTOWNER: return "not owner";
    case SPMI_EBLOCKED: return "not whitelisted";
    default: return "?";
    }
}
