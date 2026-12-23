/*
 * The Wi-Fi/Bluetooth processor's firmware, handed to TrustZone (docs/
 * WIFI-PLAN.md, step 3): only when the payload carries "wcnss.mdt" and its
 * "wcnss.bNN" segments (make bootimg ... WCNSS=fw/wcnss). PAS init_image,
 * mem_setup, then the segments into their 6 MB. The kext (wcnss.c) powers the
 * radio and has TZ check and start it. After mainline's qcom_scm.c,
 * mdt_loader.c and gcc-msm8916.c. Runs with the D-cache off.
 */
#include "hw.h"
#include "io.h"
#include "lib.h"
#include "log.h"
#include "payload.h"
#include "soc.h"
#include "smp.h"
#include "wcnsscore.h"

#define SCM_PIL(cmd)     (0x02000200u | (cmd))   /* SMC32, SIP owner, service 2 */
#define CRYPTO_CMD       (GCC_BASE + 0x16004u)
#define CRYPTO_CFG       (GCC_BASE + 0x16008u)
#define CRYPTO_VOTE      (GCC_BASE + 0x45004u)   /* bits 0-2: ahb, axi, core */

/* Also the modem's reset (modem.c). */
uint32_t pil_call(uint32_t cmd, uint32_t arginfo, uint32_t a, uint32_t b, uint32_t c)
{
    register uint32_t r0 __asm__("r0") = 0, r1 __asm__("r1") = 0, r2 __asm__("r2"), r3 __asm__("r3");
    register uint32_t r4 __asm__("r4"), r5 __asm__("r5"), r6 __asm__("r6") = 0;
    for (int t = 0; t < 1000; t++) {
        r0 = SCM_PIL(cmd);
        r1 = arginfo;
        r2 = a;
        r3 = b;
        r4 = c;
        r5 = 0;
        __asm__ volatile(".arch_extension sec\n\tdsb sy\n\tsmc #0"
                         : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6)
                         :: "ip", "lr", "memory", "cc");
        if (r0 != 1u && r0 != 0xfffffff4u)      /* interrupted (session in r6), or busy */
            break;
        if (r0 != 1u)
            r6 = 0;
    }
    return r0 ? r0 : r1;    /* the call's own error, then the service's answer */
}

_Static_assert(WCN_STAGED == SMP_MBOX_PHYS + 0xb0u, "the kext reads it there");

/* 0: staged; the first word of the shim's wcnss mailbox says so to the kext. */
int wcnss_stage(uint32_t payload_base, uint32_t payload_size)
{
    static uint8_t meta[8192] __attribute__((aligned(4096)));
    struct payload pl;
    struct payload_entry e;
    struct wcn_plan p;
    writel(0, WCN_STAGED);
    /* The CRCs were checked by load_payload, with the cache on. */
    if (!payload_size || payload_open(&pl, (const void *)(uintptr_t)payload_base, payload_size) ||
        payload_lookup(&pl, "wcnss.mdt", &e))
        return -1;
    int rc = e.size <= sizeof meta ? wcn_plan(e.data, e.size, WCN_MEM_BASE, WCN_MEM_SIZE, &p) : WCN_EROOM;
    if (rc) {
        klog(CON_BAD, "wcnss: bad .mdt (%d)\n", rc);
        return rc;
    }
    k_memcpy(meta, e.data, e.size);

    writel((readl(CRYPTO_CFG) & ~0x71fu) | 0x113u, CRYPTO_CFG);      /* GPLL0 / 10 = 80 MHz */
    writel(readl(CRYPTO_CMD) | 1u, CRYPTO_CMD);
    for (int i = 0; i < 500 && (readl(CRYPTO_CMD) & 1u); i++)
        udelay(1);
    writel(readl(CRYPTO_VOTE) | 7u, CRYPTO_VOTE);
    udelay(50);

    uint32_t r = pil_call(1, 0x82u, WCN_PAS_ID, (uint32_t)(uintptr_t)meta, 0);   /* (value, read-write buffer) */
    klog(r ? CON_BAD : CON_NORMAL, "wcnss: TZ init_image %x\n", r);
    if (r)
        return -10;
    r = pil_call(2, 3u, WCN_PAS_ID, WCN_MEM_BASE, p.size);
    klog(r ? CON_BAD : CON_NORMAL, "wcnss: TZ mem_setup %x\n", r);
    if (r)
        return -11;
    for (unsigned i = 0; i < p.n; i++) {
        const struct wcn_seg *s = &p.seg[i];
        char name[] = "wcnss.b00";
        name[7] = (char)('0' + s->index / 10u);
        name[8] = (char)('0' + s->index % 10u);
        if (s->file && (payload_lookup(&pl, name, &e) || e.size != s->file)) {
            klog(CON_BAD, "wcnss: %s missing or damaged\n", name);
            return -12;
        }
        k_memset((void *)(uintptr_t)s->phys, 0, s->mem);
        if (s->file)
            k_memcpy((void *)(uintptr_t)s->phys, e.data, s->file);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    writel(0, WCN_NV);
    if (!payload_lookup(&pl, "wcnss.nv", &e) && e.size <= WCN_NV_MAX - 4u) {
        k_memcpy((void *)(uintptr_t)(WCN_NV + 4u), e.data, e.size);
        writel(e.size, WCN_NV);
    }
    writel(0, WCN_NET);
    if (!payload_lookup(&pl, "wcnss.net", &e) && e.size == WCN_NET_LEN)
        k_memcpy((void *)(uintptr_t)WCN_NET, e.data, e.size);
    writel(WCN_STAGED_MAGIC, WCN_STAGED);
    klog(CON_GOOD, "wcnss: %u segments staged, entry %08x\n", p.n, p.entry);
    return 0;
}
