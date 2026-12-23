/*
 * Starting the Wi-Fi/Bluetooth processor (docs/WIFI-PLAN.md, step 3): for iOS
 * with `make WIFI=1`, or as a test that resets the phone to fastboot when it is done: `make WCN=1`, booted
 * with msmsd=0 (no storage; with storage it resets when the root is mounted) and the firmware in the payload (WCNSS=fw/wcnss),
 * which the shim has already handed to TrustZone (shim/src/wcnss.c). Here:
 * pins, supplies, the radio's clock and reset, TZ's auth_and_reset, then the
 * firmware's SMD channels and its version. Everything goes to ramoops as
 * "WCNSS:" lines. #included at the end of gpu.c.
 */
#ifndef WIFI                /* WCN=1 tests Wi-Fi, WCN=2 Bluetooth; both at once do not fit the slot */
#if WCN == 2
#define BT_TEST
#else
#define WLAN_TEST
#endif
#endif
#include "rpmcore.h"
#include "wcnsscore.h"
uint32_t msm_readl(uint32_t phys);
void msm_writel(uint32_t v, uint32_t phys);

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
    if (wcn_item(b, 13, &tbl, &size))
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

/* The next WCNSS_CTRL message of one type; others are logged and passed over. */
static int wc_expect(const struct rpm_bus *b, const struct smd_chan *c, uint8_t *m, uint32_t type, unsigned ms,
                     struct wcn_event *e)
{
    for (int k = 0; k < 8; k++) {
        int n = wcn_recv(b, c, m, WCN_NV_PKT_MAX, ms);
        if (n < 0)
            return n;
        if (wcn_parse(m, (uint32_t)n, e))
            return WCN_EFORMAT;
        if (e->type == type)
            return 0;
        wc_log("other message", (int)e->type);
    }
    return WCN_ETIMEOUT;
}

#include "wlan.c"
#ifndef WLAN_TEST
#include "bt.c"
#endif

/* Bluetooth: HCI commands on their own channel, events back on the same. The
 * address is made up like the Wi-Fi one, and set as Linux does (btqcomsmd). */
static int wc_bluetooth(const struct rpm_bus *b, uint8_t *m)
{
    static const uint8_t cmds[3][12] = { { 0x0b, 0xfc, 9, 1, 2, 6, 0x02, 0x4e, 0x52, 0x55, 0x53, 0x02 },
                                         { 0x03, 0x0c, 0 }, { 0x01, 0x10, 0 } };    /* Reset, Read Local Version */
    struct smd_chan c;
    char l[128];
    int rc;
    for (int t = 0; (rc = wcn_find(b, "APPS_RIVA_BT_CMD", &c)) && t < 50; t++)
        IOSleep(100);                       /* it comes some time after the calibration file */
    if (rc || (rc = smd_open(b, &c, 3000))) {
        wc_log("the Bluetooth channel did not open", rc);
        return rc;
    }
    for (int k = 0; k < 3; k++) {
        if ((rc = wcn_send(b, &c, cmds[k], 3u + cmds[k][2], 100)) || (rc = wcn_recv(b, &c, m, 260, 3000)) < 0) {
            wc_log("no Bluetooth answer", rc);
            return rc;
        }
        int at = snprintf(l, sizeof l, "WCNSS: Bluetooth event, %d bytes:", rc);
        for (int i = 0; i < rc && i < 16; i++)
            at += snprintf(l + at, sizeof l - (uint32_t)at, " %02x", m[i]);
        snprintf(l + at, sizeof l - (uint32_t)at, "\n");
        gpu_ramlog(l);
    }
#ifndef WLAN_TEST
    if ((rc = bt_start(b, &c)))
        wc_log("Bluetooth did not start", rc);
#ifdef BT_TEST
    else
        bt_test();
#endif
#endif
    return rc;
}

/* Wi-Fi: the calibration file again on this channel, as Linux does, and the
 * firmware's MAC layer started (it answers with its versions); then a scan. */
static int wc_wlan(const struct rpm_bus *b, uint8_t *m, const uint8_t *nv, uint32_t nv_len)
{
    struct smd_chan c;
    char l[200];
    int rc = wcn_find(b, "WLAN_CTRL", &c);
    if (rc || (rc = smd_open(b, &c, 3000))) {
        wc_log("WLAN_CTRL did not open", rc);
        return rc;
    }
    for (uint32_t q = 0, n; (n = wlan_nv_req(m, nv, nv_len, q)); q++)
        if ((rc = wl_ask(b, &c, m, n, "calibration"))) {
            wc_log("Wi-Fi calibration, status", rc);
            break;
        }
    if ((rc = wcn_send(b, &c, m, wlan_start_req(m), 1000))) {
        wc_log("Wi-Fi start not taken", rc);
        return rc;
    }
    for (int k = 0; k < 8; k++) {
        if ((rc = wcn_recv(b, &c, m, WCN_NV_PKT_MAX, 5000)) < 0) {
            wc_log("no Wi-Fi answer", rc);
            return rc;
        }
        uint32_t type = (uint32_t)m[0] | (uint32_t)m[1] << 8;
        if (type != 1u || rc < 16 + 128) {                  /* START_RSP */
            snprintf(l, sizeof l, "WCNSS: Wi-Fi message %u, %d bytes\n", type, rc);
            gpu_ramlog(l);
            continue;
        }
        m[16 + 63] = m[16 + 127] = 0;
        snprintf(l, sizeof l, "WCNSS: Wi-Fi started: status %u, %u stations, %u networks, API %u.%u.%u.%u, \"%s\", \"%s\"\n",
                 (uint32_t)m[8] | (uint32_t)m[9] << 8, m[10], m[11], m[15], m[14], m[13], m[12], (char *)m + 16 + 64,
                 (char *)m + 16);
        gpu_ramlog(l);
        rc = m[8] | m[9];
        return rc ? rc : wl_run(b, &c, m);
    }
    return WCN_ETIMEOUT;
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
    for (int t = 0; (rc = wcn_find(&b, "WCNSS_CTRL", &c)); t++) {
        wc_channels(&b);
        if (t % 20 == 0) {      /* the firmware's own entry, item 451: "$SMP", ..., "slave-kernel", bits */
            uint32_t p, n;
            if (!wcn_item(&b, 451, &p, &n) && n >= 40u) {
                snprintf(l, sizeof l, "WCNSS: SMP2P %08x %08x %08x %08x, value %08x\n", msm_readl(p), msm_readl(p + 4u),
                         msm_readl(p + 8u), msm_readl(p + 12u), msm_readl(p + 36u));
                gpu_ramlog(l);
            }
        }
        if (t >= 100) {
            wc_log("no WCNSS_CTRL channel after 10 s", rc);
            return rc;
        }
        IOSleep(100);
    }
    wc_channels(&b);
    static uint8_t m[WCN_NV_PKT_MAX];
    if ((rc = smd_open(&b, &c, 3000)) || (rc = wcn_send(&b, &c, m, wcn_version_req(m), 100))) {
        wc_log("WCNSS_CTRL did not open", rc);
        return rc;
    }
    struct wcn_event e;
    if ((rc = wc_expect(&b, &c, m, WCN_VERSION_RESP, 3000, &e))) {
        wc_log("no version answer", rc);
        return rc;
    }
    snprintf(l, sizeof l, "WCNSS: RUNNING, firmware version %u.%u %u.%u\n", e.version[0], e.version[1], e.version[2],
             e.version[3]);
    gpu_ramlog(l);

    /* The calibration file. Its first word is a bitmap the stock driver does
     * not send either (its byte count on the channel says so too). */
    const uint8_t *nv = (const uint8_t *)ml_io_map(WCN_NV, WCN_NV_MAX);
    uint32_t len = *(const volatile uint32_t *)nv, n;
    if (len <= 4u || len > WCN_NV_MAX - 4u) {
        gpu_ramlog("WCNSS: no calibration file\n");
        return -4;
    }
    uint8_t *copy = (uint8_t *)IOMalloc(WCN_NV_MAX);     /* a test: not freed */
    if (!copy)
        return -5;
    for (uint32_t i = 0; i < len; i += 4u)      /* device memory: words only */
        *(uint32_t *)(void *)(copy + i) = *(const volatile uint32_t *)(const void *)(nv + 4u + i);
    for (uint32_t q = 0; (n = wcn_nv_req(m, copy + 4, len - 4u, q)); q++)
        if ((rc = wcn_send(&b, &c, m, n, 1000))) {
            wc_log("calibration piece not taken", rc);
            return rc;
        }
    if ((rc = wc_expect(&b, &c, m, WCN_NV_RESP, 5000, &e))) {
        wc_log("no answer to the calibration file", rc);
        return rc;
    }
    wc_log("calibration taken, status (1 done, 2 cold boot goes on)", e.status);
    if (e.status == 2)
        wc_log("cold boot calibration complete", wc_expect(&b, &c, m, WCN_CBC_COMPLETE, 10000, &e));
    wc_channels(&b);
    rc = wc_bluetooth(&b, m);
    wc_channels(&b);
#ifdef BT_TEST
    if (!rc)
        return 0;
#endif
    int rw = wc_wlan(&b, m, copy + 4, len - 4u);
    return rc ? rc : rw;
}

/* The kernel's lock on its list of network interfaces, a static one without a
 * symbol (Makefile: AUDIO_EXTRA). bsd_init sets it up 59 s after the kexts
 * start; its third word is 0x22 from then on. ifnet_allocate before that panics
 * ("mtx", the first run under iOS). A fixed time does not do: the clock runs
 * from the bootloader's start, so it counts the time spent in fastboot. */
extern volatile uint32_t dlil_ifnet_lock[], rootvnode;

static void wc_wait_ready(void)
{
    while (dlil_ifnet_lock[2] != 0x22u)
        IOSleep(200);
    wc_log("the kernel's networking is up, ms", (int)wd_ms());
    IOSleep(5000);                              /* the rest of it; core 1 */
}

static void wc_thread(void *arg, int wr)
{
    (void)arg;
    (void)wr;
#ifdef WIFI                                     /* for iOS, for good */
    wc_wait_ready();
    wc_log("done", wc_go());
    for (;;)
        IOSleep(60000);
#else
    volatile uint32_t *imem = (volatile uint32_t *)ml_io_map(0x08600000u, 0x1000);
    imem[0x65c / 4] = 0x77665500u;              /* LK: fastboot */
    volatile uint32_t *hold = (volatile uint32_t *)ml_io_map(0x004ab000u, 0x1000);
    gs_deadline = wd_ms() + 150000u;            /* watch.c: reset by then, 20 s after a core dies, or */
    gs_root = &rootvnode;                       /* as soon as the root is mounted (read-only at first) */
    gs_hold = hold;
    __asm__ volatile("dsb sy" ::: "memory");
    wc_wait_ready();
    wc_log("done", wc_go());
    IOSleep(500);
    hold[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static void wcn_start(void)
{
    void *th = 0;
    kernel_thread_start(wc_thread, 0, &th);
}
