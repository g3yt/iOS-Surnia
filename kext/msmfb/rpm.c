/*
 * The kernel side of rpmcore.c: SMEM and the RPM message RAM through iomap's
 * windows, the RPM's doorbell (APCS IPC bit 0), IOSleep. Users: ts.c's
 * bring-up thread (L16) and the SD driver (sdhc.c: an L11/L12 power cycle),
 * on different threads, so requests hold the PMIC lock (iomap.c's SPMI
 * mutex; nothing here takes it again).
 */
#include "kern.h"
#include "iomap.h"
#include "msmfb.h"
#include "rpmcore.h"
#include "soc.h"

#define LOG(fmt, ...) IOLog("msmrpm: " fmt "\n", ##__VA_ARGS__)

static void rpm_ring(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
    msm_writel(APCS_IPC_RPM_BIT, APCS_IPC_INTERRUPT);
}

static void rpm_sleep(unsigned ms)
{
    IOSleep(ms);
}

static void bus_wr(uint32_t phys, uint32_t v)
{
    msm_writel(v, phys);
}

static const struct rpm_bus bus = {
    msm_readl, bus_wr, rpm_ring, rpm_sleep, SMEM_BASE, SMEM_SIZE, RPM_MSG_RAM_BASE, RPM_MSG_RAM_SIZE,
};

static struct smd_chan chan;
static int chan_rc = 1; /* 1: not opened yet */
static uint32_t msg_id = 1;

void spmi_lock(void);
void spmi_unlock(void);

/* Opens rpm_requests once; 0 when it is open. */
static int chan_ready(void)
{
    const struct rpm_bus *b = &bus;
    if (chan_rc == 1) {
        chan_rc = smd_find(b, "rpm_requests", 15, &chan);
        if (!chan_rc) {
            LOG("rpm_requests: %s info, FIFOs %x bytes at %08x/%08x; RPM side state %u",
                chan.word ? "word" : "byte", chan.fifo_size, chan.tx_fifo, chan.rx_fifo,
                smd_get(b, &chan, 1, SMD_STATE));
            chan_rc = smd_open(b, &chan, 1000);
        }
        if (chan_rc) {
            LOG("cannot open rpm_requests: %s (our state %u, RPM's %u)", rpm_strerror(chan_rc),
                chan.tx_info ? smd_get(b, &chan, 0, SMD_STATE) : 0,
                chan.tx_info ? smd_get(b, &chan, 1, SMD_STATE) : 0);
            return -1;
        }
        LOG("rpm_requests open");
    }
    return chan_rc ? -1 : 0;
}

/* A PMIC LDO (ldoa<n>) on or off at uv microvolts with a load of ma, in both
 * the active and the sleep set (the stock DT's qcom,set = 3). */
static int ldo_locked(unsigned ldo, uint32_t uv, uint32_t ma, int on)
{
    const struct rpm_bus *b = &bus;
    if (chan_ready())
        return -1;
    const uint32_t kv[3][2] = { { RPM_KEY_UV, uv }, { RPM_KEY_MA, ma }, { RPM_KEY_SWEN, on ? 1u : 0u } };
    for (uint32_t set = RPM_SET_ACTIVE; set <= RPM_SET_SLEEP; set++) {
        int rc = rpm_request(b, &chan, msg_id++, set, RPM_TYPE_LDOA, ldo, kv, 3);
        if (rc) {
            LOG("ldoa%u %u uV %u mA (%s set): %s", ldo, uv, ma, set ? "sleep" : "active", rpm_strerror(rc));
            return -1;
        }
    }
    LOG("ldoa%u: %u uV, %u mA, %s (acknowledged)", ldo, uv, ma, on ? "on" : "off");
    return 0;
}

/* One request in the active set (n key/value pairs, n <= 4): the GPU's
 * CX/MX corner votes (kext/msmaudio/gpu.c, by address). 0 or -1. */
int rpm_vote(uint32_t type, uint32_t id, const uint32_t (*kv)[2], unsigned n)
{
    spmi_lock();
    int rc = chan_ready() ? -1 : rpm_request(&bus, &chan, msg_id++, RPM_SET_ACTIVE, type, id, kv, n);
    spmi_unlock();
    if (rc)
        LOG("vote %08x/%u: %s", type, id, rc == -1 ? "no channel" : rpm_strerror(rc));
    return rc ? -1 : 0;
}

int rpm_ldo(unsigned ldo, uint32_t uv, uint32_t ma, int on)
{
    spmi_lock();
    int rc = ldo_locked(ldo, uv, ma, on);
    spmi_unlock();
    return rc;
}
