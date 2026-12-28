/* The third kext (org.surnia.driver.MSMIO): sensors and vibrator. */
#ifndef MSMIO_H
#define MSMIO_H

#include <stdint.h>

#define MSMIO_BUNDLE_ID "org.surnia.driver.MSMIO"

/* linked by address from the display kext (kext/msmfb) */
int spmi_read(uint8_t sid, uint16_t addr, uint8_t *val);
int spmi_write(uint8_t sid, uint16_t addr, uint8_t val);
uint32_t msm_readl(uint32_t phys);
void msm_writel(uint32_t v, uint32_t phys);
int rpm_ldo(unsigned ldo, uint32_t uv, uint32_t ma, int on);

/* ---- hub.c: the sensor hub's thread ---- */
enum { SENS_ACCEL = 1, SENS_ALS = 2, SENS_PROX = 3 };
/* A sensor's report interval in microseconds, 0 = off. From any thread. */
void hub_set_interval(int kind, uint32_t us);
void hub_start(void);

/* ---- sens.c: the IOHIDEventService devices (MSMSensor) ---- */
void sens_meta_init(void);
void sens_meta_fini(void);
void sens_accel(const int32_t xyz[3]);      /* g, 16.16 */
void sens_lux(uint32_t lux);
void sens_prox(int near);
/* A number in the sensor's registry entry, for looking at from outside. */
void sens_note(int kind, const char *key, uint32_t v);

/* ---- mic.c: the microphone's DMA and codec path ---- */
void mic_start(void);

/* ---- jack.c: headphones ---- */
void jack_start(void);
extern volatile uint32_t jack_hub;          /* the sensor hub's headset state (hub.c writes it) */

/* linked by address from the audio kext: text into ramoops */
void gpu_ramlog(const char *s);

/* ---- cam.c, camsvc.c: the cameras (AppleH2CamIn) ---- */
void cam_meta_init(void);
void cam_meta_fini(void);

/* ---- show.c: a game's picture on the display without a copy ---- */
void show_init(void);

/* ---- modem.c: talks to the modem, if the shim started it ---- */
void modem_go(void);

/* ---- rtc.c: the clock iOS's platform expert waits for (MSMRTC) ---- */
void rtc_start(void *provider);
void rtc_meta_init(void);
void rtc_meta_fini(void);

/* ---- cpufast.c: 1.2 GHz while the chip is cool (boot-arg cpumax=1209) ---- */
void cpufast_start(void);

/* ---- lvl.c: miscounted locks the kernel put right ---- */
void lvl_start(void);

/* ---- snaptest.c: test images only (make SNAPTEST=1) ---- */
void snaptest_start(void);

/* ---- vib.c: the vibrator (MSMVibrator) ---- */
void vib_meta_init(void);
void vib_meta_fini(void);

#endif
