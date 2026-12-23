/*
 * Headphones. On this board (Styx, board-id 0x46/0x8300) the sensor hub
 * watches the jack: the FSA8500 switch other Motorolas have is disabled in
 * its device tree.
 *
 * While something is plugged in, the PM8916's headphone amplifiers play the
 * same stream (left on RX1, right on RX2) and the speaker's is off. iOS is
 * told (audio_jack), so it keeps a volume of its own for them; audio.c sets
 * that level on the speaker's path and it is copied here.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "hubcore.h"
#include "../msmaudio/msmaudio.h"

#define LOG(fmt, ...) IOLog("msmjack: " fmt "\n", ##__VA_ARGS__)

volatile uint32_t jack_hub;

static volatile uint32_t *cdc;
static uint32_t errors;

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

static void jack_thread(void *arg, int wait_result)
{
    for (int i = 0; i < 600 && !hw_ready(); i++)
        IOSleep(100);
    cdc = (volatile uint32_t *)ml_io_map(0x0771c000u, 0x1000u);
    if (!hw_ready() || !cdc)
        return;
    for (int in = 0;;) {
        IOSleep(in ? 100 : 300);
        int want = (jack_hub & HUB_HS_DETECTED) != 0;
        if (want != in) {
            in = want;
            headphones(in);
            audio_jack(in);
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
