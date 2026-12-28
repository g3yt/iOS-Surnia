/*
 * 1209.6 MHz (docs/CPU-PLAN.md), only with the boot-arg cpumax=1209.
 *
 * The audio kext's cpu.c leaves both cores at 998.4 MHz with S2 at code 0x40. Here,
 * a little later: S2 up to this chip's own fused voltage for the top speed, 1.275 V,
 * never more; then the cores run from GPLL0 (800 MHz) while their PLL is set to
 * 19.2 MHz * 63. Down is the reverse. What Android moves besides is there already:
 * L3 at its top corner (the GPU driver's vote, repeated here).
 * The memories' timing setting is the same for 998.4 and 1209.6 MHz (0x101 under
 * Android; this chip's fuse does not forbid the L1s' bit), but the boot loader leaves
 * 0x100. It is set once, after the voltage as Motorola's kernel does, and kept.
 * Without Android's voltage tuning (CPR) the voltage stays at the fused value.
 * The chip's sensors next to the cores decide when it goes back to 998.4 MHz.
 */
#include "kern.h"
#include "msmio.h"
#include "tempcore.h"

#define SAW_PHYS    0x0b012000u
#define APCS_PHYS   0x0b011000u
#define A53PLL_PHYS 0x0b016000u
#define TSENS_PHYS  0x004a9000u         /* codes at +0x30, a word for each sensor */
#define FUSES_PHYS  0x0005c000u
#define TCSR_PHYS   0x01946000u         /* memory timing: bit 0 the L1s', bit 8 the L2's */
#define S2_VSET     0x1741u
#define V_998       0x40u               /* 1.1500 V */
#define V_1209      0x4au               /* 1.2750 V, fused */
#define L_998       52u
#define L_1209      63u

int rpm_vote(uint32_t type, uint32_t id, const uint32_t (*kv)[2], unsigned n);

static volatile uint32_t *saw, *apcs, *pll, *tsens, *tcsr;
static struct temp_cal cal;

#define LOG(...) do { char l_[200]; snprintf(l_, sizeof l_, "msmcpu: " __VA_ARGS__); gpu_ramlog(l_); } while (0)

static int volts(uint32_t want)
{
    uint8_t now = 0;
    if (want < V_998 || want > V_1209 || saw[0xfd0 / 4] != 0x30000000u || spmi_read(1, S2_VSET, &now))
        return -1;
    while (now != want) {
        if (now < V_998 || now > V_1209)
            return -1;                                  /* not a value of ours: leave it */
        const uint8_t next = (uint8_t)(now < want ? now + 1 : now - 1);
        saw[0x1c / 4] = (saw[0x1c / 4] & ~0x700ffu) | next;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(200);
        if (spmi_read(1, S2_VSET, &now) || now != next)
            return -1;
    }
    return 0;
}

static int source(uint32_t src)                         /* 4 = GPLL0, 5 = the cores' own PLL */
{
    apcs[0x54 / 4] = (apcs[0x54 / 4] & ~(7u << 8)) | src << 8;
    apcs[0x50 / 4] |= 1u;
    for (int i = 0; i < 500; i++) {
        if (!(apcs[0x50 / 4] & 1u))
            return 0;
        IODelay(1);
    }
    return -1;
}

static int speed(uint32_t l)
{
    if (source(4))
        return -1;
    IODelay(5);
    pll[0] &= ~7u;
    pll[1] = (pll[1] & ~0x3ffu) | l;
    __asm__ volatile("dsb sy" ::: "memory");
    IODelay(5);
    pll[0] |= 2u;                                       /* out of bypass, out of reset, output on */
    IODelay(10);
    pll[0] |= 4u;
    for (int i = 0; !(pll[7] & 1u << 16); i++) {
        if (i == 1000)
            return -1;                                  /* stays at 800 MHz */
        IODelay(1);
    }
    pll[0] |= 1u;
    IODelay(10);
    return source(5);
}

static int hottest(void)
{
    const int a = temp_deg(&cal, 3, tsens[0x30 / 4 + 4]), b = temp_deg(&cal, 4, tsens[0x30 / 4 + 5]);
    return a > b ? a : b;
}

static int timing(void)
{
    if ((tcsr[0] & 0x303u) != 0x101u) {
        tcsr[0] = (tcsr[0] & ~0x303u) | 0x101u;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(10);
    }
    return (tcsr[0] & 0x303u) == 0x101u ? 0 : -1;
}

static int fast(int on)
{
    int rc = 0;
    if (on) {
        if (volts(V_1209) || timing() || speed(L_1209))
            rc = -1;
    }
    if (!on || rc) {
        /* the voltage only goes down once the clock is known to be down */
        if ((pll[1] & 0x3ffu) != L_998 && speed(L_998) && ((apcs[0x54 / 4] >> 8) & 7u) == 5u)
            return -1;
        if (volts(V_998))
            rc = -1;
    }
    return rc;
}

static void fast_thread(void *arg, int wait_result)
{
    uint32_t wait = 4000, high = 60, low, flip = 0;          /* 60: where Motorola's kernel begins to slow down */
    PE_parse_boot_argn("cpuwait", &wait, sizeof wait);
    PE_parse_boot_argn("cpuhot", &high, sizeof high);
    PE_parse_boot_argn("cpuflip", &flip, sizeof flip);  /* a test: up and down all the time */
    if (high > 75u || high < 20u)
        high = 60;
    low = high - 8;
    saw = (volatile uint32_t *)ml_io_map(SAW_PHYS, 0x1000);
    apcs = (volatile uint32_t *)ml_io_map(APCS_PHYS, 0x1000);
    pll = (volatile uint32_t *)ml_io_map(A53PLL_PHYS, 0x1000);
    tsens = (volatile uint32_t *)ml_io_map(TSENS_PHYS, 0x1000);
    volatile uint32_t *fuse = (volatile uint32_t *)ml_io_map(FUSES_PHYS, 0x1000);
    tcsr = (volatile uint32_t *)ml_io_map(TCSR_PHYS, 0x1000);
    if (!saw || !apcs || !pll || !tsens || !fuse || !tcsr)
        return;
    IOSleep(wait);
    const int mode = temp_cal(fuse[0xd0 / 4], fuse[0xd4 / 4], fuse[0xec / 4], &cal);
    const uint32_t acc = tcsr[0], skip = fuse[1] >> 20 & 1u;            /* row 0, bit 52 */
    int t = hottest(), up = 0, most = 0;
    LOG("%d degrees (sensor fuses: mode %d); memory timing %08x, fuse %u; source %u, L %u\n", t, mode, acc, skip, (apcs[0x54 / 4] >> 8) & 7u, pll[1] & 0x3ffu);
    if (skip || (acc != 0x100u && acc != 0x101u) || ((apcs[0x54 / 4] >> 8) & 7u) != 5u || (pll[1] & 0x3ffu) != L_998 || t < 5 || t > 90) {
        LOG("not as expected: stays at 998 MHz\n");
        return;
    }
    static const uint32_t top[2][2] = { { 0x6e657773u, 1 }, { 0x6e726f63u, 6 } };      /* swen, corn */
    if (rpm_vote(0x616f646cu, 3, top, 2)) {
        LOG("L3 refused: stays at 998 MHz\n");
        return;
    }
    IODelay(200);
    for (uint32_t n = 0, changes = 0, ups = 0;; n++) {
        t = hottest();
        most = t > most ? t : most;
        const int want = (up ? t < (int)high : t < (int)low) && !(flip && up);
        if (want != up) {
            const uint64_t t0 = mach_absolute_time();
            const int rc = fast(want);
            const uint32_t us = (uint32_t)(mach_absolute_time() - t0) * 5u / 96u;
            uint8_t v = 0;
            spmi_read(1, S2_VSET, &v);
            if (changes++ < 8 || changes % 20 == 0 || rc)
                LOG("change %u: %s at %d degrees: %s in %u us; L %u, S2 %02x, timing %08x\n", changes, want ? "1209 MHz" : "998 MHz", t, rc ? "FAILED" : "done", us,
                    pll[1] & 0x3ffu, v, tcsr[0]);
            if (changes == 1 || rc)
                IOLog("msmcpu: %s at %d degrees: %s\n", want ? "1209 MHz" : "998 MHz", t, rc ? "FAILED" : "done");
            if (rc)
                return;
            up = want;
        }
        if (n % 8 == 0 && n < 160)
            LOG("%d degrees, %s\n", t, up ? "1209 MHz" : "998 MHz");
        ups += (uint32_t)up;
        if (n % 240 == 239) {                           /* once a minute, for the card's log */
            IOLog("msmcpu: %d degrees, highest %d; %u %% of the last minute at 1209 MHz, %u changes so far\n", t, most, ups * 100u / 240u, changes);
            ups = 0;
            most = 0;
        }
        IOSleep(250);
    }
}

void cpufast_start(void)
{
    uint32_t mhz = 0;
    void *th;
    if (PE_parse_boot_argn("cpumax", &mhz, sizeof mhz) && mhz == 1209 && kernel_thread_start(fast_thread, 0, &th) == 0)
        thread_deallocate(th);
}
