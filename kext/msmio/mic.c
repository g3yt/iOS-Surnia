/*
 * The microphone: main mic -> PM8916 ADC1 -> PDM -> digital codec -> the
 * tertiary MI2S port -> LPAIF write DMA -> the ring iOS reads as the
 * "Codec" device's input stream (kext/msmaudio, whose slot is full: it calls
 * mic_hook when sound I/O starts and stops).
 *
 * The capture DMA runs from the same crystal as the playback DMA and is
 * started right after it, both at the start of rings of one length, so the
 * device's one clock (audio.c) is right for both.
 *
 * Wiring: "AMIC1" on "MIC BIAS External1" (Linux's msm8916-motorola-surnia.dts
 * and the stock device tree). Order of the analog steps: Motorola's
 * msm8x16-wcd.c. The microphone is powered only while sound I/O runs.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "../msmaudio/msmaudio.h"

#define LOG(fmt, ...) IOLog("msmmic: " fmt "\n", ##__VA_ARGS__)

#define RING_BYTES   0x10000u           /* audio.c's RING_BYTES */
#define ADC_GAIN     7u                 /* 0..8; stock Android's for this microphone */
/* iOS asks for 8 dB when it records, and then the digital gain is +5 dB. With 3 dB less in
 * the ADC and -10 dB here speech was recorded at -40 dB, 18 dB too low (2026-12-23). */
#define IOS_LESS_DB  3

static volatile uint32_t *gcc, *lpaif, *cdc;
static volatile int16_t *ring;
static void *lock;
static volatile uint32_t want;          /* I/O is running */
static uint32_t errors, starts;
static int port_ok;

#define R(base, off) ((base)[(off) / 4u])
static void bits(uint32_t off, uint32_t mask, uint32_t v) { R(cdc, off) = (R(cdc, off) & ~mask) | v; }

static void abits(uint16_t addr, uint8_t mask, uint8_t v)
{
    uint8_t was = 0;
    if (spmi_read(PM8916_SID_1, addr, &was) || spmi_write(PM8916_SID_1, addr, (uint8_t)((was & ~mask) | v)))
        if (errors++ < 4)
            LOG("PMIC register %04x failed", addr);
}

/* ---- LPAIF ---- */
#define I2S_TER      0x3000u            /* control of port 2, "tertiary" */
#define I2S_MICEN    (1u << 8)
#define I2S_MIC_SD0  (1u << 4)          /* stereo, 16-bit, own frame sync: 0 */
#define WRDMA        0xB000u            /* CTL, BASE +4, BUFF +8, CURR +0xc, PER +0x10 */
#define WRDMA_CFG    ((1u << 12) | (1u << 11) | (3u << 4) | (7u << 1))     /* as playback's, from port 2 */

static int wait_clear(volatile uint32_t *r, uint32_t mask)
{
    for (int i = 0; i < 1000; i++) {
        if (!(*r & mask))
            return 0;
        IODelay(10);
    }
    return -1;
}

/* The port's bit clock: XO * 2/25 = 1.536 MHz, exactly the playback port's. */
static int port_clock(void)
{
    volatile uint32_t *r = &R(gcc, 0x6c);       /* ultaudio_lpaif_sec_i2s_clk_src */
    r[2] = 2u;
    r[3] = ~23u & 0xffu;
    r[4] = ~25u & 0xffu;
    r[1] = 1u | 2u << 12;
    r[0] |= 1u;
    if (wait_clear(r, 1u))
        return -1;
    R(gcc, 0x80) |= 1u;
    return wait_clear(&R(gcc, 0x80), 1u << 31);
}

/* iOS's volume moves the digital gain, kept within -12..+20 dB: iOS sets the minimum when it
 * does not record, and that must not make a working microphone look dead. */
static void volume(void)
{
    int db = (int)mic_volume - (int)MIC_VOLUME_0DB - IOS_LESS_DB;
    db = db < -12 ? -12 : db > 20 ? 20 : db;
    R(cdc, 0x284) = (uint32_t)db & 0xffu;
    R(cdc, 0x2a4) = (uint32_t)db & 0xffu;
}

/* The digital half: both decimators from ADC1, so left = right. */
static void digital(int on)
{
    if (!on) {
        bits(0x288, 1u, 1u);
        bits(0x2a8, 1u, 1u);
        bits(0x018, 3u, 0);
        bits(0x004, 3u, 3u);                    /* decimators through reset */
        bits(0x004, 3u, 0);
        bits(0x010, 0x10u, 0);
        return;
    }
    bits(0x010, 0x27u, 0x20u | 3u);             /* CLK_TX_I2S_CTL: 16-bit, 48 kHz */
    bits(0x010, 0x10u, 0x10u);                  /*   and its clock */
    bits(0x1a0, 0x3fu, 1u | 1u << 3);           /* CONN_TX_B1: decimators 1 and 2 from ADC1 */
    for (uint32_t t = 0; t <= 0x20u; t += 0x20u) {
        bits(0x288 + t, 1u, 1u);                /* muted until the analog half has settled */
        bits(0x28c + t, 0x39u, 0x20u);          /* analog mic, high-pass on, 150 Hz to settle fast */
    }
    bits(0x018, 3u, 3u);
    volume();                                   /* after the decimators run */
}

static void analog(int on)
{
    if (!on) {
        abits(0xf160, 0x80, 0);                 /* ADC1 */
        abits(0xf04a, 0x10, 0);
        abits(0xf049, 0x20, 0);
        abits(0xf050, 0x03, 0x02);              /* CONN_TX1: zero */
        abits(0xf140, 0x80, 0);                 /* mic bias */
        return;
    }
    abits(0xf141, 0xf8, 4u << 3);               /* MICB_1_VAL: 1.8 V */
    abits(0xf140, 0x40, 0);                     /* MICB_1_EN: external capacitor */
    abits(0xf140, 0x80, 0x80);
    abits(0xf142, 0x60, 0x60);                  /* MICB_1_CTL: precharge, briefly */
    abits(0xf142, 0x60, 0);
    IOSleep(20);
    abits(0xf049, 0x20, 0x20);                  /* ADC clocks */
    abits(0xf04a, 0x10, 0x10);
    IOSleep(10);
    abits(0xf163, 0x20, 0x20);                  /* ADC1 held in its start state */
    abits(0xf050, 0x03, 0);                     /* CONN_TX1: ADC1 */
    IOSleep(1);
    abits(0xf160, 0xf8, 0x80u | ADC_GAIN << 3);
    IOSleep(12);
    abits(0xf163, 0x20, 0);
    IOSleep(1);
}

/* Called by the audio kext, playback's DMA just started (or about to stop). */
static void hook(int on)
{
    if (!port_ok)
        return;
    if (on == MIC_HOOK_VOLUME) {
        volume();
        return;
    }
    if (on) {
        R(lpaif, WRDMA) = 0;
        R(lpaif, WRDMA + 0x4) = MIC_RING_PHYS;
        R(lpaif, WRDMA + 0x8) = RING_BYTES / 4 - 1;
        R(lpaif, WRDMA + 0x10) = 0x1000 / 4 - 1;
        R(lpaif, WRDMA) = WRDMA_CFG;
        R(lpaif, WRDMA) = WRDMA_CFG | 1u;
        R(lpaif, I2S_TER) = I2S_MIC_SD0 | I2S_MICEN;
    } else {
        R(lpaif, I2S_TER) = I2S_MIC_SD0;
        R(lpaif, WRDMA) = WRDMA_CFG;
    }
    lck_mtx_lock(lock);
    want = (uint32_t)on;
    IOLockWakeup(lock, (void *)&want, 0);
    lck_mtx_unlock(lock);
}

/* What the DMA is delivering: is it moving, and is there sound in it? */
static void look(void)
{
    uint32_t p0 = R(lpaif, WRDMA + 0xc);
    IOSleep(100);
    uint32_t p1 = R(lpaif, WRDMA + 0xc);
    int32_t lo[2] = { 32767, 32767 }, hi[2] = { -32768, -32768 };
    uint32_t at = ((p1 - MIC_RING_PHYS) & (RING_BYTES - 1)) / 2;
    for (uint32_t i = 0; i < 4096; i++) {       /* the last 43 ms */
        int32_t v = ring[(at - 4096u + i) & (RING_BYTES / 2 - 1)];
        int c = i & 1;
        if (v < lo[c]) lo[c] = v;
        if (v > hi[c]) hi[c] = v;
    }
    LOG("start %u: gain %d dB asked; DMA at +%x, 100 ms later +%x; left %d..%d, right %d..%d; PMIC errors %u", starts, (int)mic_volume - (int)MIC_VOLUME_0DB, p0 - MIC_RING_PHYS,
        p1 - MIC_RING_PHYS, lo[0], hi[0], lo[1], hi[1], errors);
}

static void mic_thread(void *arg, int wait_result)
{
    int on = 0;
    for (;;) {
        lck_mtx_lock(lock);
        while ((int)want == on)
            IOLockSleep(lock, (void *)&want, THREAD_UNINT);
        on = (int)want;
        lck_mtx_unlock(lock);
        if (!on) {
            /* A short pause between two sounds does not switch the mic off. */
            IOSleep(1000);
            if (want) {
                on = 1;
                continue;
            }
        }
        if (on) {
            starts++;
            digital(1);
            analog(1);
            bits(0x288, 1u, 0);
            bits(0x2a8, 1u, 0);
            if (starts <= 6 && want)
                look();
        } else {
            digital(0);
            analog(0);
            for (uint32_t i = 0; i < RING_BYTES / 2 && !want; i++)
                ring[i] = 0;
        }
    }
}

static void mic_setup(void *arg, int wait_result)
{
    void *md = 0, *map = 0;
    if (mem_size > IOS_HIGH_MAX)        /* the ring's RAM is iOS's then: audio.c gives iOS a silent input */
        return;
    md = IOMemoryDescriptor_withPhysicalAddress(MIC_RING_PHYS, RING_BYTES, kIODirectionInOut);
    map = md ? IOMemoryDescriptor_map(md, 1u | kIOMapWriteCombineCache) : 0;
    ring = map ? (volatile int16_t *)IOMemoryMap_getVirtualAddress(map) : 0;
    lock = IOLockAlloc();
    if (!ring || !lock)
        return;
    for (uint32_t i = 0; i < RING_BYTES / 2; i++)
        ring[i] = 0;
    /* The audio kext runs LPASS's clocks and sets its routing; nothing in LPASS may be
     * touched before that. */
    for (int i = 0; i < 600 && !hw_ready(); i++)
        IOSleep(100);
    if (!hw_ready()) {
        LOG("the sound hardware never came up: no microphone");
        return;
    }
    gcc = (volatile uint32_t *)ml_io_map(GCC_BASE + 0x1c000u, 0x1000u);
    lpaif = (volatile uint32_t *)ml_io_map(0x07708000u, 0x10000u);
    cdc = (volatile uint32_t *)ml_io_map(0x0771c000u, 0x1000u);
    if (!gcc || !lpaif || !cdc)
        return;
    int rc = rpm_ldo(13, 3075000u, 25u, 1);     /* mic bias supply; never switched off here */
    if (rc)
        LOG("L13 was not acknowledged (%d); going on", rc);
    if (port_clock()) {
        LOG("the capture port's clock does not run (%08x %08x)", R(gcc, 0x6c), R(gcc, 0x80));
        return;
    }
    void *th;
    if (kernel_thread_start(mic_thread, 0, &th))
        return;
    thread_deallocate(th);
    port_ok = 1;
    __asm__ volatile("dmb ish" ::: "memory");
    mic_hook = hook;                            /* from the next start of sound I/O */
    LOG("ready");
}

void mic_start(void)
{
    void *th;
    if (kernel_thread_start(mic_setup, 0, &th) == 0)
        thread_deallocate(th);
}
