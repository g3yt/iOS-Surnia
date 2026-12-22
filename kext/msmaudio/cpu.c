/*
 * CPU clock probe (read-only, except that it enables the cycle counter).
 *
 * The MSM8916 A53 cluster's clock comes from the APCS mux (qcom,msm8916-
 * apcs-kpss-global at 0x0b011000, mux/divider registers at +0x50: CMD,
 * +0x54: CFG = source << 8 | half-integer divider; apcs-msm8916.c) whose
 * sources are GPLL0 (800 MHz, src 4) and the A53 PLL (src 5; qcom,msm8916-
 * a53pll at 0x0b016000: MODE +0, L +4, M +8, N +0xc, STATUS +0x1c, rate =
 * 19.2 MHz * L; clk-a53.c). Mainline's OPPs stop at 998.4 MHz (L 52) without
 * CPR voltage scaling.
 *
 * The rate actually running is measured with the cycle counter (PMCCNTR)
 * against mach time, so the answer does not depend on reading those
 * registers right.
 *
 * Run C1 (2026-12-19): 800 MHz from GPLL0 (src 4, div 1), the A53 PLL off
 * with L 52 already set. cpu_boost() starts the A53 PLL at 998.4 MHz the way
 * Linux's clk_pll_sr2_enable does and switches the mux to it as
 * mux_div_set_src_div does: mainline runs this SoC at 998.4 MHz with no
 * voltage change (its OPP table has no voltages; above that needs CPR, not
 * done here). If the PLL does not lock, it is turned off again and the CPU
 * stays on GPLL0.
 */
#include "kern.h"
#include "msmaudio.h"

#define APCS_PHYS   0x0b011000u
#define A53PLL_PHYS 0x0b016000u

static struct cpu_report r;
static volatile uint32_t *apcs, *pll;

#define PLL_OUTCTRL  (1u << 0)
#define PLL_BYPASSNL (1u << 1)
#define PLL_RESET_N  (1u << 2)
#define PLL_LOCK     (1u << 16)          /* STATUS */
#define MUX_SRC_A53PLL 5u
#define A53PLL_L_998   52u               /* 19.2 MHz * 52 = 998.4 MHz */

/*
 * The CPUs' supply, PM8916 S2 (12.5 mV a step). Stock Android on this phone,
 * CPR on: 38 at 800 MHz, 3f-40 at 998.4, 42-43 at 1094.4, 47 at 1209.6. The
 * boot loader leaves 3e. The PMIC arbiter refuses our SPMI writes to S2
 * (rc -7); the cluster's SPM (SAW2 v3.0, 0x0b012000) sets it: VCTL +0x1c
 * asks, PMIC_STS +0x14 is what was reached. A step at a time, only from a
 * value in that range, never past 40.
 */
int spmi_read(uint8_t sid, uint16_t addr, uint8_t *val);        /* kext/msmfb */
#define SAW_PHYS    0x0b012000u
#define S2_VSET     0x1741u
#define S2_VSET_998 0x40u
static void cpu_volts(void)
{
    volatile uint32_t *saw = (volatile uint32_t *)ml_io_map(SAW_PHYS, 0x1000);
    uint8_t v = 0, now = 0;
    if (!saw || spmi_read(1, S2_VSET, &v))
        return;
    uint32_t ver = saw[0xfd0 / 4], vctl = saw[0x1c / 4], sts = saw[0x14 / 4], cfg = saw[0x08 / 4], ctl = saw[0x30 / 4];
    now = v;
    while (ver == 0x30000000u && now >= 0x38u && now < S2_VSET_998) {
        uint8_t next = (uint8_t)(now + 1u);
        saw[0x1c / 4] = (saw[0x1c / 4] & ~0x700ffu) | next;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(200);
        if (spmi_read(1, S2_VSET, &now) || now != next)
            break;
    }
    IOLog("msmcpu: supply S2 %02x -> %02x (998 MHz wants %02x); SAW ver %08x cfg %08x ctl %08x vctl %08x -> %08x sts %08x -> %08x\n",
          v, now, S2_VSET_998, ver, cfg, ctl, vctl, saw[0x1c / 4], sts, saw[0x14 / 4]);
}

/* Returns 0 with the CPU on the A53 PLL, or a step number that failed. */
static int cpu_boost(void)
{
    if (!apcs || !pll)
        return 1;
    if (((apcs[0x54 / 4] >> 8) & 7u) == MUX_SRC_A53PLL)
        return 0;                                     /* already */
    if (pll[0x00 / 4] & (PLL_OUTCTRL | PLL_RESET_N | PLL_BYPASSNL))
        return 2;                                     /* in use by someone else: leave it */
    cpu_volts();
    pll[0x04 / 4] = (pll[0x04 / 4] & ~0x3ffu) | A53PLL_L_998;
    pll[0x08 / 4] = pll[0x08 / 4] & ~0x7ffffu;        /* M 0 */
    pll[0x0c / 4] = (pll[0x0c / 4] & ~0x7ffffu) | 1u; /* N 1 */
    pll[0x00 / 4] |= PLL_BYPASSNL;
    IODelay(10);
    pll[0x00 / 4] |= PLL_RESET_N;
    int locked = 0;
    for (int i = 0; i < 1000 && !locked; i++) {
        if (pll[0x1c / 4] & PLL_LOCK)
            locked = 1;
        else
            IODelay(1);
    }
    if (!locked) {
        pll[0x00 / 4] &= ~(PLL_OUTCTRL | PLL_RESET_N | PLL_BYPASSNL);
        return 3;
    }
    pll[0x00 / 4] |= PLL_OUTCTRL;
    IODelay(10);
    /* the mux: source 5, divider kept (1 = divide by 1) */
    apcs[0x54 / 4] = (apcs[0x54 / 4] & ~(7u << 8)) | (MUX_SRC_A53PLL << 8);
    apcs[0x50 / 4] |= 1u;                             /* UPDATE */
    for (int i = 0; i < 500; i++) {
        if (!(apcs[0x50 / 4] & 1u))
            return 0;
        IODelay(1);
    }
    return 4;                                         /* the mux did not take it */
}

static inline uint32_t pmccntr(void)
{
    uint32_t v;
    __asm__ volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(v));
    return v;
}

static void pmu_on(void)
{
    uint32_t pmcr;
    __asm__ volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
    pmcr |= 1u;                 /* E: counters on */
    pmcr &= ~(1u << 3);         /* D: count every cycle, not every 64th */
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 0" ::"r"(pmcr));
    __asm__ volatile("mcr p15, 0, %0, c9, c12, 1" ::"r"(1u << 31));   /* PMCNTENSET: cycle counter */
    __asm__ volatile("isb");
}

/* One measurement: cycles over about 50 ms of busy-waiting on mach time.
 * A preemption in between only lowers the result, so the best of several
 * is the clock. */
static uint32_t measure_mhz(void)
{
    uint64_t ns_target = 50000000ull, abs_target;
    nanoseconds_to_absolutetime(ns_target, &abs_target);
    uint64_t t0 = mach_absolute_time();
    uint32_t c0 = pmccntr();
    uint64_t t1;
    do
        t1 = mach_absolute_time();
    while (t1 - t0 < abs_target);
    uint32_t c1 = pmccntr();
    uint64_t ns;
    absolutetime_to_nanoseconds(t1 - t0, &ns);
    return ns ? (uint32_t)((uint64_t)(c1 - c0) * 1000u / ns) : 0;
}

static void read_regs(void)
{
    if (apcs) {
        r.mux_cmd = apcs[0x50 / 4];
        r.mux_cfg = apcs[0x54 / 4];
    }
    if (pll) {
        r.pll_mode = pll[0x00 / 4];
        r.pll_l = pll[0x04 / 4];
        r.pll_status = pll[0x1c / 4];
    }
}

/*
 * The shim's persistent log (shim/include/plog.h): two slots at 0xBFF00000
 * (0xF8000 bytes in all, up to the SMP bring-up table), each a header and a
 * ring. This boot's slot is the one with the higher boot count. Its "smp"
 * lines (TZ boot-address call, cores parked, the hand-off) are only shown on
 * screen before the jump otherwise; run S1's mailbox was empty and only these
 * say why. Kept in smp_lines and printed with every report.
 */
#define PLOG_PHYS  0xBFF00000u
#define PLOG_LEN   0xF8000u
#define PLOG_MAGIC 0x474C5053u
static char smp_lines[2048];
static unsigned smp_len, plog_boot, plog_head;

static void plog_smp_scan(void)
{
    volatile uint8_t *base = (volatile uint8_t *)ml_io_map(PLOG_PHYS, PLOG_LEN);
    if (!base)
        return;
    uint32_t slot = (PLOG_LEN / 2) & ~3u;
    volatile uint32_t *h = 0;
    for (int i = 0; i < 2; i++) {
        volatile uint32_t *c = (volatile uint32_t *)(base + i * slot);
        if (c[0] == PLOG_MAGIC && c[7] == ~PLOG_MAGIC && (!h || c[2] > h[2]))
            h = c;
    }
    if (!h)
        return;
    plog_boot = h[2];
    uint32_t cap = h[3], head = h[4];
    plog_head = head;
    if (cap != slot - 32u)
        return;
    volatile uint8_t *d = (volatile uint8_t *)(h + 8);
    uint32_t start = head > cap ? head - cap : 0;
    char line[160];
    unsigned n = 0;
    for (uint32_t i = start; i < head; i++) {
        char ch = (char)d[i % cap];
        if (ch == '\n' || n == sizeof line - 1) {
            line[n] = 0;
            /* "smp" lines of this boot only: the shim starts each log with the
             * previous boot's tail ("| " lines), which holds this dump's own
             * msmcpu lines (run S3: they filled the buffer). */
            int hit = 0, echo = n > 0 && line[0] == '|';
            for (unsigned k = 0; k + 3 <= n; k++) {
                if ((line[k] == 's' && line[k + 1] == 'm' && line[k + 2] == 'p') ||
                    (line[k] == 'w' && line[k + 1] == 'c' && line[k + 2] == 'n'))    /* wcnss.c */
                    hit = 1;
                if (k + 6 <= n && line[k] == 'm' && line[k + 1] == 's' && line[k + 2] == 'm' && line[k + 3] == 'c' &&
                    line[k + 4] == 'p' && line[k + 5] == 'u')
                    echo = 1;
            }
            hit = hit && !echo;
            if (hit && smp_len + n + 2 < sizeof smp_lines) {
                for (unsigned k = 0; k < n; k++)
                    smp_lines[smp_len++] = line[k];
                smp_lines[smp_len++] = '\n';
            }
            n = 0;
        } else if (ch >= 32 && ch < 127) {
            line[n++] = ch;
        }
    }
    smp_lines[smp_len] = 0;
}

static void plog_smp_report(void)
{
    IOLog("msmcpu: shim log boot %u (%u bytes), its smp lines:\n", plog_boot, plog_head);
    char one[160];
    unsigned n = 0;
    for (unsigned i = 0; i < smp_len; i++) {
        if (smp_lines[i] == '\n' || n == sizeof one - 1) {
            one[n] = 0;
            IOLog("msmcpu:   %s\n", one);
            n = 0;
        } else {
            one[n++] = smp_lines[i];
        }
    }
}

static uint32_t best_mhz(void)
{
    uint32_t best = 0;
    for (int i = 0; i < 5; i++) {
        uint32_t m = measure_mhz();
        if (m > best)
            best = m;
    }
    return best;
}

void cpu_probe(void)
{
    apcs = (volatile uint32_t *)ml_io_map(APCS_PHYS, 0x1000);
    pll = (volatile uint32_t *)ml_io_map(A53PLL_PHYS, 0x1000);
    plog_smp_scan();
    pmu_on();
    r.mhz_before = best_mhz();
    r.boost = cpu_boost();
    read_regs();
    r.mhz = best_mhz();
    r.done = 1;
    cpu_report();
}

void cpu_report(void)
{
    if (!r.done)
        return;
    uint32_t src = (r.mux_cfg >> 8) & 7u, hid = r.mux_cfg & 0x1fu;
    IOLog("msmcpu: %u MHz measured (was %u, boost %d); mux cmd %08x cfg %08x (src %u, div %u.%u), a53pll mode %08x L %u (%u MHz) "
          "status %08x\n",
          r.mhz, r.mhz_before, r.boost, r.mux_cmd, r.mux_cfg, src, (hid + 1) / 2, (hid + 1) % 2 ? 5 : 0, r.pll_mode, r.pll_l & 0xffu,
          (r.pll_l & 0xffu) * 192u / 10u, r.pll_status);
    plog_smp_report();
}
