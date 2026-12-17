/* PM8916 functions, keys, watchdog and reboot (device only). */
#include "hw.h"
#include "io.h"
#include "soc.h"

int pmic_update(uint8_t sid, uint16_t addr, uint8_t mask, uint8_t val)
{
    uint8_t cur;
    int rc = spmi_read(sid, addr, &cur);
    if (rc)
        return rc;
    return spmi_write(sid, addr, (uint8_t)((cur & ~mask) | (val & mask)));
}

/*
 * The PMIC vibrator is the only output that works before (or without) the
 * display, so the shim uses it to say "I am running". 2.5 V is inside the
 * driver's 1.2-3.1 V range (pm8xxx-vibrator.c, pm8916_regs).
 */
int pmic_vibrate(uint32_t ms)
{
    int rc = pmic_update(PM8916_SID_1, VIB_DRV, 0x1F, 25);
    if (rc)
        return rc;
    rc = pmic_update(PM8916_SID_1, VIB_EN, 0x80, 0x80);
    if (rc)
        return rc;
    mdelay(ms);
    return pmic_update(PM8916_SID_1, VIB_EN, 0x80, 0x00);
}

/* Same sequence as pm8941-pwrkey's reboot notifier. */
int pmic_set_ps_hold_type(uint8_t type)
{
    int rc = pmic_update(PM8916_SID_0, PON_PS_HOLD_RST_CTL2, PON_PS_HOLD_ENABLE, 0);
    if (rc)
        return rc;
    /* 10 sleep-clock cycles with margin (qcom-pon / qpnp-power-on). */
    udelay(500);
    rc = pmic_update(PM8916_SID_0, PON_PS_HOLD_RST_CTL, PON_PS_HOLD_TYPE_MASK, type);
    if (rc)
        return rc;
    return pmic_update(PM8916_SID_0, PON_PS_HOLD_RST_CTL2, PON_PS_HOLD_ENABLE, PON_PS_HOLD_ENABLE);
}

int pmic_kpdpwr_reset_read(struct pon_s2 *c)
{
    int rc = spmi_read(PM8916_SID_0, PON_KPDPWR_S1_TIMER, &c->s1);
    if (!rc)
        rc = spmi_read(PM8916_SID_0, PON_KPDPWR_S2_TIMER, &c->s2);
    if (!rc)
        rc = spmi_read(PM8916_SID_0, PON_KPDPWR_S2_CNTL, &c->type);
    if (!rc)
        rc = spmi_read(PM8916_SID_0, PON_KPDPWR_S2_CNTL2, &c->en);
    return rc;
}

int pmic_kpdpwr_reset_config(uint8_t s1_idx, uint8_t s2_idx, uint8_t type)
{
    /* Same order as qpnp_config_reset: disable, wait, program, enable. */
    int rc = pmic_update(PM8916_SID_0, PON_KPDPWR_S2_CNTL2, PON_S2_ENABLE, 0);
    if (rc)
        return rc;
    udelay(500);
    rc = pmic_update(PM8916_SID_0, PON_KPDPWR_S1_TIMER, 0x0Fu, s1_idx);
    if (!rc)
        rc = pmic_update(PM8916_SID_0, PON_KPDPWR_S2_TIMER, 0x07u, s2_idx);
    if (!rc)
        rc = pmic_update(PM8916_SID_0, PON_KPDPWR_S2_CNTL, 0x0Fu, type);
    if (rc)
        return rc;
    return pmic_update(PM8916_SID_0, PON_KPDPWR_S2_CNTL2, PON_S2_ENABLE, PON_S2_ENABLE);
}

uint32_t keys_read(int *pmic_ok)
{
    uint32_t keys = 0;
    uint8_t sts = 0;

    /* Volume Up: TLMM GPIO 107, active low with a pull-up. */
    if (!(readl(TLMM_GPIO_IN_OUT(SURNIA_GPIO_VOL_UP)) & 1u))
        keys |= KEY_VOL_UP;

    int rc = spmi_read(PM8916_SID_0, PON_RT_STS, &sts);
    if (pmic_ok)
        *pmic_ok = rc == SPMI_OK;
    if (rc == SPMI_OK) {
        if (sts & PON_RESIN_N_SET)
            keys |= KEY_VOL_DOWN;
        if (sts & PON_KPDPWR_N_SET)
            keys |= KEY_POWER;
    }
    return keys;
}

uint32_t wdt_disable(void)
{
    uint32_t en = readl(APSS_WDT_EN);
    if (en & 1u) {
        writel(1, APSS_WDT_RST);   /* pet first, then stop it */
        writel(0, APSS_WDT_EN);
    }
    return en;
}

void soc_arm_restart_reason(uint32_t reason)
{
    writel(reason, MSM_RESTART_REASON);
}

void soc_reboot(uint32_t reason)
{
    /*
     * LK (check_reboot_mode) reads the IMEM cookie and clears it. A warm
     * reset keeps both IMEM and DRAM, so the next boot sees the cookie
     * and the persistent log. If the PMIC cannot be configured, PS_HOLD is
     * dropped anyway and the PMIC does whatever it was set up to do.
     */
    soc_arm_restart_reason(reason);
    pmic_set_ps_hold_type(PON_PS_HOLD_WARM_RESET);
    writel(0, MSM_PSHOLD);
    for (;;)
        __asm__ volatile("wfi");
}

uint32_t wdt_arm(uint32_t seconds)
{
    if (seconds > APSS_WDT_MAX_S)
        seconds = APSS_WDT_MAX_S;
    uint32_t ticks = seconds * APSS_WDT_HZ;
    writel(0, APSS_WDT_EN);
    writel(1, APSS_WDT_RST);
    writel(ticks, APSS_WDT_BARK_TIME);
    writel(ticks, APSS_WDT_BITE_TIME);
    writel(1, APSS_WDT_EN);
    return seconds;
}

void gic_quiesce(void)
{
    writel(0, GICC_BASE + GICC_CTLR);
    uint32_t lines = (readl(GICD_BASE + GICD_TYPER) & 0x1Fu) + 1u;
    for (uint32_t n = 0; n < lines; n++)
        writel(0xFFFFFFFFu, GICD_BASE + GICD_ICENABLER(n));
    writel(0, GICD_BASE + GICD_CTLR);
}
