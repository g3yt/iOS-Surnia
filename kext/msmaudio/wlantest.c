/*
 * The test image's use of en0, before iOS has a root file system: through the
 * kernel's own sockets, the address DHCP offered set on en0, then 20 questions
 * to the router's name server; again after leaving and joining. #included by
 * wlanif.c.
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

static void wl_test(void *arg, int wr)
{
    static const uint8_t mask[4] = { 255, 255, 255, 0 };
    static uint8_t q[] = "\0\0\1\0\0\1\0\0\0\0\0\0\7example\3com\0\0\1\0\1";
    static uint8_t a[600];
    uint8_t req[64] = "en0", to[16], cast[4] = { wl_test_ip[0], wl_test_ip[1], wl_test_ip[2], 255 };
    const uint32_t tv[2] = { 1, 0 };
    void *so = 0;
    char l[128];
    unsigned good = 0, sum = 0, worst = 0, last = 0;
    (void)arg;
    (void)wr;
    wl_inet(req + 16, wl_test_ip, 0);
    wl_inet(req + 32, cast, 0);
    wl_inet(req + 48, mask, 0);
    wl_inet(to, wl_test_gw, 53);
    int rc = sock_socket(2, 2, 0, 0, 0, &so);
    if (!rc) {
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
        last = n;
        worst = t > worst ? t : worst;
        IOSleep(20);
    }
    if (so)
        sock_close(so);
    snprintf(l, sizeof l, "WCNSS: TEST: %u of 20 answers through en0, %u ms on average, %u at most, %u bytes; %u beacons, %u plain\n",
             good, good ? sum / good : 0, worst, last, wl_ap_beacons, wl_plain);
    gpu_ramlog(l);
    if (good < 18)
        wl_test_result = -40;
    wl_test_done = 1;
    for (;;)
        IOSleep(60000);
}

static void wl_test_start(void)
{
    void *th = 0;
    wl_test_done = 0;
    kernel_thread_start(wl_test, 0, &th);
}
