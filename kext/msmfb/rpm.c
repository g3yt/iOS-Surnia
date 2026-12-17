/*
 * The kernel side of rpmcore.c: SMEM and the RPM message RAM through iomap's
 * windows, the RPM's doorbell (APCS IPC bit 0), IOSleep. One user so far
 * (ts.c's bring-up thread, for L16): TODO(rpm) a lock around rpm_ldo_on
 * before a second caller is added.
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

/* Turn a PMIC LDO (ldoa<n>) on at uv microvolts with a load of ma, in both the
 * active and the sleep set (the stock DT's qcom,set = 3). 0 on success. */
int rpm_ldo_on(unsigned ldo, uint32_t uv, uint32_t ma)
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
    if (chan_rc)
        return -1;
    const uint32_t kv[3][2] = { { RPM_KEY_UV, uv }, { RPM_KEY_MA, ma }, { RPM_KEY_SWEN, 1 } };
    for (uint32_t set = RPM_SET_ACTIVE; set <= RPM_SET_SLEEP; set++) {
        int rc = rpm_request(b, &chan, msg_id++, set, RPM_TYPE_LDOA, ldo, kv, 3);
        if (rc) {
            LOG("ldoa%u %u uV %u mA (%s set): %s", ldo, uv, ma, set ? "sleep" : "active", rpm_strerror(rc));
            return -1;
        }
    }
    LOG("ldoa%u: %u uV, %u mA, on (acknowledged)", ldo, uv, ma);
    return 0;
}
