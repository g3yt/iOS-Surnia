/*
 * The modem's processor (Hexagon), started before iOS (docs/MODEM-PLAN.md):
 * only when the boot image carries its firmware in the appended container
 * (make bootimg ... MODEM=fw/modem). It checks its own firmware: its boot ROM
 * runs the small mba.mbn, and that authenticates modem.mdt and the segments.
 * After Linux's qcom_q6v5_mss.c (the msm8916 path). The kext (kext/msmio/
 * modem.c) talks to it afterwards. Runs with the D-cache off.
 */
#include "hw.h"
#include "io.h"
#include "lib.h"
#include "log.h"
#include "payload.h"
#include "soc.h"
#include "smp.h"
#include "wcnsscore.h"
#include "modem.h"

#define MSS_MEM      0x86800000u        /* modem_adsp_region, up to the Wi-Fi firmware's */
#define MSS_MEM_SIZE 0x05500000u
#define MBA_MEM      0x8f000000u        /* free: above the loaded kernel, below fastboot's buffer */
#define META_MEM     0x8f100000u
#define MBA_MAX      0x00100000u

#define Q6           0x04080000u
#define Q6_RESET     (Q6 + 0x014u)
#define Q6_GFMUX     (Q6 + 0x020u)
#define Q6_PWR       (Q6 + 0x030u)
#define RMB          0x04020000u
#define RMB_MBA_IMAGE   (RMB + 0x00u)
#define RMB_PBL_STATUS  (RMB + 0x04u)
#define RMB_COMMAND     (RMB + 0x08u)
#define RMB_STATUS      (RMB + 0x0cu)
#define RMB_META        (RMB + 0x10u)
#define RMB_CODE_START  (RMB + 0x14u)
#define RMB_CODE_LENGTH (RMB + 0x18u)

#define GCC_BOOT_ROM  (GCC_BASE + 0x1300cu)
#define GCC_VOTE      (GCC_BASE + 0x45004u)
#define GCC_MSS_CFG   (GCC_BASE + 0x49000u)
#define GCC_MSS_BIMC  (GCC_BASE + 0x49004u)

/* Strongly ordered memory: whole words, eight at a time. n is rounded up to 32
 * bytes; both ends have the room (segments are at pages, entries padded). */
static void copy_blocks(uint32_t to, uint32_t from, uint32_t n)
{
    for (uint32_t i = 0; i < (n & ~31u); i += 32u)
        __asm__ volatile("ldm %0, {r2-r9}\n\tstm %1, {r2-r9}" :: "r"(from + i), "r"(to + i)
                         : "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "memory");
    for (uint32_t i = n & ~31u; i < n; i += 4u)
        *(volatile uint32_t *)(uintptr_t)(to + i) = *(volatile uint32_t *)(uintptr_t)(from + i);
}

static void zero(uint32_t at, uint32_t end)
{
    for (; at < end && (at & 3u); at++)
        *(volatile uint8_t *)(uintptr_t)at = 0;
    for (; at + 4u <= end; at += 4u)
        *(volatile uint32_t *)(uintptr_t)at = 0;
    for (; at < end; at++)
        *(volatile uint8_t *)(uintptr_t)at = 0;
}

static void set(uint32_t reg, uint32_t bits) { writel(readl(reg) | bits, reg); }

static int clock_on(uint32_t cbcr)
{
    set(cbcr, 1u);
    for (int i = 0; i < 1000; i++) {
        if (!(readl(cbcr) >> 31))
            return 0;
        udelay(1);
    }
    klog(CON_BAD, "modem: clock %08x stays off (%08x)\n", cbcr, readl(cbcr));
    return -1;
}

/* Its status register becomes want (or, want 0, anything); negative values are its errors. */
static int32_t status(uint32_t reg, int32_t want, unsigned ms)
{
    for (unsigned t = 0; t < ms; t++) {
        int32_t v = (int32_t)readl(reg);
        if (v < 0 || (v && (!want || v == want)))
            return v;
        mdelay(1);
    }
    return 0;
}

/* The core's power-up order, from reset to its boot ROM running. */
static void core_start(void)
{
    set(Q6_RESET, 1u << 1 | 1u << 2 | 1u << 0);         /* core and bus reset, stopped */
    set(Q6_PWR, 1u << 21 | 1u << 22);                   /* head switch, LDO bypassed */
    (void)readl(Q6_PWR);
    udelay(2);
    set(Q6_PWR, 1u << 19 | 1u << 16 | 1u << 17 | 1u << 18);     /* memories, then L2 bank by bank */
    set(Q6_PWR, 1u << 2);
    set(Q6_PWR, 1u << 1);
    set(Q6_PWR, 1u << 0);
    writel(readl(Q6_PWR) & ~(1u << 20), Q6_PWR);        /* I/O clamp */
    writel(readl(Q6_RESET) & ~(1u << 1), Q6_RESET);
    set(Q6_GFMUX, 1u << 1);
    writel(readl(Q6_RESET) & ~1u, Q6_RESET);
}

static int find(const struct payload *pl, const char *name, struct payload_entry *e)
{
    for (uint32_t i = 0; i < pl->count; i++)
        if (!payload_entry_at(pl, i, e) && !k_strcmp(e->name, name))
            return 0;
    return -1;
}

static void seg_name(char *name, unsigned i)            /* "modem.b00" */
{
    name[7] = (char)('0' + i / 10u);
    name[8] = (char)('0' + i % 10u);
}

/* Everything there and undamaged? With the cache on: 47 MB of CRC. */
int modem_check(const struct payload *pl)
{
    struct payload_entry e;
    unsigned n = 0;
    for (uint32_t i = 0; i < pl->count; i++) {
        if (payload_entry_at(pl, i, &e) || (k_strncmp(e.name, "modem.", 6) && k_strcmp(e.name, "mba.mbn")))
            continue;
        if (crc32(0, e.data, e.size) != e.crc) {
            klog(CON_BAD, "modem: %s is damaged\n", e.name);
            return -1;
        }
        n++;
    }
    return n > 2 ? 0 : -1;
}

static int start(const struct payload *pl)
{
    static struct wcn_plan p;
    struct payload_entry mba, mdt, e;
    if (find(pl, "mba.mbn", &mba) || find(pl, "modem.mdt", &mdt) || mba.size > MBA_MAX || mdt.size > MBA_MAX)
        return -1;
    int rc = wcn_plan(mdt.data, mdt.size, MSS_MEM, MSS_MEM_SIZE, &p);
    if (rc) {
        klog(CON_BAD, "modem: bad .mdt (%d)\n", rc);
        return -2;
    }
    char name[] = "modem.b00";
    for (unsigned i = 0; i < p.n; i++) {
        seg_name(name, p.seg[i].index);
        if (p.seg[i].file && (find(pl, name, &e) || e.size != p.seg[i].file)) {
            klog(CON_BAD, "modem: %s missing\n", name);
            return -3;
        }
    }
    zero(MBA_MEM, MBA_MEM + MBA_MAX);
    copy_blocks(MBA_MEM, (uint32_t)(uintptr_t)mba.data, mba.size);
    copy_blocks(META_MEM, (uint32_t)(uintptr_t)mdt.data, mdt.size);

    uint32_t r = pil_call(0xau, 2u, 1, 0, 0);           /* TZ: modem reset on, off */
    mdelay(1);
    uint32_t r2 = pil_call(0xau, 2u, 0, 0, 0);
    klog(r | r2 ? CON_BAD : CON_NORMAL, "modem: TZ reset %x %x\n", r, r2);
    if (r | r2)
        return -4;
    udelay(200);
    if (clock_on(GCC_MSS_CFG) || clock_on(GCC_MSS_BIMC))
        return -5;
    set(GCC_VOTE, 1u << 7);                             /* its boot ROM's clock */
    udelay(50);

    writel(MBA_MEM, RMB_MBA_IMAGE);
    core_start();
    int32_t v = status(RMB_PBL_STATUS, 0, 1000);
    klog(v == 1 ? CON_NORMAL : CON_BAD, "modem: boot ROM %x (1 is good)\n", (uint32_t)v);
    if (v != 1)
        return -6;
    v = status(RMB_STATUS, 0, 5000);
    klog(v == 1 || v == 2 ? CON_NORMAL : CON_BAD, "modem: mba %x (1 or 2)\n", (uint32_t)v);
    if (v != 1 && v != 2)
        return -7;
    writel(0, RMB_CODE_LENGTH);
    writel(META_MEM, RMB_META);
    writel(1, RMB_COMMAND);
    v = status(RMB_STATUS, 3, 1000);
    klog(v == 3 ? CON_NORMAL : CON_BAD, "modem: header check %x (3)\n", (uint32_t)v);
    if (v != 3)
        return -8;

    uint32_t total = 0;                                 /* now, not earlier: the mba may clear this memory */
    for (unsigned i = 0; i < p.n; i++) {
        const struct wcn_seg *s = &p.seg[i];
        seg_name(name, s->index);
        if (s->file && !find(pl, name, &e))
            copy_blocks(s->phys, (uint32_t)(uintptr_t)e.data, s->file);
        zero(s->phys + s->file, s->phys + s->mem);
        total += s->mem;
    }
    dsb();
    writel(MSS_MEM, RMB_CODE_START);
    writel(2, RMB_COMMAND);
    writel(total, RMB_CODE_LENGTH);
    v = status(RMB_STATUS, 4, 10000);
    klog(v == 4 ? CON_GOOD : CON_BAD, "modem: firmware check %x (4), %u MB\n", (uint32_t)v, total >> 20);
    return v == 4 ? 0 : -9;
}

_Static_assert(MODEM_STARTED == SMP_MBOX_PHYS + 0xb4u, "the kext reads it there");

int modem_start(const struct payload *pl)
{
    uint32_t t = (uint32_t)timer_us();
    writel(0, MODEM_STARTED);
    if (!pl)
        return -1;
    int rc = start(pl);
    if (rc <= -5)
        pil_call(0xau, 2u, 1, 0, 0);                    /* back into reset */
    else if (!rc)
        writel(MODEM_STARTED_MAGIC, MODEM_STARTED);
    klog(rc ? CON_BAD : CON_GOOD, "modem: %s (%d) after %u ms\n", rc ? "not started" : "running", rc,
         ((uint32_t)timer_us() - t) / 1000u);
    return rc;
}
