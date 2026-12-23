/* Device-side services: timer, SPMI/PMIC, keys, reboot. */
#ifndef SURNIA_HW_H
#define SURNIA_HW_H

#include <stdint.h>

/* ---- timer (ARM generic timer, virtual counter; 19.2 MHz on msm8916) ---- */
void timer_init(void);
uint32_t timer_freq(void);
uint64_t timer_us(void);
void udelay(uint32_t us);
void mdelay(uint32_t ms);

/* ---- TrustZone's firmware loader service (wcnss.c) ---- */
uint32_t pil_call(uint32_t cmd, uint32_t arginfo, uint32_t a, uint32_t b, uint32_t c);

/* ---- SPMI PMIC arbiter v2 ---- */
#define SPMI_OK            0
#define SPMI_ENOAPID      (-1)   /* peripheral not mapped to any channel */
#define SPMI_ETIMEOUT     (-2)
#define SPMI_EDENIED      (-3)
#define SPMI_EFAILURE     (-4)
#define SPMI_EDROPPED     (-5)
#define SPMI_ENOTOWNER    (-6)   /* apps EE does not own the peripheral */
#define SPMI_EBLOCKED     (-7)   /* write not on the shim's whitelist */

int spmi_read(uint8_t sid, uint16_t addr, uint8_t *val);
int spmi_write(uint8_t sid, uint16_t addr, uint8_t val);
const char *spmi_strerror(int rc);

/* ---- PM8916 ---- */
int pmic_update(uint8_t sid, uint16_t addr, uint8_t mask, uint8_t val);
int pmic_vibrate(uint32_t ms);
int pmic_set_ps_hold_type(uint8_t type);
struct pon_s2 { uint8_t s1, s2, type, en; };
int pmic_kpdpwr_reset_read(struct pon_s2 *c);
/* Holding Power for s1 + s2 makes the PMIC reset the phone with `type`. */
int pmic_kpdpwr_reset_config(uint8_t s1_idx, uint8_t s2_idx, uint8_t type);

/* ---- keys ---- */
#define KEY_VOL_UP   (1u << 0)
#define KEY_VOL_DOWN (1u << 1)
#define KEY_POWER    (1u << 2)
/* Bitmask of pressed keys; *pmic_ok is 0 if the PMIC keys could not be read. */
uint32_t keys_read(int *pmic_ok);

/* ---- watchdog / reboot ---- */
uint32_t wdt_disable(void);              /* returns WDT_EN as found */
/* Arm the APSS watchdog to bite after seconds (clamped to APSS_WDT_MAX_S); returns the value used. */
uint32_t wdt_arm(uint32_t seconds);
/* Disable the GIC distributor and CPU interface, mask every interrupt. */
void gic_quiesce(void);
void soc_arm_restart_reason(uint32_t reason);
__attribute__((noreturn)) void soc_reboot(uint32_t reason);

#endif
