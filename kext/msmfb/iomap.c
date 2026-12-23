/*
 * Register windows for the kernel drivers. The shim's code (mdp.c,
 * spmi.c) and ours address registers physically; the kernel does not map
 * them, so every access goes through a window mapped with ml_io_map. The
 * fixed windows are mapped when the kext starts (iomap_init, from
 * kmod_start); the SPMI arbiter's per-channel pages (0x8000 apart over
 * 16 MiB each for writes and reads) are mapped one page at a time on first
 * use. An access outside every window, or a write to a read-only one, is a
 * driver bug and panics with the address.
 */
#include "kern.h"
#include "iomap.h"
#include "smp.h"
#include "soc.h"

struct window {
    uint32_t phys, size;
    int writable;
    const char *what;
    uint32_t va;
};

static struct window windows[] = {
    { MDP_BASE, 0x6B000u, 1, "MDP", 0 },                       /* .. INTF1 + 0x800 */
    { GCC_BASE + 0x4D000u, 0x1000u, 0, "GCC MDSS", 0 },          /* MDSS branch status */
    { GCC_BASE + 0x42000u, 0x2000u, 1, "GCC SDCC", 0 },          /* SDCC1/2 BCR, RCG, branches */
    { TLMM_BASE + 0x1000u * SURNIA_SD_CD_GPIO, 0x1000u, 1, "TLMM cd", 0 },
    { TLMM_SDC2_HDRV_PULL, 0x2000u, 1, "TLMM SDC", 0 },        /* SDC2, SDC1 pad control */
    { SDHC1_CORE, 0x1000u, 1, "SDHC1", 0 },
    { SDHC2_CORE, 0x1000u, 1, "SDHC2", 0 },
    { SPMI_CORE, SPMI_CORE_SIZE, 0, "SPMI core", 0 },
    { SPMI_CNFG, 0x1000u, 0, "SPMI cnfg", 0 },
    /* touchscreen (ts.c) */
    { GCC_BASE + 0x01000u, 0x3000u, 1, "GCC BLSP1", 0 },       /* BLSP1 AHB, QUP2 I2C RCG and branch */
    { GCC_APCS_CLOCK_BRANCH_ENA_VOTE & ~0xFFFu, 0x1000u, 1, "GCC vote", 0 },
    { TLMM_BASE + 0x1000u * SURNIA_TS_SDA_GPIO, 0x2000u, 1, "TLMM ts i2c", 0 },
    { TLMM_BASE + 0x1000u * SURNIA_TS_RESET_GPIO, 0x2000u, 1, "TLMM ts", 0 },
    { TLMM_BASE + 0x1000u * SURNIA_GPIO_VOL_UP, 0x1000u, 1, "TLMM vol+", 0 },
    { BLSP1_QUP2_BASE, 0x1000u, 1, "BLSP1 QUP2", 0 },
    /* backlight (bl.c): QUP1 and its pins; its clock is in "GCC BLSP1" */
    { BLSP1_QUP1_BASE, 0x1000u, 1, "BLSP1 QUP1", 0 },
    { TLMM_BASE + 0x1000u * SURNIA_BL_SDA_GPIO, 0x2000u, 1, "TLMM bl i2c", 0 },
    /* battery (bat.c): QUP4, its I2C RCG and branch, its pins */
    { BLSP1_QUP4_BASE, 0x1000u, 1, "BLSP1 QUP4", 0 },
    { GCC_BLSP1_QUP4_I2C_CMD_RCGR, 0x1000u, 1, "GCC QUP4", 0 },
    { TLMM_BASE + 0x1000u * SURNIA_BAT_SDA_GPIO, 0x2000u, 1, "TLMM bat i2c", 0 },
    /* RPM requests (rpm.c) */
    { SMEM_BASE, SMEM_SIZE, 1, "SMEM", 0 },
    { RPM_MSG_RAM_BASE, RPM_MSG_RAM_SIZE, 1, "RPM msg RAM", 0 },
    { APCS_IPC_INTERRUPT & ~0xFFFu, 0x1000u, 1, "APCS IPC", 0 },
    /* Secondary-CPU pen and mailbox the shim left (shim/include/smp.h) */
    { SMP_PAGE_PHYS, 0x1000u, 1, "SMP mailbox", 0 },
    /* GICD_SGIR: IPIs to core 1 (kmod.c) */
    { GICD_BASE, 0x1000u, 1, "GICD", 0 },
};
#define NWIN (sizeof(windows) / sizeof(windows[0]))

/* SPMI channel pages, mapped on demand. */
#define SPMI_REGION_SIZE 0x01000000u
#define NPAGES 24     /* msmio (kext/msmio) adds the vibrator's */
static struct { uint32_t phys, va; } pages[NPAGES];
static void *page_lock;
static void *spmi_mtx; /* shim/src/spmi.c, built with -DSPMI_LOCKED */

void spmi_lock(void)
{
    lck_mtx_lock(spmi_mtx);
}

void spmi_unlock(void)
{
    lck_mtx_unlock(spmi_mtx);
}

int iomap_init(void)
{
    page_lock = IOLockAlloc();
    spmi_mtx = IOLockAlloc();
    if (!page_lock || !spmi_mtx)
        return -1;
    for (unsigned i = 0; i < NWIN; i++) {
        windows[i].va = ml_io_map(windows[i].phys, windows[i].size);
        if (!windows[i].va) {
            IOLog("msm8916: cannot map %s (%08x+%x)\n", windows[i].what, windows[i].phys, windows[i].size);
            return -1;
        }
    }
    return 0;
}

static uint32_t spmi_page(uint32_t phys)
{
    uint32_t page = phys & ~0xFFFu, va = 0;
    lck_mtx_lock(page_lock);
    for (int i = 0; i < NPAGES && !va; i++)
        if (pages[i].va && pages[i].phys == page)
            va = pages[i].va;
    for (int i = 0; i < NPAGES && !va; i++)
        if (!pages[i].va) {
            va = ml_io_map(page, 0x1000u);
            if (!va)
                panic("msm8916: cannot map SPMI page %08x", page);
            pages[i].phys = page;
            pages[i].va = va;
        }
    lck_mtx_unlock(page_lock);
    if (!va)
        panic("msm8916: more than %d SPMI channel pages in use (%08x)", NPAGES, page);
    return va + (phys & 0xFFFu);
}

static volatile uint32_t *reg(uint32_t phys, int write)
{
    for (unsigned i = 0; i < NWIN; i++) {
        const struct window *w = &windows[i];
        if (phys - w->phys < w->size) {
            if (!w->va)
                panic("msm8916: %s accessed before iomap_init (%08x)", w->what, phys);
            if (write && !w->writable)
                panic("msm8916: write to read-only window %s (%08x)", w->what, phys);
            return (volatile uint32_t *)(w->va + (phys - w->phys));
        }
    }
    if (phys - SPMI_CHNLS < SPMI_REGION_SIZE || phys - SPMI_OBSRVR < SPMI_REGION_SIZE)
        return (volatile uint32_t *)spmi_page(phys);
    panic("msm8916: %s of %08x, outside the mapped register windows", write ? "write" : "read", phys);
}

volatile uint32_t *iomap_va(uint32_t phys)
{
    return reg(phys, 1);
}

uint32_t msm_readl(uint32_t phys)
{
    uint32_t v = *reg(phys, 0);
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

void msm_writel(uint32_t v, uint32_t phys)
{
    volatile uint32_t *p = reg(phys, 1);
    __asm__ volatile("dsb sy" ::: "memory");
    *p = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Narrow accesses for registers that must be written at their own width
 * (SDHCI: a 32-bit write to HOST_CONTROL would also write POWER_CONTROL). */
uint16_t msm_readw(uint32_t phys)
{
    uint16_t v = *(volatile uint16_t *)((volatile uint8_t *)reg(phys & ~3u, 0) + (phys & 2u));
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

uint8_t msm_readb(uint32_t phys)
{
    uint8_t v = *((volatile uint8_t *)reg(phys & ~3u, 0) + (phys & 3u));
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

void msm_writew(uint16_t v, uint32_t phys)
{
    volatile uint16_t *p = (volatile uint16_t *)((volatile uint8_t *)reg(phys & ~3u, 1) + (phys & 2u));
    __asm__ volatile("dsb sy" ::: "memory");
    *p = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void msm_writeb(uint8_t v, uint32_t phys)
{
    volatile uint8_t *p = (volatile uint8_t *)reg(phys & ~3u, 1) + (phys & 3u);
    __asm__ volatile("dsb sy" ::: "memory");
    *p = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* For the shim's spmi.c (hw.h). */
void udelay(uint32_t us)
{
    IODelay(us);
}
