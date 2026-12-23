/* The modem's messages (kext/msmio/ipccore.c) against a small stand-in modem. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ipccore.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint8_t sent[16][1100];
static uint32_t sent_len[16];
static int nsent;
static uint8_t shm[0x2000], file[FS_FILES][0x1000];
static int deny_open;
static struct { uint32_t service; unsigned kind, msg, txn, len; } got;

static uint32_t w(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void pw(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }

static int send_(void *c, const uint8_t *p, uint32_t n)
{
    (void)c;
    if (nsent < 16) { memcpy(sent[nsent], p, n); sent_len[nsent++] = n; }
    return 0;
}
static int fopen_(void *c, unsigned f) { (void)c; (void)f; return deny_open; }
static int io_(void *c, unsigned f, int wr, uint32_t s, uint32_t phys, uint32_t n)
{
    (void)c;
    if ((s + n) * 512u > sizeof file[0]) return -1;
    if (wr) memcpy(file[f] + s * 512u, shm + (phys - 0x86700000u), n * 512u);
    else memcpy(shm + (phys - 0x86700000u), file[f] + s * 512u, n * 512u);
    return 0;
}
static void ans_(void *c, uint32_t s, unsigned k, unsigned m, unsigned t, const uint8_t *p, uint32_t n)
{ (void)c; (void)p; got.service = s; got.kind = k; got.msg = m; got.txn = t; got.len = n; }

static struct ipc ip = { .send = send_, .fs_io = io_, .fs_open = fopen_, .answer = ans_, .shm = 0x86700000u, .shm_size = sizeof shm };

/* The packet in memory of its exact size, so that a read past it is caught. */
static void in(uint32_t type, uint32_t from, uint32_t to, uint32_t confirm, const void *d, uint32_t n)
{
    uint8_t *p = malloc(32 + n);
    uint32_t h[8] = { 1, type, 0, from, confirm, n, 1, to };
    for (int i = 0; i < 8; i++) pw(p + 4 * i, h[i]);
    if (n) memcpy(p + 32, d, n);
    nsent = 0;
    ipc_input(&ip, p, 32 + n);
    free(p);
}
static void ctrl(uint32_t cmd, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    uint8_t p[20]; uint32_t v[5] = { cmd, a, b, c, d };
    for (int i = 0; i < 5; i++) pw(p + 4 * i, v[i]);
    in(cmd, IPC_CTRL, IPC_CTRL, 0, p, 20);
}
static void req(unsigned msg, const uint8_t *t, uint32_t n)
{
    uint8_t q[512] = { 0, 0x34, 0x12, (uint8_t)msg, 0, (uint8_t)n, (uint8_t)(n >> 8) };
    memcpy(q + 7, t, n);
    in(IPC_DATA, 77, PORT_RMTFS, 0, q, 7 + n);
}
static int result(void) { return nsent ? qmi_result(sent[0] + 39, w(sent[0] + 20) - 7) : -99; }

static void iov(uint32_t caller, uint8_t dir, uint32_t sector, uint32_t phys, uint32_t n)
{
    uint8_t t[64], v[13] = { 1 }, c[4];
    uint32_t at;
    pw(c, caller); pw(v + 1, sector); pw(v + 5, phys); pw(v + 9, n);
    at = qmi_put(t, 0, 1, c, 4); at = qmi_put(t, at, 2, &dir, 1); at = qmi_put(t, at, 3, v, 13); at = qmi_put(t, at, 4, &dir, 1);
    req(3, t, at);
}

int main(void)
{
    uint8_t t[300], c[4]; uint32_t n, at;
    ctrl(IPC_HELLO, 0, 0, 0, 0);
    CHECK(ip.hello && nsent == 2 && w(sent[0] + 4) == IPC_HELLO && w(sent[1] + 4) == IPC_NEW_SERVER);
    CHECK(sent_len[0] == 52 && w(sent[1]) == 1 && w(sent[1] + 8) == 1 && w(sent[1] + 12) == IPC_CTRL && w(sent[1] + 28) == IPC_CTRL);
    CHECK(w(sent[1] + 32) == 4 && w(sent[1] + 36) == QMI_RMTFS && w(sent[1] + 44) == IPC_US && w(sent[1] + 48) == PORT_RMTFS);

    ctrl(IPC_NEW_SERVER, QMI_NAS, 1, 0, 20);
    ctrl(IPC_NEW_SERVER, QMI_LOC, 2, 0, 21);
    ctrl(IPC_NEW_SERVER, QMI_NAS, 1, 0, 20);            /* again: not twice */
    CHECK(ip.nservers == 2 && ipc_find(&ip, QMI_LOC)->port == 21 && !ipc_find(&ip, QMI_UIM));

    nsent = 0;
    unsigned x = qmi_ask(&ip, QMI_NAS, 0x24, 0, 0);
    CHECK(x == 1 && nsent == 1 && sent_len[0] == 40 && w(sent[0] + 20) == 7 && w(sent[0] + 28) == 20 && sent[0][35] == 0x24);
    CHECK(!qmi_ask(&ip, QMI_UIM, 1, 0, 0));
    uint8_t a[] = { 2, 1, 0, 0x24, 0, 7, 0, 2, 4, 0, 1, 0, 52, 0 };
    in(IPC_DATA, 20, PORT_CLIENT, 1, a, sizeof a);
    CHECK(got.service == QMI_NAS && got.kind == QMI_RESPONSE && got.msg == 0x24 && got.txn == 1 && got.len == 7);
    CHECK(qmi_result(a + 7, 7) == 52);
    CHECK(nsent == 1 && w(sent[0] + 4) == IPC_RESUME_TX && w(sent[0] + 40) == PORT_CLIENT && w(sent[0] + 28) == 20);

    /* files */
    iov(0, 0, 0, 0x86700000u, 1);
    CHECK(result() == 1);                               /* not open */
    at = qmi_put(t, 0, 1, "/boot/modem_fs2", 15); req(1, t, at);
    CHECK(result() == 0 && w(sent[0] + 28) == 77 && sent[0][33] == 0x34 && sent[0][34] == 0x12 && sent[0][32] == QMI_RESPONSE);
    const uint8_t *v = qmi_tlv(sent[0] + 39, w(sent[0] + 20) - 7, 0x10, &n);
    CHECK(v && n == 4 && w(v) == 1);
    at = qmi_put(t, 0, 1, "/boot/modem_fs", 14); req(1, t, at);
    CHECK(result() == 1);
    at = qmi_put(t, 0, 1, "/boot/modem_fs22", 16); req(1, t, at);
    CHECK(result() == 1);
    deny_open = 1; at = qmi_put(t, 0, 1, "/boot/modem_fsg", 15); req(1, t, at);
    CHECK(result() == 1 && ip.opened == 2);
    pw(c, 1); at = qmi_put(t, 0, 1, c, 4); pw(c, 0x1000); at = qmi_put(t, at, 2, c, 4); req(4, t, at);
    v = qmi_tlv(sent[0] + 39, w(sent[0] + 20) - 7, 0x10, &n);
    CHECK(result() == 0 && v && n == 8 && w(v) == 0x86700000u && !w(v + 4));
    pw(c, 1); at = qmi_put(t, 0, 1, c, 4); pw(c, 0x100000); at = qmi_put(t, at, 2, c, 4); req(4, t, at);
    CHECK(result() == 1);
    memset(file[1] + 1024, 0x5a, 512);
    iov(1, 0, 2, 0x86700200u, 1);
    CHECK(result() == 0 && shm[0x200] == 0x5a && shm[0x3ff] == 0x5a && !shm[0x1ff] && !shm[0x400]);
    shm[0] = 9; iov(1, 1, 0, 0x86700000u, 2);
    CHECK(result() == 0 && file[1][0] == 9 && ip.fs_writes == 2 && ip.fs_reads == 1);
    iov(1, 1, 0, 0x86700000u, 17); CHECK(result() == 1);        /* past the shared memory */
    iov(1, 1, 0, 0x86700000u, 0x800001u); CHECK(result() == 1);
    iov(1, 1, 0, 0x866ffe00u, 1); CHECK(result() == 1);
    iov(1, 0, 8, 0x86700000u, 1); CHECK(result() == 1);         /* past the file */
    iov(9, 0, 0, 0x86700000u, 1); CHECK(result() == 1);
    CHECK(ip.fs_errors == 4);
    pw(c, 1); at = qmi_put(t, 0, 1, c, 4); at = qmi_put(t, at, 2, "", 1); at = qmi_put(t, at, 3, "\2abc", 4); req(3, t, at);
    CHECK(result() == 2);
    pw(c, 1); at = qmi_put(t, 0, 1, c, 4); req(5, t, at); CHECK(result() == 0);
    req(2, t, at); CHECK(result() == 0 && !ip.opened);
    req(99, t, at); CHECK(result() == 2);

    ctrl(IPC_DEL_SERVER, QMI_NAS, 1, 0, 20);
    CHECK(ip.nservers == 1);
    ctrl(IPC_BYE, 0, 0, 0, 0);
    CHECK(!ip.hello && !ip.nservers);

    /* rubbish: nothing may be read outside the packet */
    srand(1);
    for (int i = 0; i < 200000; i++) {
        uint32_t k = (uint32_t)rand() % 80, tl = k > 7 ? k - 7 : 0;
        for (uint32_t j = 0; j < k; j++) t[j] = (uint8_t)(rand() % 4 ? rand() % 6 : rand());
        if (k >= 7 && rand() % 8) { t[0] = 0; t[3] = (uint8_t)(rand() % 7); t[4] = 0; t[5] = (uint8_t)tl; t[6] = 0; }
        in((uint32_t)rand() % 8, (uint32_t)rand() % 3 + 20, rand() % 2 ? PORT_RMTFS : PORT_CLIENT, rand() % 2, t, k);
        CHECK(ip.nservers <= IPC_SERVERS);
    }
    printf("ipccore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
