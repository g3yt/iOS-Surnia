/*
 * Starting the Wi-Fi/Bluetooth processor (docs/WIFI-PLAN.md, step 3), as a
 * test that resets the phone to fastboot when it is done: `make WCN=1`, booted
 * with msmsd=0 (no storage) and the firmware in the payload (WCNSS=fw/wcnss),
 * which the shim has already handed to TrustZone (shim/src/wcnss.c). Here:
 * pins, supplies, the radio's clock and reset, TZ's auth_and_reset, then the
 * firmware's SMD channels and its version. Everything goes to ramoops as
 * "WCNSS:" lines. #included at the end of gpu.c.
 */
#include "rpmcore.h"
#include "wcnsscore.h"
uint32_t msm_readl(uint32_t phys);
void msm_writel(uint32_t v, uint32_t phys);

#define WC_RESULT_MS  97000u    /* after core 1 has started (about 84 s) */
#define APCS_IPC      0x0b011008u
#define RPM_CLKA      0x616b6c63u   /* "clka": PMIC clock buffers */
static volatile uint32_t *wc_pmu;

static void wc_log(const char *what, int rc)
{
    char b[96];
    snprintf(b, sizeof b, "WCNSS: %s: %d\n", what, rc);
    gpu_ramlog(b);
}

static uint32_t wc_rd(uint32_t a) { return a - WCN_PMU_BASE < 0x2000u ? wc_pmu[(a - WCN_PMU_BASE) / 4u] : msm_readl(a); }
static void wc_wr(uint32_t a, uint32_t v)
{
    if (a - WCN_PMU_BASE < 0x2000u)
        wc_pmu[(a - WCN_PMU_BASE) / 4u] = v;
    else
        msm_writel(v, a);
    __asm__ volatile("dsb sy" ::: "memory");
}
static void wc_nap(unsigned ms) { IOSleep(ms); }
static void wc_ring(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
    msm_writel(WCN_IPC_SMD, APCS_IPC);
}

static uint32_t wc_smc(uint32_t fn, uint32_t info, uint32_t a, uint32_t *out)
{
    register uint32_t r0 __asm__("r0") = fn;
    register uint32_t r1 __asm__("r1") = info;
    register uint32_t r2 __asm__("r2") = a;
    register uint32_t r3 __asm__("r3") = 0;
    register uint32_t r4 __asm__("r4") = 0;
    register uint32_t r5 __asm__("r5") = 0;
    register uint32_t r6 __asm__("r6") = 0;
    for (int t = 0; t < 1000; t++) {
        __asm__ volatile(".arch_extension sec\n\tsmc #0"
                         : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6)
                         :: "ip", "lr", "memory", "cc");
        if (r0 != 1u)               /* 1: interrupted; call again with the session in r6 */
            break;
        r0 = fn;
        r1 = info;
        r2 = a;
        r3 = r4 = r5 = 0;
    }
    *out = r1;
    return r0;
}

static int wc_supply(uint32_t type, uint32_t id, uint32_t uv, uint32_t ma)
{
    const uint32_t kv[3][2] = { { RPM_KEY_SWEN, 1 }, { RPM_KEY_UV, uv }, { RPM_KEY_MA, ma } };
    return rpm_vote(type, id, kv, 3);
}

/* The channels the firmware has made on our edge, once each. */
static void wc_channels(const struct rpm_bus *b)
{
    static char seen[64];
    uint32_t tbl, size;
    if (smem_item(b, 13, &tbl, &size))
        return;
    for (uint32_t i = 0; i < 64u && 32u * i < size; i++) {
        uint32_t w[8];
        for (int k = 0; k < 8; k++)
            w[k] = msm_readl(tbl + 32u * i + 4u * (uint32_t)k);
        if (!w[7] || (w[6] & 0xffu) != WCN_SMD_EDGE || seen[i])
            continue;
        seen[i] = 1;
        char name[21], l[96];
        for (int k = 0; k < 20; k++)
            name[k] = (char)(w[k / 4] >> 8 * (k & 3));
        name[20] = 0;
        snprintf(l, sizeof l, "WCNSS: channel %u \"%s\" flags %x\n", w[5], name, w[6]);
        gpu_ramlog(l);
    }
}

static int wc_go(void)
{
    static const struct rpm_bus b = { wc_rd, wc_wr, wc_ring, wc_nap, 0x86300000u, 0x100000u, 0x60000u, 0x8000u };
    static const struct wcn_bus pmu = { wc_rd, wc_wr, wc_nap };
    char l[128];
    int rc;
    volatile uint32_t *page = (volatile uint32_t *)ml_io_map(WCN_STAGED & ~4095u, 0x1000);
    if (page[(WCN_STAGED & 4095u) / 4u] != WCN_STAGED_MAGIC) {
        gpu_ramlog("WCNSS: the shim did not stage the firmware\n");
        return -1;
    }
    volatile uint32_t *pins = (volatile uint32_t *)ml_io_map(0x01028000u, 0x5000);  /* TLMM, GPIO 40-44 */
    for (uint32_t n = 0; n < 5; n++)
        pins[n * 0x400u] = 0x87u;           /* function 1, 6 mA, pull-up */
    if ((rc = wc_supply(RPM_LDOA, 7, 1800000, 18)) || (rc = wc_supply(RPM_SMPA, 3, 1300000, 100)) ||
        (rc = wc_supply(RPM_LDOA, 5, 1800000, 100)) || (rc = wc_supply(RPM_LDOA, 9, 3300000, 515))) {
        wc_log("a supply was refused", rc);
        return rc;
    }
    const uint32_t on[1][2] = { { RPM_KEY_SWEN, 1 } };
    if ((rc = rpm_vote(RPM_CLKA, 5, on, 1))) {
        wc_log("the radio clock was refused", rc);
        return rc;
    }
    IOSleep(5);
    wc_pmu = (volatile uint32_t *)ml_io_map(WCN_PMU_BASE, 0x3000);
    snprintf(l, sizeof l, "WCNSS: supplies and clock on; PMU cfg %08x spare %08x\n", wc_rd(WCN_PMU_CFG), wc_rd(WCN_SPARE));
    gpu_ramlog(l);
    if ((rc = wcn_iris(&pmu, 100))) {
        wc_log("the radio chip did not reset", rc);
        return rc;
    }
    gpu_ramlog("WCNSS: radio reset; calling TrustZone\n");
    uint32_t r1 = 0, r0 = wc_smc(0x02000205u, 1, WCN_PAS_ID, &r1);
    snprintf(l, sizeof l, "WCNSS: auth_and_reset %x, result %x\n", r0, r1);
    gpu_ramlog(l);
    if (r0 || r1)
        return -2;
    struct smd_chan c;
    for (int t = 0; (rc = smd_find(&b, "WCNSS_CTRL", WCN_SMD_EDGE, &c)); t++) {
        wc_channels(&b);
        if (t >= 100) {
            wc_log("no WCNSS_CTRL channel after 10 s", rc);
            return rc;
        }
        IOSleep(100);
    }
    wc_channels(&b);
    uint32_t w[16];
    if ((rc = smd_open(&b, &c, 3000)) || (rc = smd_send(&b, &c, w, wcn_version_req((uint8_t *)w)))) {
        wc_log("WCNSS_CTRL did not open", rc);
        return rc;
    }
    struct wcn_event e;
    rc = smd_recv(&b, &c, w, sizeof w, 3000);
    if (rc < 0 || wcn_parse((const uint8_t *)w, (uint32_t)rc, &e) || e.type != WCN_VERSION_RESP) {
        wc_log("no version answer", rc);
        return -3;
    }
    snprintf(l, sizeof l, "WCNSS: RUNNING, firmware version %u.%u %u.%u\n", e.version[0], e.version[1], e.version[2],
             e.version[3]);
    gpu_ramlog(l);
    IOSleep(2000);
    wc_channels(&b);
    return 0;
}

static void wc_thread(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    while (wd_ms() < WC_RESULT_MS - 10000u)
        IOSleep(200);
    volatile uint32_t *imem = (volatile uint32_t *)ml_io_map(0x08600000u, 0x1000);
    imem[0x65c / 4] = 0x77665500u;              /* LK: fastboot */
    gs_deadline = WC_RESULT_MS + 40000u;        /* watch.c: reset by then, or 20 s after a core dies */
    volatile uint32_t *hold = (volatile uint32_t *)ml_io_map(0x004ab000u, 0x1000);
    gs_hold = hold;
    __asm__ volatile("dsb sy" ::: "memory");
    while (wd_ms() < WC_RESULT_MS)
        IOSleep(200);
    wc_log("done", wc_go());
    IOSleep(500);
    hold[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void wcn_start(void)
{
    void *th = 0;
    kernel_thread_start(wc_thread, 0, &th);
}
