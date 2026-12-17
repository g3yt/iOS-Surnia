/*
 * Host tests for surniamon's portable parts (mon/snap.c, mon/sym.c): the
 * stackshot parser on hand-built buffers in 10B329's layout, the shared cache
 * symbolizer on a synthetic cache, and the kernel symbol table. Run: make test
 *
 * With a path argument (the real dyld_shared_cache_armv7) it also looks up
 * a few known addresses in it, slide 0.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib.h"
#include "snap.h"
#include "sym.h"

static int failures, checks;
#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)
#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
        checks++;                                                              \
        if (_a != _b) {                                                        \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s == %#llx, want %#llx\n", __FILE__, __LINE__, #a, _a, _b); \
        }                                                                      \
    } while (0)
#define CHECK_STR(a, b)                                                        \
    do {                                                                       \
        checks++;                                                              \
        if (strcmp((a), (b)) != 0) {                                           \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s == \"%s\", want \"%s\"\n", __FILE__, __LINE__, #a, (a), (b)); \
        }                                                                      \
    } while (0)

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

/* ---- stackshot ---- */

static uint32_t add_task(uint8_t *b, uint32_t off, int32_t pid, const char *comm, uint32_t nload, uint8_t flags)
{
    uint8_t *p = b + off;
    memset(p, 0, SS_TASK_SIZE);
    put32(p, SS_TASK_MAGIC);
    put32(p + 4, (uint32_t)pid);
    put32(p + 8, nload);
    put64(p + 12, 0x1111);
    put64(p + 20, 0x2222);
    put32(p + 28, 3);   /* suspend count */
    put32(p + 32, 400); /* resident pages */
    put32(p + 36, 77);  /* faults */
    p[48] = flags;
    memcpy(p + 49, comm, strlen(comm) < 17 ? strlen(comm) : 17);
    off += SS_TASK_SIZE;
    for (uint32_t i = 0; i < nload; i++) {
        memset(b + off, 0, SS_LOADINFO_SIZE);
        put32(b + off, 0x1000 + i * 0x100000);
        b[off + 4] = (uint8_t)(0xa0 + i);
        off += SS_LOADINFO_SIZE;
    }
    return off;
}

static uint32_t add_thread(uint8_t *b, uint32_t off, uint64_t tid, uint32_t nk, uint32_t nu, uint8_t flags,
                           int32_t state)
{
    uint8_t *p = b + off;
    memset(p, 0, SS_THREAD_SIZE);
    put32(p, SS_THREAD_MAGIC);
    put32(p + 4, nk);
    put32(p + 8, nu);
    put64(p + 12, 0x80301234);  /* wait event */
    put64(p + 20, 0x80012345);  /* continuation */
    put64(p + 28, tid);
    put64(p + 36, 19200000);    /* 1 s of user time at 19.2 MHz */
    put64(p + 44, 9600000);
    put32(p + 52, (uint32_t)state);
    put32(p + 56, 31);
    p[64] = flags;
    off += SS_THREAD_SIZE;
    if (flags & SS_F_DISPATCH_SERIAL) {
        put64(b + off, 0xdddd);
        off += 8;
    }
    for (uint32_t i = 0; i < nk; i++, off += 8) {
        put32(b + off, 0x80020000 + i * 4);
        put32(b + off + 4, 0xc0000000 + i);
    }
    for (uint32_t i = 0; i < nu; i++, off += 8) {
        put32(b + off, 0x30001000 + i * 0x10);
        put32(b + off + 4, 0x2fff0000 + i);
    }
    return off;
}

static void test_stackshot(void)
{
    static uint8_t b[4096];
    uint32_t off = 0;
    off = add_task(b, off, 0, "kernel_task", 0, 0);
    off = add_thread(b, off, 100, 3, 0, 0, TH_WAIT);
    off = add_task(b, off, 34, "backboardd", 2, SS_F_PID_SUSPENDED);
    off = add_thread(b, off, 200, 0, 4, 0, TH_WAIT | TH_UNINT);
    off = add_thread(b, off, 201, 1, 2, SS_F_DISPATCH_SERIAL, TH_RUN);
    off = add_task(b, off, 40, "a-name-longer-than-17", 0, 0);
    uint32_t len = off;

    struct ss_task tasks[8];
    struct ss_thread threads[8];
    struct ss_snapshot s = { tasks, 8, 0, threads, 8, 0, 0 };
    CHECK_EQ(ss_parse(b, len, &s), 0);
    CHECK_EQ(s.ntasks, 3);
    CHECK_EQ(s.nthreads, 3);
    CHECK_EQ(s.bad_offset, len);
    CHECK_EQ(tasks[0].pid, 0);
    CHECK_STR(tasks[0].comm, "kernel_task");
    CHECK_EQ(tasks[0].nthreads, 1);
    CHECK_EQ(threads[0].nkern, 3);
    CHECK_EQ(ss_frame_pc(threads[0].kframes, 2), 0x80020008);
    CHECK_EQ(tasks[1].pid, 34);
    CHECK_STR(tasks[1].comm, "backboardd");
    CHECK_EQ(tasks[1].flags, SS_F_PID_SUSPENDED);
    CHECK_EQ(tasks[1].suspend_count, 3);
    CHECK_EQ(tasks[1].task_size, 400);
    CHECK_EQ(tasks[1].nload, 2);
    CHECK_EQ(ld_le32(tasks[1].load + SS_LOADINFO_SIZE), 0x101000);
    CHECK_EQ(tasks[1].first_thread, 1);
    CHECK_EQ(tasks[1].nthreads, 2);
    CHECK_EQ(threads[1].tid, 200);
    CHECK_EQ(threads[1].state, TH_WAIT | TH_UNINT);
    CHECK_EQ(threads[1].sched_pri, 31);
    CHECK_EQ(threads[1].wait_event, 0x80301234);
    CHECK_EQ(threads[1].continuation, 0x80012345);
    CHECK_EQ(threads[1].user_time, 19200000);
    CHECK_EQ(threads[1].system_time, 9600000);
    CHECK_EQ(threads[1].nkern, 0);
    CHECK_EQ(threads[1].nuser, 4);
    CHECK_EQ(ss_frame_pc(threads[1].uframes, 0), 0x30001000);
    CHECK_EQ(ss_frame_pc(threads[1].uframes, 3), 0x30001030);
    /* The dispatch serial sits between the header and the frames. */
    CHECK_EQ(threads[2].nkern, 1);
    CHECK_EQ(ss_frame_pc(threads[2].kframes, 0), 0x80020000);
    CHECK_EQ(ss_frame_pc(threads[2].uframes, 1), 0x30001010);
    /* p_comm is 17 bytes in the record, NUL-terminated here. */
    CHECK_STR(tasks[2].comm, "a-name-longer-tha");
    CHECK_EQ(tasks[2].nthreads, 0);

    /* Cut inside the last thread's frames, inside a header, inside a magic. */
    struct ss_snapshot t = { tasks, 8, 0, threads, 8, 0, 0 };
    CHECK_EQ(ss_parse(b, len - SS_TASK_SIZE - 4, &t), SS_ETRUNC);
    CHECK_EQ(t.nthreads, 2);
    CHECK_EQ(ss_parse(b, len - 10, &t), SS_ETRUNC);
    CHECK_EQ(t.bad_offset, len - SS_TASK_SIZE);
    CHECK_EQ(ss_parse(b, len - SS_TASK_SIZE + 2, &t), SS_ETRUNC);
    /* Room for two tasks only. */
    struct ss_snapshot u = { tasks, 2, 0, threads, 8, 0, 0 };
    CHECK_EQ(ss_parse(b, len, &u), SS_EFULL);
    CHECK_EQ(u.ntasks, 2);
    struct ss_snapshot v = { tasks, 8, 0, threads, 2, 0, 0 };
    CHECK_EQ(ss_parse(b, len, &v), SS_EFULL);
    CHECK_EQ(v.nthreads, 2);
    /* A thread with no task before it, and garbage. */
    uint8_t lone[256];
    uint32_t n = add_thread(lone, 0, 1, 0, 0, 0, 0);
    CHECK_EQ(ss_parse(lone, n, &t), SS_EORDER);
    put32(b + SS_TASK_SIZE, 0x12345678);
    CHECK_EQ(ss_parse(b, len, &t), SS_EMAGIC);
    CHECK_EQ(t.bad_offset, SS_TASK_SIZE);
    /* An empty buffer is an empty snapshot. */
    CHECK_EQ(ss_parse(b, 0, &t), 0);
    CHECK_EQ(t.ntasks, 0);
    /* A frame count that cannot fit. */
    n = add_task(lone, 0, 1, "x", 0, 0);
    n = add_thread(lone, n, 1, 0, 0, 0, 0);
    put32(lone + SS_TASK_SIZE + 8, 0x40000000);
    CHECK_EQ(ss_parse(lone, n, &t), SS_ETRUNC);
}

/* ---- shared cache ---- */

/* A cache with one r-x mapping at 0x30000000 (file offset 0), two images:
 *   A at 0x30001000 (__TEXT 0x3000 long): exports _alpha 0x30001100,
 *     _beta 0x30001800 (Thumb, odd in no way: nlist values are even), a
 *     "<redacted>" local in its own table; locals _a_static 0x30001400.
 *   B at 0x30004000 (__TEXT 0x1000 long): no symbols at all.
 * Local symbols info at 0x8000. */
static uint8_t cachebuf[0xa000];

static uint32_t put_nlist(uint8_t *p, uint32_t strx, uint8_t type, uint32_t value)
{
    put32(p, strx);
    p[4] = type;
    p[5] = 1;
    p[6] = p[7] = 0;
    put32(p + 8, value);
    return 12;
}

static uint32_t put_image(uint8_t *c, uint32_t hdr, uint32_t start, uint32_t size, uint32_t symoff, uint32_t nsyms,
                          uint32_t stroff, uint32_t strsize, uint32_t iext, uint32_t next)
{
    uint8_t *h = c + hdr;
    put32(h, 0xfeedface);
    put32(h + 4, 12);
    put32(h + 8, 9);
    put32(h + 12, 6);
    put32(h + 16, 3);
    uint8_t *lc = h + 28;
    put32(lc, 1);
    put32(lc + 4, 56);
    memcpy(lc + 8, "__TEXT", 7);
    put32(lc + 24, start);
    put32(lc + 28, size);
    lc += 56;
    put32(lc, 2);
    put32(lc + 4, 24);
    put32(lc + 8, symoff);
    put32(lc + 12, nsyms);
    put32(lc + 16, stroff);
    put32(lc + 20, strsize);
    lc += 24;
    put32(lc, 0xb);
    put32(lc + 4, 80);
    memset(lc + 8, 0, 72);
    put32(lc + 16, iext);
    put32(lc + 20, next);
    lc += 80;
    put32(h + 20, (uint32_t)(lc - (h + 28)));
    return 0;
}

static void build_cache(void)
{
    uint8_t *c = cachebuf;
    memset(c, 0, sizeof(cachebuf));
    memcpy(c, "dyld_v1   armv7", 16);
    put32(c + 16, 0x58); /* mappingOffset */
    put32(c + 20, 1);
    put32(c + 24, 0x78); /* imagesOffset */
    put32(c + 28, 2);
    put32(c + 0x48, 0x8000); /* localSymbolsOffset */
    put32(c + 0x50, 0x1000);
    put32(c + 0x58, 0x30000000);
    put32(c + 0x60, 0x6000);
    put32(c + 0x68, 0);
    /* images (B listed first: dsc_init sorts) */
    put32(c + 0x78, 0x30004000);
    put32(c + 0x78 + 24, 0x200);
    put32(c + 0x98, 0x30001000);
    put32(c + 0x98 + 24, 0x240);
    memcpy(c + 0x200, "/usr/lib/libB.dylib", 20);
    memcpy(c + 0x240, "/System/Library/Frameworks/A.framework/A", 41);
    /* A's table at 0x6000: [0] <redacted> local, [1] _alpha, [2] _beta, [3] undefined; strings 0x6100 */
    uint8_t *st = c + 0x6100;
    memcpy(st, "\0<redacted>\0_alpha\0_beta\0_undef\0", 33);
    uint32_t o = 0x6000;
    o += put_nlist(c + o, 1, 0x0e, 0x30001700);  /* <redacted>, closer than _alpha but skipped */
    o += put_nlist(c + o, 12, 0x0f, 0x30001100); /* _alpha, N_EXT|N_SECT */
    o += put_nlist(c + o, 19, 0x0f, 0x30001800); /* _beta */
    o += put_nlist(c + o, 25, 0x01, 0x30001900); /* _undef: N_UNDF|N_EXT, skipped */
    put_image(c, 0x1000, 0x30001000, 0x3000, 0x6000, 4, 0x6100, 33, 1, 2);
    put_image(c, 0x4000, 0x30004000, 0x1000, 0, 0, 0, 0, 0, 0);
    /* local symbols info at 0x8000: nlist at +0x100, strings at +0x200, entries at +0x18 */
    uint8_t *ls = c + 0x8000;
    put32(ls, 0x100);
    put32(ls + 4, 2);
    put32(ls + 8, 0x200);
    put32(ls + 12, 32);
    put32(ls + 16, 0x18);
    put32(ls + 20, 2);
    put32(ls + 0x18, 0x4000); /* B: no locals */
    put32(ls + 0x1c, 0);
    put32(ls + 0x20, 0);
    put32(ls + 0x24, 0x1000); /* A: both locals */
    put32(ls + 0x28, 0);
    put32(ls + 0x2c, 2);
    memcpy(ls + 0x200, "\0_a_static\0_stab\0", 18);
    put_nlist(ls + 0x100, 1, 0x0e, 0x30001400);
    put_nlist(ls + 0x10c, 11, 0x24, 0x30001500); /* N_FUN stab: skipped */
}

static void test_cache(void)
{
    build_cache();
    struct dsc d;
    struct dsc_image img[4];
    CHECK_EQ(dsc_init(&d, cachebuf, sizeof(cachebuf), img, 4), 0);
    CHECK_EQ(d.nimg, 2);
    CHECK_EQ(img[0].start, 0x30001000);
    CHECK_EQ(img[1].start, 0x30004000);
    CHECK_EQ(dsc_base(&d), 0x30000000);
    CHECK(d.ls != 0);
    d.slide = 0x00200000;
    char out[64];
    /* Exported and local symbols compete: the closest below wins. */
    CHECK_EQ(dsc_symbolize(&d, 0x30201104, out, sizeof(out)), 0);
    CHECK_STR(out, "alpha+4");
    CHECK_EQ(dsc_symbolize(&d, 0x30201100, out, sizeof(out)), 0);
    CHECK_STR(out, "alpha");
    CHECK_EQ(dsc_symbolize(&d, 0x30201401, out, sizeof(out)), 0); /* Thumb bit dropped */
    CHECK_STR(out, "a_static");
    /* The <redacted> entry at 0x...1700 and the stab at 0x...1500 are skipped. */
    CHECK_EQ(dsc_symbolize(&d, 0x30201710, out, sizeof(out)), 0);
    CHECK_STR(out, "a_static+310");
    CHECK_EQ(dsc_symbolize(&d, 0x30201a00, out, sizeof(out)), 0); /* the undefined one too */
    CHECK_STR(out, "beta+200");
    /* Before any symbol of A, in B, between images, outside the cache. */
    CHECK_EQ(dsc_symbolize(&d, 0x30201010, out, sizeof(out)), 0);
    CHECK_STR(out, "A+10");
    CHECK_EQ(dsc_symbolize(&d, 0x30204020, out, sizeof(out)), 0);
    CHECK_STR(out, "libB.dylib+20");
    CHECK_EQ(dsc_symbolize(&d, 0x30205800, out, sizeof(out)), 0);
    CHECK_STR(out, "cache+5800");
    CHECK_EQ(dsc_symbolize(&d, 0x30001100, out, sizeof(out)), -1); /* unslid: below the mapping */
    CHECK_EQ(dsc_symbolize(&d, 0x30206000, out, sizeof(out)), -1);
    /* A short output buffer truncates. */
    CHECK_EQ(dsc_symbolize(&d, 0x30201104, out, 4), 0);
    CHECK_STR(out, "alp");

    /* Without local symbols. */
    put32(cachebuf + 0x48, 0);
    CHECK_EQ(dsc_init(&d, cachebuf, sizeof(cachebuf), img, 4), 0);
    CHECK(d.ls == 0);
    CHECK_EQ(dsc_symbolize(&d, 0x30001404, out, sizeof(out)), 0);
    CHECK_STR(out, "alpha+304");
    /* Bad inputs. */
    CHECK_EQ(dsc_init(&d, cachebuf, sizeof(cachebuf), img, 1), DSC_EFORMAT);
    CHECK_EQ(dsc_init(&d, cachebuf, 0x40, img, 4), DSC_EMAGIC);
    cachebuf[0] = 'x';
    CHECK_EQ(dsc_init(&d, cachebuf, sizeof(cachebuf), img, 4), DSC_EMAGIC);
}

static void test_ksyms(void)
{
    static const char text[] = "80001000 T _first\n"
                               "80002000 D _data\n"
                               "80003000 T _second\n"
                               "8000400 T _short_address\n"
                               "80005000 T _third";
    struct ksyms k;
    struct ksym tab[8];
    CHECK_EQ(ks_init(&k, text, sizeof(text) - 1, tab, 8), 3);
    char out[64];
    CHECK_EQ(ks_symbolize(&k, 0x80001010, 0x10000, out, sizeof(out)), 0);
    CHECK_STR(out, "first+10");
    CHECK_EQ(ks_symbolize(&k, 0x80002001, 0x10000, out, sizeof(out)), 0); /* data symbols are not used */
    CHECK_STR(out, "first+1000");
    CHECK_EQ(ks_symbolize(&k, 0x80003000, 0x10000, out, sizeof(out)), 0);
    CHECK_STR(out, "second");
    CHECK_EQ(ks_symbolize(&k, 0x80005004, 0x10000, out, sizeof(out)), 0); /* last line, no newline */
    CHECK_STR(out, "third+4");
    CHECK_EQ(ks_symbolize(&k, 0x80000fff, 0x10000, out, sizeof(out)), -1);
    CHECK_EQ(ks_symbolize(&k, 0x80003100, 0x80, out, sizeof(out)), -1);
    /* Room for one. */
    CHECK_EQ(ks_init(&k, text, sizeof(text) - 1, tab, 1), 1);
}

/* The real cache: a few addresses read off the cache with tools on the host. */
static void test_real_cache(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "FAIL: cannot open %s\n", path);
        failures++;
        return;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *m = malloc((size_t)n);
    if (!m || fread(m, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "FAIL: cannot read %s\n", path);
        failures++;
        fclose(f);
        free(m);
        return;
    }
    fclose(f);
    static struct dsc_image img[1024];
    struct dsc d;
    CHECK_EQ(dsc_init(&d, m, (uint32_t)n, img, 1024), 0);
    printf("real cache: %u images, local symbols %s\n", (unsigned)d.nimg, d.ls ? "yes" : "no");
    char out[96];
    CHECK_EQ(dsc_symbolize(&d, 0x31d47af4, out, sizeof(out)), 0);
    CHECK_STR(out, "idRefDictionaryForObject");
    static const uint32_t probes[] = { 0x39378000 + 0x100, 0x310a1000 + 0x4000, 0x31d47000 + 0x9000 };
    for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        CHECK_EQ(dsc_symbolize(&d, probes[i], out, sizeof(out)), 0);
        printf("  %08x %s\n", (unsigned)probes[i], out);
    }
    free(m);
}

int main(int argc, char **argv)
{
    test_stackshot();
    test_cache();
    test_ksyms();
    if (argc > 1)
        test_real_cache(argv[1]);
    printf("mon host tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
