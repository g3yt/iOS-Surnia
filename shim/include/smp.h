/*
 * Secondary CPUs (MSM8916 cores 1-3), started the way the stock kernel's
 * "qcom,arm-cortex-acc" method does it, and parked.
 *
 *  1. The secure world (TZ) is told where a core starts: the legacy SCM
 *     atomic call BOOT/SET_ADDR (service 1, command 1) with the cold-boot
 *     flags of the cores (cpu1 0x01, cpu2 0x08, cpu3 0x20) and a physical
 *     address. SMCCC-style (0x82000101) is tried if the legacy call fails.
 *  2. Each core is powered up through its ACC (0x0b088000 + cpu * 0x10000):
 *     APCS_CPU_PWR_CTL (+0x04) and APC_PWR_GATE_CTL (+0x14).
 *
 * The cores start in the pen (smp_pen in start.S, copied to SMP_PEN_PHYS):
 * each records MPIDR, SCTLR and CPSR in the mailbox, marks itself alive,
 * and waits (WFE) for a release address, which it jumps to with r0 = its
 * number. The pen and mailbox live in the last page of the persistent-log
 * region, which is outside the kernel's memory: parked cores keep running
 * there while iOS runs. The kernel side (kext/msmfb) reads the mailbox and
 * logs it.
 *
 * Opt-in: config cpus=N (2-4) starts cores 1..N-1; the default, 1, does
 * nothing.
 *
 * Handing core 1 to iOS (config smp_kernel=1, with cpus >= 2). The N94 tree
 * has two CPU nodes, so iOS gets cpu0 and cpu1; cores 2 and 3 stay parked.
 *  - Device tree (xnu_smp_dt): /cpus/cpu1 is a "cpu" again, so AppleARMCPU
 *    starts it. Each CPU node's platform functions point at the kext:
 *    enable_core <pmgr 'Core' cpu> and ipi_dispatch <aic 'IPID' SELF|cpu> /
 *    ipi_dispatch_other <aic 'IPID' 0>. cpu_idle and platform_cache are
 *    renamed away: the A53 needs no platform action around WFI, and its L2 is
 *    reached by the architected cache operations.
 *  - The kext (kext/msmfb/kmod.c) publishes IOFunctionParent<phandle> for
 *    both and answers callAppleARMFunction. 'Core' writes the core's release
 *    word with SMP_MB_ENTRY, the kernel's reset page (physBase, where the
 *    kernel copies its S5L reset stub at boot), so the core enters the kernel
 *    as an S5L core leaves reset. 'IPID' sends SGI SMP_IPI_SGI.
 *  - The kernel's secondary entry turns the MMU on while running at its
 *    physical address. On the iPhone VA == PA; here the code's physical
 *    section lies inside the kernel window and maps elsewhere. A kernel patch
 *    (patches/hooks/smp.s, smp_ttb1) loads TTBR1 with SMP_MB_TTB first: a
 *    bring-up table holding only that identity section and the window
 *    section of the code's VA. After the jump to the virtual address the
 *    kernel's own code loads both TTBRs with the real table and flushes the
 *    TLB, so the bring-up table is used for about ten instructions.
 *  - Per core: smp_cpuinit (same patch file) turns on the core's GIC CPU
 *    interface, PPI 20 and the IPI SGI, and its virtual timer; gic_irq hands
 *    SGIs to the kernel's IPI handler.
 */
#ifndef SURNIA_SMP_H
#define SURNIA_SMP_H

#ifndef __ASSEMBLER__
#include <stdint.h>
#endif

#define SMP_PAGE_PHYS 0xBFFFF000u          /* last page of the persistent-log region */
#define SMP_PEN_PHYS (SMP_PAGE_PHYS + 0x800u)
#define SMP_PEN_MAX 0x600u                 /* pen code limit */
#define SMP_MBOX_PHYS (SMP_PAGE_PHYS + 0xF00u)
#define SMP_MBOX_OFF 0x700u                /* mailbox, from the pen's start */

#define SMP_MAGIC 0x50504D53u              /* "SMPP" */
#define SMP_ALIVE 0x5A11AE00u              /* | cpu number */
#define SMP_LEFT 0x80u                     /* | SMP_ALIVE: the core left the pen */
#define SMP_NOT_TRIED 0xFFFFFFFFu

#define SMP_ACC_BASE 0x0B088000u
#define SMP_ACC_STRIDE 0x10000u
#define SMP_ACC_CPU_PWR_CTL 0x04u
#define SMP_ACC_PWR_GATE_CTL 0x14u

/* Mailbox word offsets (bytes); each per-CPU array has 4 entries. */
#define SMP_MB_MAGIC 0x00u
#define SMP_MB_SCM_LEGACY 0x04u            /* r0 back from the legacy call */
#define SMP_MB_SCM_SMCCC 0x08u             /* r0 back from the SMCCC call, or SMP_NOT_TRIED */
#define SMP_MB_REQUESTED 0x0Cu             /* cores the shim powered up (bit n = cpu n) */
#define SMP_MB_ALIVE 0x10u
#define SMP_MB_MPIDR 0x20u
#define SMP_MB_SCTLR 0x30u
#define SMP_MB_CPSR 0x40u
#define SMP_MB_RELEASE 0x50u
#define SMP_MB_WAIT_US 0x60u               /* time from power-up to alive, or SMP_NOT_TRIED */
#define SMP_MB_PWR_CTL 0x70u               /* APCS_CPU_PWR_CTL read back after the sequence */
#define SMP_MB_ENTRY 0x80u                 /* where 'Core' releases a core (physBase), 0 = no hand-off */
#define SMP_MB_TTB 0x84u                   /* bring-up L1 table for the kernel patch, 0 = none */
#define SMP_MB_PSCI_VERSION 0x88u          /* PSCI_VERSION's r0 (0x10000 = 1.0, -1 = none) */
#define SMP_MB_SCM_BUF 0x8Cu              /* r0 back from the buffered SCM call, or SMP_NOT_TRIED */
#define SMP_MB_SCM_MC 0xA0u               /* r0 back from the multi-cluster SCM call, or SMP_NOT_TRIED */
#define SMP_MB_PSCI_ON 0x90u               /* CPU_ON's r0 for cpu n at +4n, or SMP_NOT_TRIED */

/*
 * PSCI (run S2, 2026-12-19): this TZ refuses the legacy SCM boot-address
 * call (-1) and its SMCCC form (-5). Mainline's msm8916.dtsi starts the
 * cores with PSCI ("arm,psci-1.0", method smc; MPIDR = cpu number), where TZ
 * powers the core itself, so the shim's ACC sequence is skipped for them.
 */
#define PSCI_VERSION_FN 0x84000000u
#define PSCI_CPU_ON_FN  0x84000003u

/*
 * The bring-up translation table: 16 KiB aligned, outside the kernel's
 * memory, below the SMP page. Only TTBR1 points at it (VAs from 0x40000000
 * with TTBCR.N = 2), so only its last 12 KiB are ever walked; the persistent
 * log ends at SMP_TTB_PHYS (shim/src/main.c).
 */
#define SMP_TTB_PHYS 0xBFFF8000u
#define SMP_TTB_SIZE 0x4000u
#define SMP_SECT_ATTR 0x0001140Eu          /* section, WB-WA cached, shareable, kernel RW: as _start */
#define SMP_KERNEL_VIRT 0x80000000u        /* the kernel's virtBase */
#define SMP_MMU_ON_CODE 0x000863E4u        /* the MMU-on store's offset in the kernel (0x800863e4) */

/* Platform functions (device tree words, read little-endian). */
#define SMP_PH_AIC 0x0E000000u             /* AAPL,phandle of /arm-io/aic as the kernel formats it */
#define SMP_PH_PMGR 0x10000000u            /* /arm-io/pmgr */
#define SMP_FN_IPID 0x49504944u            /* 'IPID' */
#define SMP_FN_CORE 0x436F7265u            /* 'Core' */
#define SMP_IPI_SELF 0x100u                /* ipi_dispatch argument: | cpu */
#define SMP_IPI_SGI 1u                     /* the SGI that carries kernel IPIs */
#define SMP_IOS_CPUS 2u                    /* CPU nodes in the N94 tree */

/* Kernel record (__DATA gap) where smp_cpuinit leaves each core's MPIDR. */
#define SMP_SEEN_VA 0x802D1E70u

#ifndef __ASSEMBLER__
/* The SCM cold-boot flag of a core. */
static inline uint32_t smp_cold_flag(unsigned cpu)
{
    return cpu == 1 ? 0x01u : cpu == 2 ? 0x08u : cpu == 3 ? 0x20u : 0u;
}

/* r0 of the legacy SCM atomic call: service, command, argument count. */
static inline uint32_t smp_scm_legacy_id(uint32_t svc, uint32_t cmd, uint32_t nargs)
{
    return (((svc << 10) | (cmd & 0x3FFu)) << 12) | (2u << 8) | (1u << 5) | (nargs & 0xFu);
}

/*
 * The values APCS_CPU_PWR_CTL takes, in order, to bring a core out of
 * reset. Bits: CLAMP 0, CORE_MEM_CLAMP 1, L2DT_SLP 3, CORE_RST 4,
 * COREPOR_RST 5, CORE_PWRD_UP 7, and 17 (set as the clamp is released).
 * In reset with clamps on; memory clamp off; L2 data-tag sleep; clamp off;
 * out of reset; powered up.
 */
#define SMP_PWR_STEPS 6
static const uint32_t smp_pwr_ctl_steps[SMP_PWR_STEPS] = {
    0x00000033u, 0x00000031u, 0x00000039u, 0x00020038u, 0x00020008u, 0x00020088u,
};

/*
 * The two entries of the bring-up table for a kernel at phys_base (1 MiB
 * aligned): the identity section of the MMU-on code, and the window section
 * of its VA. Index = VA >> 20.
 */
static inline uint32_t smp_ttb_ident_index(uint32_t phys_base)
{
    return (phys_base + SMP_MMU_ON_CODE) >> 20;
}
static inline uint32_t smp_ttb_window_index(void)
{
    return (SMP_KERNEL_VIRT + SMP_MMU_ON_CODE) >> 20;
}
static inline uint32_t smp_ttb_entry(uint32_t phys_base)
{
    return ((phys_base + SMP_MMU_ON_CODE) & 0xFFF00000u) | SMP_SECT_ATTR;
}

/* Starts cores 1..ncpus-1 and waits for each to report; logs the outcome.
 * Returns the number that came alive. ncpus < 2 only clears the mailbox. */
int smp_probe(unsigned ncpus);

/*
 * Just before the jump: if core 1 is parked, builds the bring-up table and
 * writes SMP_MB_ENTRY/SMP_MB_TTB, so the kext and the kernel patch can hand
 * it to iOS. Returns 0 when ready, -1 (mailbox left without a hand-off) if
 * core 1 is not parked.
 */
int smp_handoff_prepare(uint32_t phys_base);
/* Core 1 reported to the pen in this boot. */
int smp_cpu1_parked(void);

/* start.S */
extern const uint8_t smp_pen[], smp_pen_end[];
uint32_t smc_call4(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3);
uint32_t smc_call7(uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t a4, uint32_t a5, uint32_t a6,
                   uint32_t *a6_out);
#endif

#endif
