/*
 * Host tests for kext/msmaudio/wcnsscore.c. With a path to a real wcnss.mdt
 * (not in the repository) as argument, that is planned as well.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wcnsscore.h"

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

static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

/* Headers, a hash segment, code, and data with a zeroed tail. */
#define NPH 4u
#define HDRS (52u + 32u * NPH)
static uint32_t make(uint8_t *d, uint32_t reloc)
{
    memset(d, 0, HDRS + 40);
    memcpy(d, "\177ELF\1\1\1", 7);
    w32(d + 24, 0x8b600100);
    w32(d + 28, 52);
    w16(d + 42, 32);
    w16(d + 44, NPH);
    static const uint32_t ph[NPH][5] = { /* type, pa, file, mem, flags */
        { 0, 0, HDRS, 0, 7u << 24 }, { 0, 0x8b700000, 40, 0x1000, 2u << 24 },
        { 1, 0x8b600000, 0x200, 0x200, 5 }, { 1, 0x8b604000, 0x10, 0x1000, 6 } };
    for (uint32_t i = 0; i < NPH; i++) {
        uint8_t *h = d + 52 + 32 * i;
        w32(h, ph[i][0]);
        w32(h + 12, ph[i][1]);
        w32(h + 16, ph[i][2]);
        w32(h + 20, ph[i][3]);
        w32(h + 24, ph[i][4] | (i == 2 ? reloc : 0));
    }
    return HDRS + 40;
}

static void test_plan(void)
{
    uint8_t d[HDRS + 40];
    struct wcn_plan p;
    uint32_t len = make(d, 1u << 27);
    EQ(wcn_plan(d, len, WCN_MEM_BASE, WCN_MEM_SIZE, &p), 0);
    EQ(p.n, 2);
    EQ(p.size, 0x5000);
    EQ(p.entry, WCN_MEM_BASE + 0x100);
    EQ(p.seg[1].index, 3);
    EQ(p.seg[1].phys, WCN_MEM_BASE + 0x4000);
    EQ(p.seg[1].file, 0x10);
    EQ(p.seg[1].mem, 0x1000);
    EQ(wcn_plan(d, len, WCN_MEM_BASE, 0x4fff, &p), WCN_EROOM);
    EQ(wcn_plan(d, len - 1, WCN_MEM_BASE, WCN_MEM_SIZE, &p), WCN_EHASH);
    for (uint32_t cut = 0; cut < HDRS; cut++) {     /* exact-size copies: ASan sees any overread */
        uint8_t *c = malloc(cut ? cut : 1);
        memcpy(c, d, cut);
        EQ(wcn_plan(c, cut, WCN_MEM_BASE, WCN_MEM_SIZE, &p) < 0, 1);
        free(c);
    }
    make(d, 0);                                     /* not relocatable: only where it was linked */
    EQ(wcn_plan(d, len, WCN_MEM_BASE, WCN_MEM_SIZE, &p), WCN_EROOM);
    EQ(wcn_plan(d, len, 0x8b600000, WCN_MEM_SIZE, &p), 0);
    w32(d + 52 + 32 * 3 + 16, 0x1001);              /* more in the file than in memory */
    EQ(wcn_plan(d, len, 0x8b600000, WCN_MEM_SIZE, &p), WCN_EFORMAT);
    make(d, 1u << 27);
    w32(d + 52 + 32 * 3 + 12, 0xfffff800);          /* wraps */
    EQ(wcn_plan(d, len, WCN_MEM_BASE, WCN_MEM_SIZE, &p), WCN_EFORMAT);
    make(d, 1u << 27);
    w32(d + 24, 0x8b605000);                        /* entry outside */
    EQ(wcn_plan(d, len, WCN_MEM_BASE, WCN_MEM_SIZE, &p), WCN_EFORMAT);
}

static uint32_t cfg, spare, seen[16];
static unsigned nseen, busy, slept, stuck;
static uint32_t rd(uint32_t a)
{
    if (a == WCN_SPARE)
        return spare;
    uint32_t v = cfg;
    if (busy || stuck) {
        v |= cfg & 1u << 7 ? 1u << 8 : 0;
        v |= cfg & 1u << 3 ? 1u << 6 : 0;
        busy -= busy != 0;
    }
    return v;
}
static void wr(uint32_t a, uint32_t v)
{
    if (a == WCN_SPARE) {
        spare = v;
        return;
    }
    EQ(a, WCN_PMU_CFG);
    cfg = v;
    seen[nseen++ & 15] = v;
    busy = 3;
}
static void nap(unsigned ms) { slept += ms; }

static void test_iris(void)
{
    static const uint32_t want[] = { 0, 0x30, 0x30, 0xb0, 0x30, 0x38, 0x10 };
    const struct wcn_bus b = { rd, wr, nap };
    spare = 5;
    EQ(wcn_iris(&b, 10), 0);
    EQ(spare, 5 | 1 << 25);
    EQ(nseen, sizeof(want) / 4);
    for (unsigned i = 0; i < sizeof(want) / 4; i++)
        EQ(seen[i], want[i]);
    EQ(slept, 20 + 3 + 3);
    stuck = 1;
    EQ(wcn_iris(&b, 10), WCN_ETIMEOUT);
}

static void test_messages(void)
{
    static uint8_t nv[WCN_NV_FRAG * 2 + 5], out[WCN_NV_PKT_MAX];
    for (unsigned i = 0; i < sizeof(nv); i++)
        nv[i] = (uint8_t)(i * 7);
    EQ(wcn_version_req(out), 8);
    EQ(memcmp(out, "\0\0\0\1\x08\0\0\0", 8), 0);
    EQ(wcn_nv_req(out, nv, sizeof(nv), 0), WCN_NV_PKT_MAX);
    EQ(out[10], 0);
    EQ(wcn_nv_req(out, nv, sizeof(nv), 2), 21);
    EQ(out[4], 21);
    EQ(out[8], 2);
    EQ(out[10], 1);
    EQ(out[12], 5);
    EQ(memcmp(out + 16, nv + 2 * WCN_NV_FRAG, 5), 0);
    EQ(wcn_nv_req(out, nv, sizeof(nv), 3), 0);
    EQ(wcn_nv_req(out, nv, WCN_NV_FRAG, 0), WCN_NV_PKT_MAX);  /* exactly one: it is the last */
    EQ(out[10], 1);
    EQ(wcn_nv_req(out, nv, WCN_NV_FRAG, 1), 0);
    struct wcn_event e;
    EQ(wcn_parse((const uint8_t *)"\1\0\0\1\x0c\0\0\0\1\5\2\3", 12, &e), 0);
    EQ(e.type, WCN_VERSION_RESP);
    EQ(e.version[1], 5);
    EQ(wcn_parse((const uint8_t *)"\3\0\0\1\x09\0\0\0\2", 9, &e), 0);
    EQ(e.status, 2);
    EQ(wcn_parse((const uint8_t *)"\3\0\0\1\x09\0\0\0", 8, &e), WCN_EFORMAT);
    EQ(wcn_parse((const uint8_t *)"\3\0\0", 3, &e), WCN_EFORMAT);
}

static void plan_file(const char *path)
{
    static uint8_t d[65536];
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    uint32_t len = (uint32_t)fread(d, 1, sizeof(d), f);
    fclose(f);
    struct wcn_plan p;
    int rc = wcn_plan(d, len, WCN_MEM_BASE, WCN_MEM_SIZE, &p);
    EQ(rc, 0);
    if (rc)
        return;
    printf("%s: linked at %08x, %x bytes, entry %08x\n", path, p.lo, p.size, p.entry);
    for (unsigned i = 0; i < p.n; i++)
        printf("  b%02u -> %08x: %x of %x bytes\n", p.seg[i].index, p.seg[i].phys, p.seg[i].file, p.seg[i].mem);
}

int main(int argc, char **argv)
{
    test_plan();
    test_iris();
    test_messages();
    if (argc > 1)
        plan_file(argv[1]);
    printf("test_wcnsscore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
