/*
 * The test image plays iOS's part before iOS has a root file system: asks for
 * scans, joins with a wrong key and the right one, gets an address through the
 * interface's raw path as iOS's DHCP client does, asks the router's name server
 * 20 questions through the kernel's sockets, leaves, and again. The network's
 * name and key come with the image (tools/wifinet.py). #included by wlanif.c.
 */
int sock_socket(int domain, int type, int proto, void *upcall, void *cookie, void **so);
int sock_ioctl(void *so, uint32_t cmd, void *arg);
int sock_connect(void *so, const void *to, int flags);
int sock_setsockopt(void *so, int level, int name, const void *val, int len);
int sock_send(void *so, const void *msg, int flags, uint32_t *sent);
int sock_receive(void *so, void *msg, int flags, uint32_t *got);
void sock_close(void *so);

static volatile int wl_test_done;
static int wl_test_result;
static uint8_t wl_test_ip[4], wl_test_gw[4];
static uint32_t wl_test_xid, wl_want[WCN_NET_LEN / 4];
static volatile int wl_test_offer;

static void wl_inet(uint8_t *sa, const uint8_t *ip, uint16_t port)
{
    for (int i = 0; i < 16; i++)
        sa[i] = 0;
    sa[0] = 16;
    sa[1] = 2;
    sa[2] = (uint8_t)(port >> 8);
    sa[3] = (uint8_t)port;
    for (int i = 0; i < 4; i++)
        sa[4 + i] = ip[i];
}

/* Frames on their way to iOS. */
static void wl_test_seen(const uint8_t *p, uint32_t n, uint16_t type)
{
    if (type == 0x0800 && !wl_test_offer && !wlan_dhcp_offer(p, n, wl_link.self, wl_test_xid, wl_test_ip, wl_test_gw)) {
        wc_log("test: an address is offered, bytes", (int)n);
        wl_test_offer = 1;
    }
}

static int wl_test_address(void)
{
    static uint8_t e[14 + WLAN_DHCP_LEN];
    for (int k = 0; k < 6; k++) {
        mbuf_t m;
        for (int i = 0; i < 6; i++) {
            e[i] = 0xff;
            e[6 + i] = wl_link.self[i];
        }
        e[12] = 8;
        e[13] = 0;
        uint32_t n = 14 + wlan_dhcp_discover(e + 14, wl_link.self, wl_test_xid, k & 1);
        if (mbuf_allocpacket(1, 1016, 0, &m))
            return -31;
        uint8_t *p = (uint8_t *)mbuf_data(m);
        for (uint32_t i = 0; i < n; i++)
            p[i] = e[i];
        mbuf_setdata(m, p, n);
        mbuf_pkthdr_setlen(m, n);
        int rc = ifnet_output_raw(wl_if, 0, m);
        if (rc)
            wc_log("test: raw send, error", rc);
        for (int t = 0; t < 30 && !wl_test_offer; t++)
            IOSleep(100);
        if (wl_test_offer)
            return 0;
    }
    return -30;
}

static int wl_test_questions(void)
{
    static const uint8_t mask[4] = { 255, 255, 255, 0 };
    static uint8_t q[] = "\0\0\1\0\0\1\0\0\0\0\0\0\7example\3com\0\0\1\0\1";
    static uint8_t a[600];
    uint8_t req[64] = "en0", to[16], cast[4] = { wl_test_ip[0], wl_test_ip[1], wl_test_ip[2], 255 };
    const uint32_t tv[2] = { 1, 0 };
    void *so = 0;
    char l[128];
    unsigned good = 0, sum = 0, worst = 0;
    wl_inet(req + 16, wl_test_ip, 0);
    wl_inet(req + 32, cast, 0);
    wl_inet(req + 48, mask, 0);
    wl_inet(to, wl_test_gw, 53);
    int rc = sock_socket(2, 2, 0, 0, 0, &so);
    if (!rc) {
        struct a8_req r = { "en0", A8_STATE, -1, 0, 0 };
        rc = sock_ioctl(so, A8_SIOCGET, &r);
        wc_log("test: a Wi-Fi request through a socket, status", rc);
        wc_log("test: state (4: on a network)", r.val);
        wc_log("test: address on en0, status", rc = sock_ioctl(so, 0x8040691au, req));
        wc_log("test: connect, status", rc = sock_connect(so, to, 0));
        sock_setsockopt(so, 0xffff, 0x1006, tv, 8);
    }
    for (int k = 0; !rc && k < 20; k++) {
        uint32_t iov[2] = { (uint32_t)(uintptr_t)q, sizeof q - 1 }, n = 0, t = wd_ms();
        uint32_t msg[7] = { 0, 0, (uint32_t)(uintptr_t)iov, 1, 0, 0, 0 };
        q[1] = (uint8_t)k;
        int e = sock_send(so, msg, 0, &n);
        for (int j = 0; !e && j < 4; j++) {
            iov[0] = (uint32_t)(uintptr_t)a;
            iov[1] = sizeof a;
            n = 0;
            if ((e = sock_receive(so, msg, 0, &n)) || (n > 12 && a[1] == q[1]))
                break;
        }
        if (e) {
            wc_log("test: no answer, error", e);
            continue;
        }
        t = wd_ms() - t;
        good++;
        sum += t;
        worst = t > worst ? t : worst;
        IOSleep(20);
    }
    if (so)
        sock_close(so);
    snprintf(l, sizeof l, "WCNSS: TEST: %u of 20 answers through en0, %u ms on average, %u at most; in %u (%u dropped), out %u (%u dropped)\n",
             good, good ? sum / good : 0, worst, wl_if_in, wl_if_drop, wl_if_out, wl_out_drop);
    gpu_ramlog(l);
    return good < 18 ? -40 : 0;
}

static int wl_test_set(uint32_t type, const uint8_t *d, uint32_t n)
{
    lck_mtx_lock(wl_tx_lock);
    int rc = a8_set(&wl_ui, type, 0, d, n);
    lck_mtx_unlock(wl_tx_lock);
    return rc;
}

/* The message wifid sends (tests/wifid shows it); the result. */
static int wl_test_join(int wrong)
{
    static uint32_t w[A8_ASSOC_LEN / 4];
    uint8_t *d = (uint8_t *)w;
    w[0] = 1;
    w[1] = 2 | 1 << 16;
    w[2] = 8;
    w[3] = wl_want[1];
    for (int i = 0; i < 32; i++) {
        d[16 + i] = ((const uint8_t *)&wl_want[2])[i];
        d[72 + i] = ((const uint8_t *)&wl_want[10])[i] ^ (uint8_t)wrong;
    }
    w[14] = 1;
    w[15] = 32;
    w[16] = 6;
    int rc = wl_test_set(A8_ASSOCIATE, d, A8_ASSOC_LEN);
    if (rc)
        return -rc;
    for (int t = 0; t < 300; t++) {
        IOSleep(100);
        if (wl_ui.result)
            return wl_ui.result;
    }
    return 0;
}

static int wl_test_all(void)
{
    volatile uint32_t *from = (volatile uint32_t *)ml_io_map(WCN_NET & ~4095u, 0x1000) + (WCN_NET & 4095u) / 4u;
    for (uint32_t i = 0; i < WCN_NET_LEN / 4; i++) {
        wl_want[i] = from[i];
        from[i] = 0;
    }
    IOSleep(500);
    void *o = IOService_copyMatchingService(IOService_serviceMatching("IO80211Interface", 0));
    wc_log("test: found by its class, with a name (3 is right)", (o ? 1 : 0) | (o && IORegistryEntry_getProperty(o, "BSD Name") ? 2 : 0));
    if (wl_want[0] != WCN_NET_MAGIC || !wl_want[1] || wl_want[1] > 32)
        return -50;
    for (int round = 0; round < 3; round++) {
        int rc = wl_test_set(A8_SCAN_REQ, 0, 0);
        for (int t = 0; t < 100 && wl_ui.want_scan; t++)
            IOSleep(100);
        wc_log("test: networks in the list", rc ? -rc : (int)wl_ui.nets);
        if (!round)
            wc_log("test: joining with a wrong key (21 is right)", wl_test_join(1));
        wc_log("test: joining (1 is right)", rc = wl_test_join(0));
        if (rc != A8_OK)
            return -51;
        read_random(&wl_test_xid, 4);
        wl_test_offer = 0;
        if ((rc = wl_test_address()) || (rc = wl_test_questions()))
            return rc;
        wl_test_set(A8_DISASSOCIATE, 0, 0);
        for (int t = 0; t < 50 && wl_up; t++)
            IOSleep(100);
        IOSleep(500);
    }
    return 0;
}

static void wl_test(void *arg, int wr)
{
    (void)arg;
    (void)wr;
    wl_test_result = wl_test_all();
    wc_log("TEST DONE", wl_test_result);
    wl_test_done = 1;
    for (;;)
        IOSleep(60000);
}

static void wl_test_start(void)
{
    void *th = 0;
    kernel_thread_start(wl_test, 0, &th);
}
