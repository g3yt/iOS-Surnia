/*
 * Secondary CPUs: started and parked (see shim/include/smp.h).
 *
 * Runs with the D-cache off (as the rest of the shim's hardware code), so
 * the pen and mailbox written here are in DRAM when the cores read them.
 */
#include <stddef.h>

#include "hw.h"
#include "io.h"
#include "lib.h"
#include "log.h"
#include "smp.h"

/* The block-head switch on, with a 16-cycle settle count (BHS_CNT 0x10). */
#define PWR_GATE_BHS_ON 0x10000001u

static void mb_write(uint32_t off, uint32_t v)
{
    writel(v, SMP_MBOX_PHYS + off);
}

static uint32_t mb_read(uint32_t off)
{
    return readl(SMP_MBOX_PHYS + off);
}

static void power_up(unsigned cpu)
{
    uint32_t acc = SMP_ACC_BASE + cpu * SMP_ACC_STRIDE;
    writel(smp_pwr_ctl_steps[0], acc + SMP_ACC_CPU_PWR_CTL);
    writel(PWR_GATE_BHS_ON, acc + SMP_ACC_PWR_GATE_CTL);
    __asm__ volatile("dsb sy" ::: "memory");
    udelay(2);
    writel(smp_pwr_ctl_steps[1], acc + SMP_ACC_CPU_PWR_CTL);
    writel(smp_pwr_ctl_steps[2], acc + SMP_ACC_CPU_PWR_CTL);
    __asm__ volatile("dsb sy" ::: "memory");
    udelay(2);
    writel(smp_pwr_ctl_steps[3], acc + SMP_ACC_CPU_PWR_CTL);
    __asm__ volatile("dsb sy" ::: "memory");
    udelay(2);
    writel(smp_pwr_ctl_steps[4], acc + SMP_ACC_CPU_PWR_CTL);
    writel(smp_pwr_ctl_steps[5], acc + SMP_ACC_CPU_PWR_CTL);
    __asm__ volatile("dsb sy" ::: "memory");
}

/*
 * The buffered legacy SCM call (old arch/arm/mach-qcom/scm.c, and what the
 * stock 32-bit kernel's scm_set_boot_addr uses): r0 = 1, r1 = &context_id,
 * r2 = the physical address of a command block. SVC_BOOT 1, BOOT_ADDR 1,
 * payload {flags, addr}. The shim runs with the D-cache off, so TZ reads the
 * block from DRAM as written.
 */
static uint32_t scm_buffered_boot_addr(uint32_t flags, uint32_t addr)
{
    static volatile uint32_t blk[9] __attribute__((aligned(64)));
    static volatile uint32_t context_id;
    blk[0] = 36;                  /* len: header 16 + payload 8 + response header 12 */
    blk[1] = 16;                  /* buf_offset */
    blk[2] = 24;                  /* resp_hdr_offset */
    blk[3] = (1u << 10) | 1u;     /* id: SCM_SVC_BOOT << 10 | SCM_BOOT_ADDR */
    blk[4] = flags;
    blk[5] = addr;
    blk[6] = 12;                  /* response: len */
    blk[7] = 12;                  /* buf_offset */
    blk[8] = 0;                   /* is_complete */
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t r;
    int tries = 0;
    do
        r = smc_call4(1u, (uint32_t)(uintptr_t)&context_id, (uint32_t)(uintptr_t)blk, 0);
    while (r == 1u && ++tries < 100);   /* SCM_INTERRUPTED: call again */
    return r;
}

/*
 * The multi-cluster boot-address call (mainline qcom_scm_set_boot_addr_mc,
 * tried there before the old one: MSM8916/8939 firmware may support only
 * this). SMCCC SMC32 standard (yielding) call: SIP owner, SVC_BOOT 1,
 * BOOT_SET_ADDR_MC 0x11; six arguments {entry, aff0 ~0, aff1 ~0, aff2 ~0,
 * aff3 ~0, flags}, of which the 4th on go in a buffer whose physical address
 * is the last register argument (32-bit words under SMC32). Flags: COLDBOOT
 * BIT(1), and not AARCH64 BIT(0): the cores start in AArch32. Run S4: the
 * firmware has no PSCI (-1) and refuses all three single-cluster forms.
 */
#define SCM_MC_FNID      0x02000111u
#define SCM_MC_COLDBOOT  (1u << 1)
#define SCM_INTERRUPTED  1u
#define SCM_V2_EBUSY     0xFFFFFFF4u   /* -12 */

static uint32_t scm_mc_boot_addr(uint32_t addr)
{
    static volatile uint32_t ext[8] __attribute__((aligned(64)));
    ext[0] = 0xFFFFFFFFu;         /* aff2 */
    ext[1] = 0xFFFFFFFFu;         /* aff3 */
    ext[2] = SCM_MC_COLDBOOT;     /* flags */
    for (int i = 3; i < 8; i++)
        ext[i] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t r, session = 0;
    for (int tries = 0; tries < 100; tries++) {
        r = smc_call7(SCM_MC_FNID, 6u /* QCOM_SCM_ARGS(6) */, addr, 0xFFFFFFFFu, 0xFFFFFFFFu,
                      (uint32_t)(uintptr_t)ext, session, &session);
        if (r == SCM_V2_EBUSY)
            udelay(30);
        else if (r != SCM_INTERRUPTED)
            break;
    }
    return r;
}

int smp_probe(unsigned ncpus)
{
    /* A clean mailbox, whatever happens next: a warm reset keeps DRAM, and the
     * kext must not report (or release) cores parked by an earlier boot. */
    for (uint32_t off = 0; off < 0x100u; off += 4)
        mb_write(off, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    if (ncpus < 2)
        return 0;
    if (ncpus > 4)
        ncpus = 4;
    uint32_t pen_len = (uint32_t)(smp_pen_end - smp_pen);
    if (pen_len > SMP_PEN_MAX) {
        klog(CON_BAD, "smp: pen is %u bytes, more than %u\n", pen_len, SMP_PEN_MAX);
        return 0;
    }

    /* The pen. */
    k_memcpy((void *)(uintptr_t)SMP_PEN_PHYS, smp_pen, pen_len);
    for (unsigned c = 0; c < 4; c++)
        mb_write(SMP_MB_WAIT_US + 4u * c, SMP_NOT_TRIED);
    mb_write(SMP_MB_SCM_SMCCC, SMP_NOT_TRIED);
    mb_write(SMP_MB_SCM_LEGACY, SMP_NOT_TRIED);
    mb_write(SMP_MB_SCM_BUF, SMP_NOT_TRIED);
    mb_write(SMP_MB_SCM_MC, SMP_NOT_TRIED);
    for (unsigned c = 0; c < 4; c++)
        mb_write(SMP_MB_PSCI_ON + 4u * c, SMP_NOT_TRIED);
    __asm__ volatile("dsb sy" ::: "memory");

    uint32_t flags = 0, want = 0;
    for (unsigned c = 1; c < ncpus; c++) {
        flags |= smp_cold_flag(c);
        want |= 1u << c;
    }
    uint32_t pv = smc_call4(PSCI_VERSION_FN, 0, 0, 0);
    mb_write(SMP_MB_PSCI_VERSION, pv);
    int use_psci = pv != 0xFFFFFFFFu && pv >= 2u && (pv >> 16) <= 1u;
    klog(CON_NORMAL, "smp: PSCI version %08x: %s\n", pv, use_psci ? "CPU_ON" : "none, the SCM boot address");
    uint32_t rm = SMP_NOT_TRIED;
    if (!use_psci) {
        rm = scm_mc_boot_addr(SMP_PEN_PHYS);
        mb_write(SMP_MB_SCM_MC, rm);
        klog(rm ? CON_BAD : CON_GOOD, "smp: TZ boot address %08x, multi-cluster call: %d\n", SMP_PEN_PHYS, (int)rm);
    }
    if (!use_psci && rm) {
        static volatile uint32_t context_id;
        uint32_t rl = smc_call4(smp_scm_legacy_id(1, 1, 2), (uint32_t)(uintptr_t)&context_id, flags, SMP_PEN_PHYS);
        mb_write(SMP_MB_SCM_LEGACY, rl);
        uint32_t rs = SMP_NOT_TRIED;
        if (rl) {
            rs = smc_call4(0x82000101u, 2u, flags, SMP_PEN_PHYS);
            mb_write(SMP_MB_SCM_SMCCC, rs);
        }
        klog(rl && rs ? CON_BAD : CON_NORMAL, "smp: TZ boot address %08x for cores %x: legacy %d%s%d\n",
             SMP_PEN_PHYS, want, (int)rl, rs == SMP_NOT_TRIED ? "" : ", smccc ", rs == SMP_NOT_TRIED ? 0 : (int)rs);
        uint32_t rb = SMP_NOT_TRIED;
        if (rl && rs) {
            rb = scm_buffered_boot_addr(flags, SMP_PEN_PHYS);
            mb_write(SMP_MB_SCM_BUF, rb);
            klog(rb ? CON_BAD : CON_NORMAL, "smp: TZ boot address, buffered call: %d\n", (int)rb);
        }
        if (rl && rs && rb)
            return 0;   /* TZ would not start them where we want: leave them off */
    }

    mb_write(SMP_MB_REQUESTED, want);
    mb_write(SMP_MB_MAGIC, SMP_MAGIC);
    int alive = 0;
    for (unsigned c = 1; c < ncpus; c++) {
        uint64_t t0 = timer_us();
        if (use_psci) {
            uint32_t on = smc_call4(PSCI_CPU_ON_FN, c, SMP_PEN_PHYS, 0);
            mb_write(SMP_MB_PSCI_ON + 4u * c, on);
            if (on) {
                klog(CON_BAD, "smp: cpu%u PSCI CPU_ON %d\n", c, (int)on);
                continue;
            }
        } else {
            power_up(c);
        }
        uint32_t ok = SMP_ALIVE | c;
        while (mb_read(SMP_MB_ALIVE + 4u * c) != ok && timer_us() - t0 < 50000u)
            ;
        uint32_t us = (uint32_t)(timer_us() - t0);
        uint32_t pwr = readl(SMP_ACC_BASE + c * SMP_ACC_STRIDE + SMP_ACC_CPU_PWR_CTL);
        mb_write(SMP_MB_PWR_CTL + 4u * c, pwr);
        if (mb_read(SMP_MB_ALIVE + 4u * c) == ok) {
            mb_write(SMP_MB_WAIT_US + 4u * c, us);
            klog(CON_GOOD, "smp: cpu%u up in %uus: mpidr %08x sctlr %08x cpsr %08x\n", c, us,
                 mb_read(SMP_MB_MPIDR + 4u * c), mb_read(SMP_MB_SCTLR + 4u * c), mb_read(SMP_MB_CPSR + 4u * c));
            alive++;
        } else {
            klog(CON_BAD, "smp: cpu%u silent after 50ms (pwr_ctl %08x)\n", c, pwr);
        }
    }
    return alive;
}

int smp_cpu1_parked(void)
{
    return mb_read(SMP_MB_MAGIC) == SMP_MAGIC && mb_read(SMP_MB_ALIVE + 4u) == (SMP_ALIVE | 1u);
}

int smp_handoff_prepare(uint32_t phys_base)
{
    if (!smp_cpu1_parked())
        return -1;
    /* Written uncached (the shim runs with the D-cache off), so the bring-up
     * core's table walks, which are non-cacheable, read it from DRAM. */
    volatile uint32_t *l1 = (volatile uint32_t *)(uintptr_t)SMP_TTB_PHYS;
    for (uint32_t i = 0; i < SMP_TTB_SIZE / 4u; i++)
        l1[i] = 0;
    l1[smp_ttb_ident_index(phys_base)] = smp_ttb_entry(phys_base);
    l1[smp_ttb_window_index()] = smp_ttb_entry(phys_base);
    mb_write(SMP_MB_TTB, SMP_TTB_PHYS);
    mb_write(SMP_MB_ENTRY, phys_base);
    __asm__ volatile("dsb sy" ::: "memory");
    klog(CON_NORMAL, "smp: cpu1 goes to iOS: reset page %08x, bring-up L1 %08x [%03x] [%03x]\n", phys_base,
         SMP_TTB_PHYS, smp_ttb_ident_index(phys_base), smp_ttb_window_index());
    return 0;
}
