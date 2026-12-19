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
 */
#include "kern.h"
#include "msmaudio.h"

#define APCS_PHYS   0x0b011000u
#define A53PLL_PHYS 0x0b016000u

static struct cpu_report r;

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

void cpu_probe(void)
{
    volatile uint32_t *apcs = (volatile uint32_t *)ml_io_map(APCS_PHYS, 0x1000);
    volatile uint32_t *pll = (volatile uint32_t *)ml_io_map(A53PLL_PHYS, 0x1000);
    if (apcs) {
        r.mux_cmd = apcs[0x50 / 4];
        r.mux_cfg = apcs[0x54 / 4];
    }
    if (pll) {
        r.pll_mode = pll[0x00 / 4];
        r.pll_l = pll[0x04 / 4];
        r.pll_status = pll[0x1c / 4];
    }
    pmu_on();
    for (int i = 0; i < 5; i++) {
        uint32_t m = measure_mhz();
        if (m > r.mhz)
            r.mhz = m;
    }
    r.done = 1;
    cpu_report();
}

void cpu_report(void)
{
    if (!r.done)
        return;
    uint32_t src = (r.mux_cfg >> 8) & 7u, hid = r.mux_cfg & 0x1fu;
    IOLog("msmcpu: %u MHz measured; mux cmd %08x cfg %08x (src %u, div %u.%u), a53pll mode %08x L %u (%u MHz) "
          "status %08x\n",
          r.mhz, r.mux_cmd, r.mux_cfg, src, (hid + 1) / 2, (hid + 1) % 2 ? 5 : 0, r.pll_mode, r.pll_l & 0xffu,
          (r.pll_l & 0xffu) * 192u / 10u, r.pll_status);
}
