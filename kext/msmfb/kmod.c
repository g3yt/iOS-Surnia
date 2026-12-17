/*
 * Kext glue: kmod_info (named by the kernelcache's _PrelinkKmodInfo, see
 * tools/kextinject.py) and the static constructors OSKext runs from
 * __DATA,__mod_init_func when it loads the kext (OSRuntimeInitializeCPP
 * looks for sections named __mod_init_func or __constructor).
 */
#include "msmfb.h"
#include "smp.h"
#include "soc.h"

struct kmod_info {
    struct kmod_info *next;
    int32_t info_version;
    uint32_t id;
    char name[64];
    char version[64];
    int32_t reference_count;
    void *reference_list;
    uint32_t address, size, hdr_size;
    int (*start)(struct kmod_info *, void *);
    int (*stop)(struct kmod_info *, void *);
};
_Static_assert(sizeof(struct kmod_info) == 168, "kmod_info");

#define MB(off) (SMP_MBOX_PHYS + (off))

/*
 * What the shim's secondary-CPU probe found (shim/include/smp.h), into the
 * kernel log, which surniamon saves to the card. Cores 2 and 3 stay parked in
 * the shim's pen; core 1 goes to iOS when the shim prepared it (smp_kernel=1).
 */
void smp_report(void)
{
    if (msm_readl(MB(SMP_MB_MAGIC)) != SMP_MAGIC) {
        IOLog("msmsmp: the shim started no other cores (config cpus=1)\n");
        return;
    }
    IOLog("msmsmp: TZ boot address call: legacy %x, smccc %x; cores asked %x\n", msm_readl(MB(SMP_MB_SCM_LEGACY)),
          msm_readl(MB(SMP_MB_SCM_SMCCC)), msm_readl(MB(SMP_MB_REQUESTED)));
    for (unsigned c = 1; c < 4; c++) {
        uint32_t o = 4u * c;
        uint32_t alive = msm_readl(MB(SMP_MB_ALIVE + o)) == (SMP_ALIVE | c);
        IOLog("msmsmp: cpu%u %s after %d us: mpidr %x sctlr %x cpsr %x pwr_ctl %x\n", c,
              alive ? "parked" : "not running", (int)msm_readl(MB(SMP_MB_WAIT_US + o)), msm_readl(MB(SMP_MB_MPIDR + o)),
              msm_readl(MB(SMP_MB_SCTLR + o)), msm_readl(MB(SMP_MB_CPSR + o)), msm_readl(MB(SMP_MB_PWR_CTL + o)));
    }
    if (msm_readl(MB(SMP_MB_ENTRY)))
        IOLog("msmsmp: cpu1 is for iOS: reset page %x, bring-up table %x\n", msm_readl(MB(SMP_MB_ENTRY)),
              msm_readl(MB(SMP_MB_TTB)));
}

/* "callAppleARMFunction", once published; AppleARMCPU's functions call it. */
static const void *sym_call;

void smp_publish(void *service)
{
    if (msm_readl(MB(SMP_MB_MAGIC)) != SMP_MAGIC || !msm_readl(MB(SMP_MB_ENTRY)) || !msm_readl(MB(SMP_MB_TTB))) {
        IOLog("msmsmp: no hand-off: %x %x %x\n", msm_readl(MB(SMP_MB_MAGIC)), msm_readl(MB(SMP_MB_ENTRY)),
              msm_readl(MB(SMP_MB_TTB)));
        return;
    }
    /* AppleARMCPU waits for a service with IOFunctionParent<phandle> = empty
     * data, the phandle as "%08lX" of the property's first word. */
    void *empty = OSData_withCapacity(0);
    sym_call = OSSymbol_withCStringNoCopy("callAppleARMFunction");
    if (!empty || !sym_call) {
        IOLog("msmsmp: no memory: cpu1 stays parked\n");
        return;
    }
    IORegistryEntry_setPropertyObj(service, "IOFunctionParent0E000000", empty);   /* SMP_PH_AIC */
    IORegistryEntry_setPropertyObj(service, "IOFunctionParent10000000", empty);   /* SMP_PH_PMGR */
    os_release(empty);
    IOLog("msmsmp: CPU platform functions published (enable_core, IPIs as SGI %u)\n", SMP_IPI_SGI);
}

int smp_platform_function(const void *sym, void *p1, void *p2, IOReturn *ret)
{
    if (!sym_call || sym != sym_call || !p1 || OSData_getLength(p1) < 12)
        return 0;
    uint32_t w[3];
    __builtin_memcpy(w, OSData_getBytesNoCopy(p1), sizeof(w));
    uint32_t arg = w[2], a1 = (uint32_t)(uintptr_t)p2;
    if (w[1] == SMP_FN_IPID) {
        /* ipi_dispatch <SELF | cpu> (signalCPU of itself), ipi_dispatch_other <0>
         * with the target in a1. The caller has written the target's pending
         * signals; msm_writel's dsb orders them before the SGI. No logging:
         * this runs with interrupts off. */
        uint32_t v = (arg & SMP_IPI_SELF) ? 2u << 24 : a1 < SMP_IOS_CPUS ? 1u << (16 + a1) : 0;
        *ret = v ? kIOReturnSuccess : kIOReturnBadArgument;
        if (v)
            msm_writel(v | SMP_IPI_SGI, GICD_BASE + GICD_SGIR);
        return 1;
    }
    if (w[1] != SMP_FN_CORE)
        return 0;
    if (!a1) {
        /* quiesceCPU: TODO(smp) power the core down: ACC sequence in reverse
         * after the kernel parks it in WFI, with a TZ warm-boot address for the
         * next start. Until then it stays powered, idle in the kernel. */
        IOLog("msmsmp: cpu%u power-down asked: not supported, the core stays on\n", arg);
        *ret = kIOReturnUnsupported;
        return 1;
    }
    if (arg == 0 || arg >= SMP_IOS_CPUS || msm_readl(MB(SMP_MB_ALIVE + 4u * arg)) != (SMP_ALIVE | arg)) {
        IOLog("msmsmp: cpu%u start asked, but it is not parked\n", arg);
        *ret = kIOReturnNotReady;
        return 1;
    }
    uint32_t entry = msm_readl(MB(SMP_MB_ENTRY));
    msm_writel(entry, MB(SMP_MB_RELEASE + 4u * arg));
    __asm__ volatile("sev" ::: "memory");
    IOLog("msmsmp: cpu%u released to the kernel's reset page %x\n", arg, entry);
    /* How far it got in 500 ms: out of the pen (its mark), and into
     * cpu_machine_init (the kernel patch's per-core MPIDR record). */
    volatile uint32_t *seen = (volatile uint32_t *)(uintptr_t)(SMP_SEEN_VA + 4u * arg);
    int us = 0;
    while (us < 500000 && !*seen) {
        IODelay(1000);
        us += 1000;
    }
    IOLog("msmsmp: cpu%u after %d us: pen %x, cpu_machine_init %x\n", arg, us,
          msm_readl(MB(SMP_MB_ALIVE + 4u * arg)), *seen);
    *ret = kIOReturnSuccess;
    return 1;
}

/* Maps the register windows before any driver instance can start. */
static int kmod_start(struct kmod_info *ki, void *data)
{
    if (iomap_init())
        return 5; /* KERN_FAILURE */
    smp_report();
    return 0;
}
static int kmod_stop(struct kmod_info *ki, void *data) { return 0; }

__attribute__((used)) struct kmod_info kmod_info = {
    .info_version = 1,
    .name = MSMFB_BUNDLE_ID,
    .version = "1.0.0",
    .start = kmod_start,
    .stop = kmod_stop,
};

/* Memory for the kext's lifetime, from the kernel heap: the prelinked slot
 * (0xe000 bytes) holds code and small data only. Never freed: the kext is
 * never unloaded. */
void *kmod_alloc(unsigned size)
{
    void *p = IOMalloc(size);
    if (!p)
        panic("msm8916: no memory for %u bytes", size);
    return p;
}

vfn *kmod_vt_alloc(unsigned slots)
{
    return kmod_alloc(slots * sizeof(vfn));
}

static void msmfb_init(void)
{
    fb_meta_init();
    uc_meta_init();
    sd_meta_init();
    aes_meta_init();
    ts_meta_init();
    tsuc_meta_init();
}

static void msmfb_fini(void)
{
    tsuc_meta_fini();
    ts_meta_fini();
    aes_meta_fini();
    sd_meta_fini();
    uc_meta_fini();
    fb_meta_fini();
}

__attribute__((used, section(".mod_init_func"))) static void (*const init_fn)(void) = msmfb_init;
__attribute__((used, section(".mod_term_func"))) static void (*const term_fn)(void) = msmfb_fini;
