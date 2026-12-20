/*
 * Host tests for kext/msmfb/rpmcore.c, against a simulated RPM: SMEM with a
 * channel allocation table, the channel's info pair and FIFOs in the RPM
 * message RAM, and an RPM that answers the open handshake and each request
 * on its doorbell.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rpmcore.h"

static int checks, failures;

#define EQ(a, b)                                                                     \
    do {                                                                             \
        long long a_ = (long long)(a), b_ = (long long)(b);                          \
        checks++;                                                                    \
        if (a_ != b_) {                                                              \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, a_, b_); \
        }                                                                            \
    } while (0)

#define SMEM 0x86300000u
#define SMEM_SZ 0x100000u
#define AUX 0x60000u
#define AUX_SZ 0x8000u

static uint32_t smem[SMEM_SZ / 4], aux[AUX_SZ / 4];

static uint32_t *word(uint32_t phys)
{
    if (phys & 3u)
        abort();
    if (phys - SMEM < SMEM_SZ)
        return &smem[(phys - SMEM) / 4];
    if (phys - AUX < AUX_SZ)
        return &aux[(phys - AUX) / 4];
    fprintf(stderr, "access outside SMEM and message RAM: %08x\n", phys);
    abort();
}

static uint32_t rd(uint32_t phys) { return *word(phys); }
static void wr(uint32_t phys, uint32_t v) { *word(phys) = v; }

/* ---- the simulated RPM ---- */

static struct smd_chan sim; /* its view of the channel (same addresses) */
static int sim_mute;        /* never answers */
static int sim_rings, sim_requests, sim_slept;
static uint32_t last_req[64], last_len;
static const struct rpm_bus *simbus;

static uint32_t sim_rd_fifo(uint32_t fifo, uint32_t *at)
{
    uint32_t v = rd(fifo + *at);
    *at = (*at + 4u) & (sim.fifo_size - 1u);
    return v;
}

static void sim_reply(uint32_t msg_id, int err)
{
    uint32_t msg[12], n = 0;
    msg[n++] = 0x00716572u;
    msg[n++] = 0; /* length, below */
    msg[n++] = 0x2367736du;
    msg[n++] = 4;
    msg[n++] = msg_id;
    if (err) {
        msg[n++] = 0x00727265u;
        msg[n++] = 9; /* "resource\0" padded to 12 */
        memcpy(&msg[n], "resource\0\0\0", 12);
        n += 3;
    }
    msg[1] = 4u * (n - 2u);
    uint32_t head = smd_get(simbus, &sim, 1, SMD_HEAD), mask = sim.fifo_size - 1u;
    uint32_t hdr[5] = { 4u * n, 0, 0, 0, 0 };
    for (int i = 0; i < 5; i++, head = (head + 4u) & mask)
        wr(sim.rx_fifo + head, hdr[i]);
    for (uint32_t i = 0; i < n; i++, head = (head + 4u) & mask)
        wr(sim.rx_fifo + head, msg[i]);
    smd_set(simbus, &sim, 1, SMD_HEAD, head);
}

static void sim_ring(void)
{
    sim_rings++;
    if (sim_mute)
        return;
    uint32_t ours = smd_get(simbus, &sim, 0, SMD_STATE), theirs = smd_get(simbus, &sim, 1, SMD_STATE);
    if (ours == SMD_OPENING && theirs == SMD_CLOSED)
        smd_set(simbus, &sim, 1, SMD_STATE, SMD_OPENING);
    else if (ours == SMD_OPENED && theirs == SMD_OPENING)
        smd_set(simbus, &sim, 1, SMD_STATE, SMD_OPENED);
    if (smd_get(simbus, &sim, 1, SMD_STATE) != SMD_OPENED)
        return;
    /* Consume our packets: each an RPM request, answered at once. */
    uint32_t tail = smd_get(simbus, &sim, 0, SMD_TAIL), head = smd_get(simbus, &sim, 0, SMD_HEAD);
    while (tail != head) {
        uint32_t len = sim_rd_fifo(sim.tx_fifo, &tail);
        for (int i = 0; i < 4; i++)
            sim_rd_fifo(sim.tx_fifo, &tail);
        last_len = len;
        for (uint32_t i = 0; i < len / 4u; i++) {
            uint32_t w = sim_rd_fifo(sim.tx_fifo, &tail);
            if (i < 64)
                last_req[i] = w;
        }
        sim_requests++;
        sim_reply(last_req[2], last_req[5] == 99u);
    }
    smd_set(simbus, &sim, 0, SMD_TAIL, tail);
}

static void sim_sleep(unsigned ms) { sim_slept += (int)ms; }

static const struct rpm_bus bus = { rd, wr, sim_ring, sim_sleep, SMEM, SMEM_SZ, AUX, AUX_SZ };

static void toc(unsigned item, uint32_t off, uint32_t size, uint32_t aux_base)
{
    uint32_t e = 0xd0u / 4u + 4u * item;
    smem[e] = 1;
    smem[e + 1] = off;
    smem[e + 2] = size;
    smem[e + 3] = aux_base;
}

static void alloc_entry(unsigned slot, const char *name, uint32_t cid, uint32_t flags)
{
    uint32_t *e = &smem[(0x1000u + 32u * slot) / 4u];
    memset(e, 0, 32);
    memcpy(e, name, strlen(name) + 1);
    e[5] = cid;
    e[6] = flags;
}

/* A fresh SMEM: "rpm_requests" on edge 15 as cid 5 (and a decoy of the same
 * name on edge 0 first), word-form info and 256-byte FIFOs in message RAM. */
static void setup(uint32_t fifo_bytes)
{
    memset(smem, 0, sizeof(smem));
    memset(aux, 0, sizeof(aux));
    smem[0xc0 / 4] = 1;
    toc(13, 0x1000, 64 * 32, 0);
    alloc_entry(0, "apr_audio_svc", 1, 0x0102);
    alloc_entry(1, "rpm_requests", 2, 0x0200); /* edge 0 */
    alloc_entry(2, "rpm_requests", 5, 0x020f);
    toc(14 + 5, 0x100, 88, AUX | 1u); /* aux_base's low bits are flags */
    toc(338 + 5, 0x1000, 2 * fifo_bytes, AUX);
    simbus = &bus;
    sim_mute = 0;
    sim_rings = sim_requests = sim_slept = 0;
}

static void test_smem(void)
{
    uint32_t phys = 0, size = 0;
    setup(256);
    EQ(smem_item(&bus, 13, &phys, &size), 0);
    EQ(phys, SMEM + 0x1000);
    EQ(size, 64 * 32);
    EQ(smem_item(&bus, 14 + 5, &phys, &size), 0);
    EQ(phys, AUX + 0x100);
    EQ(smem_item(&bus, 12, &phys, &size), RPM_ERR_NOITEM);       /* not allocated */
    toc(20, 0xff000, 0x2000, 0);
    EQ(smem_item(&bus, 20, &phys, &size), RPM_ERR_NOITEM);       /* past the region */
    toc(21, 0, 16, 0x08600000);
    EQ(smem_item(&bus, 21, &phys, &size), RPM_ERR_NOITEM);       /* unknown aux region */
    EQ(smem_item(&bus, 512, &phys, &size), RPM_ERR_NOITEM);
    smem[0xc0 / 4] = 0;
    EQ(smem_item(&bus, 13, &phys, &size), RPM_ERR_NOITEM);       /* SMEM not initialized */
}

static void test_find(void)
{
    struct smd_chan c;
    setup(256);
    EQ(smd_find(&bus, "rpm_requests", 15, &c), 0);
    EQ(c.word, 1);
    EQ(c.tx_info, AUX + 0x100);
    EQ(c.rx_info, AUX + 0x100 + 44);
    EQ(c.tx_fifo, AUX + 0x1000);
    EQ(c.rx_fifo, AUX + 0x1000 + 256);
    EQ(c.fifo_size, 256);
    EQ(smd_find(&bus, "rpm_requests", 6, &c), RPM_ERR_NOCHAN);
    EQ(smd_find(&bus, "rpm_request", 15, &c), RPM_ERR_NOCHAN);   /* prefix only */
    toc(338 + 5, 0x1000, 2 * 200, AUX);
    EQ(smd_find(&bus, "rpm_requests", 15, &c), RPM_ERR_LAYOUT);  /* FIFO not a power of 2 */
    toc(338 + 5, 0x1000, 512, AUX);
    toc(14 + 5, 0x100, 64, AUX);
    EQ(smd_find(&bus, "rpm_requests", 15, &c), RPM_ERR_LAYOUT);  /* info of neither size */
    toc(14 + 5, 0x100, 40, AUX);
    EQ(smd_find(&bus, "rpm_requests", 15, &c), 0);
    EQ(c.word, 0);
    EQ(c.rx_info, AUX + 0x100 + 20);
}

static void test_fields(void)
{
    struct smd_chan c;
    setup(256);
    toc(14 + 5, 0x100, 40, AUX);
    EQ(smd_find(&bus, "rpm_requests", 15, &c), 0);
    /* Byte form: flags are bytes 4..11, tail @12, head @16. */
    smd_set(&bus, &c, 0, SMD_FCTS, 1);
    smd_set(&bus, &c, 0, SMD_FSTATE, 1);
    smd_set(&bus, &c, 0, SMD_STATE, SMD_OPENING);
    smd_set(&bus, &c, 1, SMD_HEAD, 0x40);
    EQ(aux[0x100 / 4 + 1], 0x00000100u);           /* fDSR fCTS fCD fRI */
    EQ(aux[0x100 / 4 + 2], 0x00010000u);           /* fHEAD fTAIL fSTATE fBLOCKREADINTR */
    EQ(aux[0x100 / 4], SMD_OPENING);
    EQ(aux[(0x100 + 20 + 16) / 4], 0x40);
    EQ(smd_get(&bus, &c, 0, SMD_FCTS), 1);
    EQ(smd_get(&bus, &c, 0, SMD_FDSR), 0);
    smd_set(&bus, &c, 0, SMD_FCTS, 0);
    EQ(aux[0x100 / 4 + 1], 0);
    EQ(smd_get(&bus, &c, 0, SMD_FSTATE), 1);
    /* Word form: one word a field. */
    setup(256);
    EQ(smd_find(&bus, "rpm_requests", 15, &c), 0);
    smd_set(&bus, &c, 1, SMD_TAIL, 0x24);
    EQ(aux[(0x100 + 44) / 4 + 9], 0x24);
    smd_set(&bus, &c, 0, SMD_FBLOCKREADINTR, 1);
    EQ(aux[0x100 / 4 + 8], 1);
}

static void test_build_reply(void)
{
    uint32_t out[RPM_REQ_WORDS(2)];
    const uint32_t kv[2][2] = { { RPM_KEY_UV, 3100000 }, { RPM_KEY_SWEN, 1 } };
    EQ(rpm_build(out, 7, RPM_SET_SLEEP, RPM_TYPE_LDOA, 16, kv, 2), 52);
    const uint32_t want[] = { 0x00716572u, 44, 7, 1, 0x616f646cu, 16, 24, 0x7675, 4, 3100000, 0x6e657773u, 4, 1 };
    for (unsigned i = 0; i < 13; i++)
        EQ(out[i], want[i]);

    /* "bw" is 64-bit: the value, then a zero word */
    const uint32_t bw[1][2] = { { RPM_KEY_BW, 3200000000u } };
    EQ(rpm_build(out, 9, RPM_SET_ACTIVE, 0x766c7362u, 0, bw, 1), 44);
    const uint32_t wantbw[] = { 0x00716572u, 36, 9, 0, 0x766c7362u, 0, 16, 0x7762, 8, 3200000000u, 0 };
    for (unsigned i = 0; i < 11; i++)
        EQ(out[i], wantbw[i]);

    const uint32_t ok[] = { 0x00716572u, 12, 0x2367736du, 4, 7 };
    EQ(rpm_reply(ok, sizeof(ok), 7), 0);
    EQ(rpm_reply(ok, sizeof(ok), 8), RPM_ERR_REPLY);
    const uint32_t refused[] = { 0x00716572u, 28, 0x2367736du, 4, 9, 0x00727265u, 5, 0x6f727265u, 0x72 };
    EQ(rpm_reply(refused, sizeof(refused), 9), RPM_ERR_REFUSED);
    const uint32_t truncated[] = { 0x00716572u, 12, 0x2367736du, 40, 7 };
    EQ(rpm_reply(truncated, sizeof(truncated), 7), RPM_ERR_REPLY);
    const uint32_t overlong[] = { 0x00716572u, 400, 0x2367736du, 4, 7 };
    EQ(rpm_reply(overlong, sizeof(overlong), 7), RPM_ERR_REPLY);
    const uint32_t other[] = { 0x00716571u, 12, 0x2367736du, 4, 7 };
    EQ(rpm_reply(other, sizeof(other), 7), RPM_ERR_REPLY);
}

static void test_open_and_requests(void)
{
    struct smd_chan c;
    setup(128); /* small FIFOs: requests (20 + 64 bytes) wrap around */
    EQ(smd_find(&bus, "rpm_requests", 15, &c), 0);
    sim = c;
    /* Left over from the bootloader: our side OPENED with stale heads. */
    smd_set(&bus, &c, 0, SMD_STATE, SMD_OPENED);
    smd_set(&bus, &c, 0, SMD_HEAD, 0x30);
    EQ(smd_open(&bus, &c, 100), 0);
    EQ(smd_get(&bus, &c, 0, SMD_STATE), SMD_OPENED);
    EQ(smd_get(&bus, &c, 1, SMD_STATE), SMD_OPENED);
    EQ(smd_get(&bus, &c, 0, SMD_HEAD), 0);
    EQ(smd_get(&bus, &c, 0, SMD_FDSR), 1);
    EQ(smd_get(&bus, &c, 0, SMD_FBLOCKREADINTR), 1);

    const uint32_t kv[3][2] = { { RPM_KEY_UV, 3100000 }, { RPM_KEY_MA, 10 }, { RPM_KEY_SWEN, 1 } };
    for (uint32_t id = 1; id <= 5; id++)
        EQ(rpm_request(&bus, &c, id, id & 1u, RPM_TYPE_LDOA, 16, kv, 3), 0);
    EQ(sim_requests, 5);
    EQ(last_len, 4u * (7u + 3u * 3u));
    EQ(last_req[2], 5);
    EQ(last_req[3], 1);
    EQ(last_req[4], RPM_TYPE_LDOA);
    EQ(last_req[5], 16);
    EQ(last_req[9], 3100000);
    EQ(last_req[15], 1);
    EQ(smd_get(&bus, &c, 1, SMD_TAIL), smd_get(&bus, &c, 1, SMD_HEAD)); /* every reply consumed */
    EQ(smd_get(&bus, &c, 1, SMD_FTAIL), 1);

    /* The RPM refuses resource 99. */
    EQ(rpm_request(&bus, &c, 6, 0, RPM_TYPE_LDOA, 99, kv, 3), RPM_ERR_REFUSED);
    /* Too big for the FIFO. */
    uint32_t big[40] = { 0 };
    EQ(smd_send(&bus, &c, big, sizeof(big)), RPM_ERR_TOOBIG);
    EQ(smd_send(&bus, &c, big, 6), RPM_ERR_TOOBIG);
    /* A stale reply (for message 2) ahead of ours is skipped. */
    sim_reply(2, 0);
    EQ(rpm_request(&bus, &c, 7, 0, RPM_TYPE_LDOA, 16, kv, 3), 0);
    /* The RPM closes the channel: sends fail. */
    smd_set(&bus, &c, 1, SMD_STATE, SMD_CLOSING);
    EQ(rpm_request(&bus, &c, 8, 0, RPM_TYPE_LDOA, 16, kv, 3), RPM_ERR_STATE);
}

static void test_timeouts(void)
{
    struct smd_chan c;
    setup(256);
    EQ(smd_find(&bus, "rpm_requests", 15, &c), 0);
    sim = c;
    sim_mute = 1;
    EQ(smd_open(&bus, &c, 50), RPM_ERR_TIMEOUT);
    EQ(sim_slept, 50);
    EQ(smd_get(&bus, &c, 0, SMD_STATE), SMD_OPENING);
    /* Open, then the RPM stops answering: the request times out. */
    sim_mute = 0;
    EQ(smd_open(&bus, &c, 50), 0);
    sim_mute = 1;
    const uint32_t kv[1][2] = { { RPM_KEY_SWEN, 1 } };
    sim_slept = 0;
    EQ(rpm_request(&bus, &c, 1, 0, RPM_TYPE_LDOA, 16, kv, 1), RPM_ERR_TIMEOUT);
    EQ(sim_slept, 200);
    /* A reply longer than the caller's buffer is consumed and reported. */
    sim_mute = 0;
    smd_set(&bus, &c, 1, SMD_TAIL, smd_get(&bus, &c, 1, SMD_HEAD));
    sim_reply(1, 1);
    uint32_t small[2], end = smd_get(&bus, &c, 1, SMD_HEAD);
    EQ(smd_recv(&bus, &c, small, sizeof(small), 10), RPM_ERR_TOOBIG);
    /* Consumed up to its end (the ring then let the RPM answer request 1 as well). */
    EQ(smd_get(&bus, &c, 1, SMD_TAIL), end);
}

int main(void)
{
    test_smem();
    test_find();
    test_fields();
    test_build_reply();
    test_open_and_requests();
    test_timeouts();
    printf("test_rpmcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
