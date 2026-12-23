/*
 * Talking to the modem (docs/MODEM-PLAN.md), if the shim started it: its
 * message channel "IPCRTR" in shared memory, the file service it needs, and
 * for now a few questions whose answers go to the log: which services there
 * are, is there a SIM, a network, how many satellites. Never what identifies
 * the phone, its owner or its place (numbers of the phone and SIM, operator,
 * cell, position): those are not logged.
 *
 * The modem's settings are read from copies on the card, /private/var/
 * surnia-modem/{modemst1,modemst2,fsc,fsg} (tools/android/modemst.py), and
 * written back there. The originals in the phone's own memory are not touched.
 */
#include "kern.h"
#include "msmio.h"
#include "rpmcore.h"
#include "wcnsscore.h"
#include "ipccore.h"
#include "modem.h"

#define LOG(fmt, ...) IOLog("msmmdm: " fmt "\n", ##__VA_ARGS__)

struct vnode;
int vnode_open(const char *path, int fmode, int cmode, int flags, struct vnode **vpp, void *ctx) KSYM("vnode_open");
int vnode_close(struct vnode *vp, int flags, void *ctx) KSYM("vnode_close");
void *vfs_context_current(void) KSYM("vfs_context_current");
void *vfs_context_ucred(void *ctx) KSYM("vfs_context_ucred");
void *vfs_context_proc(void *ctx) KSYM("vfs_context_proc");
int vn_rdwr(int rw, struct vnode *vp, void *base, int len, int64_t off, int seg, int ioflg, void *cred, int *resid,
            void *p) KSYM("vn_rdwr");
extern volatile uint32_t rootvnode;

#define APCS_IPC   0x0b011008u
#define IPC_SMD    (1u << 12)           /* dt13: qcom,smd-modem, qcom,smd-irq-bitmask */
#define SHM        0x86700000u          /* rmtfs_sharedmem */
#define SHM_SIZE   0x000e0000u

static uint32_t bus_rd(uint32_t a) { return msm_readl(a); }
static void bus_wr(uint32_t a, uint32_t v)
{
    msm_writel(v, a);
    __asm__ volatile("dsb sy" ::: "memory");
}
static void bus_ring(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
    msm_writel(IPC_SMD, APCS_IPC);
}
static void bus_nap(unsigned ms) { IOSleep(ms); }
static const struct rpm_bus bus = { bus_rd, bus_wr, bus_ring, bus_nap, 0x86300000u, 0x100000u, 0x60000u, 0x8000u };

static struct smd_chan chan;
static struct ipc ip;
static volatile uint32_t *shm;

/* ---- the settings' copies ---- */

static struct vnode *files[FS_FILES];
static uint32_t bounce[4096];

static int fs_open(void *c, unsigned f)
{
    char path[64];
    snprintf(path, sizeof path, "/private/var/surnia-modem/%s", fs_name[f]);
    if (files[f])
        return 0;
    int rc = vnode_open(path, 3 /* FREAD FWRITE */, 0, 0, &files[f], vfs_context_current());
    if (rc) {
        files[f] = 0;
        LOG("no %s on the card (%d); see docs/MODEM-PLAN.md", fs_name[f], rc);
    }
    return rc;
}

static int fs_io(void *c, unsigned f, int write, uint32_t sector, uint32_t phys, uint32_t n)
{
    void *ctx = vfs_context_current();
    volatile uint32_t *m = shm + (phys - SHM) / 4u;
    if (!files[f] || (phys & 3u))
        return -1;
    while (n) {
        uint32_t k = n < sizeof bounce / FS_SECTOR ? n : sizeof bounce / FS_SECTOR, words = k * FS_SECTOR / 4u;
        int left = 0;
        if (write)
            for (uint32_t i = 0; i < words; i++)
                bounce[i] = m[i];
        int rc = vn_rdwr(write, files[f], bounce, (int)(k * FS_SECTOR), (int64_t)sector * FS_SECTOR, 2 /* UIO_SYSSPACE */,
                         1 /* IO_UNIT */, vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
        if (rc || left) {
            LOG("%s: %s sector %u: %d, %d bytes left", fs_name[f], write ? "write" : "read", sector, rc, left);
            return -1;
        }
        if (!write)
            for (uint32_t i = 0; i < words; i++)
                m[i] = bounce[i];
        m += words;
        sector += k;
        n -= k;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

static int ipc_send(void *c, const uint8_t *pkt, uint32_t len)
{
    int rc = wcn_send(&bus, &chan, pkt, len, 200);
    if (rc)
        LOG("a message was not taken (%d)", rc);
    return rc;
}

/* ---- answers ---- */

enum { NAS_SIGNAL = 0x20, NAS_SERVING = 0x24, UIM_STATUS = 0x2f, DMS_MODE = 0x2d,
       LOC_EVENTS = 0x21, LOC_START = 0x22, LOC_STOP = 0x23, LOC_POSITION = 0x24, LOC_SATELLITES = 0x25 };

static int gps_state;                   /* 0 off, 1 searching, 2 found, 3 ended */
static unsigned gps_seen = ~0u;

static void answer(void *c, uint32_t service, unsigned kind, unsigned msg, unsigned txn, const uint8_t *p, uint32_t len)
{
    static uint32_t last[5];            /* a line only when something changed */
    uint32_t n = 0, now;
    const uint8_t *v;
    if (kind == QMI_RESPONSE && qmi_result(p, len)) {
        LOG("service %u, message %02x: error %d", service, msg, qmi_result(p, len));
        return;
    }
    if (service == QMI_DMS && msg == DMS_MODE && (v = qmi_tlv(p, len, 1, &n)) && n == 1) {
        if ((now = v[0] + 1u) != last[0])
            LOG("operating mode %u (0 online, 1 low power)", v[0]);
        last[0] = now;
    } else if (service == QMI_UIM && msg == UIM_STATUS && (v = qmi_tlv(p, len, 0x10, &n)) && n >= 15) {
        now = 1u << 24 | (uint32_t)v[9] << 16 | (n >= 17 && v[14] ? (uint32_t)v[15] << 8 | v[16] : 0);
        if (now != last[1])
            LOG("SIM: card state %u (0 absent, 1 present, 2 error), application type %u (2 USIM), state %u (7 ready)", v[9],
                now >> 8 & 0xffu, now & 0xffu);
        last[1] = now;
    } else if (service == QMI_NAS && msg == NAS_SERVING && (v = qmi_tlv(p, len, 1, &n)) && n >= 5) {
        now = 1u << 24 | (uint32_t)v[0] << 16 | (uint32_t)v[1] << 8 | v[2];
        if (now != last[2])
            LOG("network: registration %u (1 registered, 2 searching, 3 denied), calls %u, data %u (1 attached), radio %u", v[0],
                v[1], v[2], v[4] && n > 5 ? v[5] : 0);
        last[2] = now;
    } else if (service == QMI_NAS && msg == NAS_SIGNAL && (v = qmi_tlv(p, len, 1, &n)) && n == 2) {
        now = 0x100u | v[0] >> 3;       /* 8 dB steps */
        if (now != last[3])
            LOG("signal %d dBm, radio %u (4 GSM, 5 UMTS, 8 LTE)", (int8_t)v[0], v[1]);
        last[3] = now;
    } else if (service == QMI_LOC && kind == QMI_INDICATION && msg == LOC_SATELLITES) {
        if ((v = qmi_tlv(p, len, 0x10, &n)) && n && v[0] != gps_seen)
            LOG("GPS: %u satellites", gps_seen = v[0]);
    } else if (service == QMI_LOC && kind == QMI_INDICATION && msg == LOC_POSITION) {
        v = qmi_tlv(p, len, 1, &n);     /* 0 success, 1 in progress */
        if (v && n == 4 && !v[0] && qmi_tlv(p, len, 0x10, &n) && n == 8 && gps_state == 1) {
            LOG("GPS: position found");
            gps_state = 2;
        }
    }
}

static uint32_t uptime(void)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns >> 20) / 954u;         /* seconds, near enough */
}

static void gps(int on)
{
    static const uint8_t mask[8] = { 3 }, session = 1, one[4] = { 1 };
    uint8_t t[32];
    if (on)
        qmi_ask(&ip, QMI_LOC, LOC_EVENTS, t, qmi_put(t, 0, 1, mask, 8));    /* positions, satellites */
    uint32_t at = qmi_put(t, 0, 1, &session, 1);
    if (on) {
        at = qmi_put(t, at, 0x10, one, 4);                                  /* again and again */
        at = qmi_put(t, at, 0x12, one, 4);                                  /* unfinished ones too */
    }
    qmi_ask(&ip, QMI_LOC, on ? LOC_START : LOC_STOP, t, at);
}

static void talk(void)
{
    static uint8_t m[IPC_MAX];
    uint32_t start = uptime(), changed = start, asked = 0, gps_from = 0, step = 0;
    unsigned known = 0, told = 0;
    for (;;) {
        int rc = wcn_recv(&bus, &chan, m, sizeof m, 0);
        if (rc >= 0) {
            ipc_input(&ip, m, (uint32_t)rc);
            continue;
        }
        if (rc != WCN_ETIMEOUT) {
            LOG("the channel broke (%d)", rc);
            return;
        }
        IOSleep(uptime() - start < 60u ? 5 : 20);
        uint32_t now = uptime();
        if (ip.nservers != known) {
            known = ip.nservers;
            changed = now;
        }
        if (known != told && now - changed >= 3u) {
            char l[200];
            uint32_t at = 0;
            l[0] = 0;
            for (unsigned i = 0; i < known && at < sizeof l - 12u; i++)
                at += (uint32_t)snprintf(l + at, sizeof l - at, " %u", ip.server[i].service);
            LOG("%u services:%s", known, l);
            LOG("settings: %u sectors read, %u written, %u errors; %u bad messages", ip.fs_reads, ip.fs_writes, ip.fs_errors, ip.bad);
            told = known;
        }
        if (!known || now - changed < 5u || now - asked < 3u)
            continue;
        asked = now;                    /* one question every 3 s */
        switch (step++ % 4u) {
        case 0: qmi_ask(&ip, QMI_UIM, UIM_STATUS, 0, 0); break;
        case 1: qmi_ask(&ip, QMI_NAS, NAS_SERVING, 0, 0); break;
        case 2: qmi_ask(&ip, QMI_NAS, NAS_SIGNAL, 0, 0); break;
        case 3: qmi_ask(&ip, QMI_DMS, DMS_MODE, 0, 0); break;
        }
        if (!gps_state && ipc_find(&ip, QMI_LOC)) {
            LOG("GPS: searching for 5 minutes");
            gps(1);
            gps_from = now;
            gps_state = 1;
        } else if ((gps_state == 1 || gps_state == 2) && now - gps_from >= 300u) {
            gps(0);                     /* it costs power, and nobody uses it yet */
            LOG("GPS: off (%s)", gps_state == 2 ? "it worked" : "no position");
            gps_state = 3;
        }
    }
}

static void modem_thread(void *arg, int wait_result)
{
    volatile uint32_t *page = (volatile uint32_t *)ml_io_map(MODEM_STARTED & ~4095u, 0x1000u);
    if (!page || page[(MODEM_STARTED & 4095u) / 4u] != MODEM_STARTED_MAGIC)
        return;                         /* not in this image */
    while (!rootvnode)
        IOSleep(500);
    IOSleep(15000);                     /* the root is writable, the early rush over */
    shm = (volatile uint32_t *)ml_io_map(SHM, SHM_SIZE);
    if (!shm)
        return;
    int rc = -1;
    for (int t = 0; t < 300 && (rc = wcn_find(&bus, "IPCRTR", &chan)); t++)
        IOSleep(100);
    if (rc || (rc = smd_open(&bus, &chan, 10000))) {
        LOG("the modem was started, but its message channel is not there (%d)", rc);
        return;
    }
    LOG("the modem is up; message channel open");
    ip.send = ipc_send;
    ip.fs_io = fs_io;
    ip.fs_open = fs_open;
    ip.answer = answer;
    ip.shm = SHM;
    ip.shm_size = SHM_SIZE;
    talk();
}

void modem_go(void)
{
    void *th;
    if (kernel_thread_start(modem_thread, 0, &th) == 0)
        thread_deallocate(th);
}
