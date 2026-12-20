/*
 * The Adreno 306's SMMU (GPU plan step 5, native path, stage N1): real
 * address translation for the GPU, so it can reach memory that is not
 * physically contiguous (IOSurfaces) through a contiguous GPU address.
 *
 * MSM8916's GPU SMMU (Linux msm8916.dtsi gfx_iommu, "qcom,msm-smmu-v1",
 * qcom,iommu-secure-id 18) has two context banks: GFX3D_USER at 0x01f09000
 * and GFX3D_PRIV at 0x01f0a000. TZ owns the global space (never touched
 * here: reading it reset the 8994) and leaves both banks with SCTLR.M = 0,
 * so the GPU has used physical addresses so far (G0b). The bank registers
 * are those of msm_iommu_hw-v1.h (the ARM SMMU v1 layout).
 *
 * Page tables: the ARMv7 short-descriptor format (TTBCR 0, only TTBR0, the
 * walk non-cacheable: the tables are cleaned to RAM after every change).
 *  - 0x80000000-0xffffffff (RAM and above): identity, 1 MB sections, so every
 *    address the driver already hands the GPU (the pool, the ring, the
 *    fence page) means the same thing with translation on.
 *  - below that, a window for imported memory (gpu_smmu_map), 4 KB pages in
 *    second-level tables made on demand.
 * Attributes: normal non-cacheable (TEX 001, C 0, B 0), full access.
 * Faults (CFRE 0, CFCFG 0): reads as zero, writes ignored, the GPU carries
 * on; FSR/FAR say what happened.
 *
 * gpu_smmu_start, before any client: checks the bank registers take a write
 * (TTBR0 written, read back, restored), builds the tables, and proves
 * translation with the GPU itself (gpusvc.c's smmu_selftest: a write to a
 * remapped page must land in the page it is remapped to). Anything
 * unexpected: translation off again, everything stays as it was (bypass).
 */
#include "kern.h"
#include "msmaudio.h"
#include "gpusvc.h"
#include "msmdrm.h"

#define LOG(fmt, ...) IOLog("msmgpu: smmu: " fmt "\n", ##__VA_ARGS__)

#define CB_PHYS   0x01f09000u             /* GFX3D_USER; GFX3D_PRIV follows at +0x1000 */
#define CB_LEN    0x2000u
#define NCB       2

/* Its clocks (mainline gcc-msm8916.c): APCS_SMMU_CLOCK_BRANCH_ENA_VOTE bits,
 * each branch's halt register bit 31 = off. Without the cfg clock a read of
 * the bank registers aborts on the bus (run N1a: a panic at boot); G0b voted
 * cfg and tcu before its read. Translation also needs the GPU's TBU and the
 * TCU's AHB clock. */
#define GCC_VOTE_PHYS 0x01845000u                 /* +0x00c */
#define GCC_HALT_PHYS 0x01812000u
#define VOTE_OFF      0x00cu
static const struct { const char *name; uint32_t bit, halt; } smmu_clk[] = {
    { "smmu_cfg", 12, 0x038 }, { "gfx_tcu", 2, 0x020 }, { "gfx_tbu", 3, 0x010 }, { "gtcu_ahb", 13, 0x044 },
};
#define NCLK (sizeof smmu_clk / sizeof smmu_clk[0])

#define CB_SCTLR      0x000
#define CB_TTBR0      0x020
#define CB_TTBR1      0x028
#define CB_TTBCR      0x030
#define CB_CONTEXTIDR 0x034
#define CB_PRRR       0x038
#define CB_NMRR       0x03c
#define CB_FSR        0x058
#define CB_FAR        0x060
#define CB_FSYNR0     0x068
#define CB_TLBIALL    0x618
#define CB_TLBSYNC    0x7f0
#define CB_TLBSTATUS  0x7f4

#define SCTLR_M       (1u << 0)
#define SCTLR_TRE     (1u << 1)
#define SCTLR_AFE     (1u << 2)
#define SCTLR_CFRE    (1u << 5)
#define SCTLR_CFIE    (1u << 6)
#define SCTLR_CFCFG   (1u << 7)

/* short descriptors */
#define L1_SECTION(pa) (((pa) & 0xfff00000u) | (1u << 12) /* TEX 001 */ | (3u << 10) /* AP 11 */ | 0x2u)
#define L1_TABLE(pa)   (((pa) & 0xfffffc00u) | 0x1u)
#define L2_PAGE(pa)    (((pa) & 0xfffff000u) | (1u << 6) /* TEX 001 */ | (3u << 4) /* AP 11 */ | 0x2u)
#define IDENTITY_FROM  0x80000000u

static struct {
    volatile uint8_t *cb;           /* both banks */
    uint32_t sctlr0[NCB], ttbr0_0[NCB], ttbcr0[NCB];   /* as TZ left them */
    struct gbo *l1_bo;
    uint32_t *l1, l1_phys;          /* 16 KB, 16 KB aligned, inside l1_bo */
    struct gbo *l2_bo[64];          /* each holds 4 second-level tables (1 KB) */
    unsigned nl2_bo, l2_used;       /* tables handed out from the last one */
    int state;                      /* 1 translating; 0 not tried; < 0 the step that failed */
    uint32_t mapped_pages;
} s;

static uint32_t rd(int cb, uint32_t off) { return *(volatile uint32_t *)(s.cb + cb * 0x1000u + off); }
static void wr(int cb, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(s.cb + cb * 0x1000u + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

int gpu_smmu_on(void) { return s.state == 1; }

static void clean(const void *p, uint32_t len)
{
    flush_dcache((uint32_t)(uintptr_t)p, len, 0);
    __asm__ volatile("dsb sy" ::: "memory");
}

static void tlb_flush(void)
{
    for (int cb = 0; cb < NCB; cb++) {
        wr(cb, CB_TLBIALL, 0);
        wr(cb, CB_TLBSYNC, 0);
        for (int i = 0; i < 100000 && (rd(cb, CB_TLBSTATUS) & 1u); i++)
            ;
    }
}

/* The second-level table of the 1 MB at va: made (as identity, or empty
 * below the identity range) when va's first-level entry is not one yet. */
static uint32_t *l2_of(uint32_t va, int make)
{
    uint32_t i = va >> 20, e = s.l1[i];
    if ((e & 3u) == 1u)
        return (uint32_t *)gpu_pool_kva(e & 0xfffffc00u);
    if (!make)
        return NULL;
    if (!s.nl2_bo || s.l2_used == 4) {
        if (s.nl2_bo == sizeof s.l2_bo / sizeof s.l2_bo[0])
            return NULL;
        struct gbo *bo = gpu_bo_new(4096, MSM_BO_WC);
        if (!bo)
            return NULL;
        s.l2_bo[s.nl2_bo++] = bo;
        s.l2_used = 0;
    }
    struct gbo *bo = s.l2_bo[s.nl2_bo - 1];
    uint32_t phys = bo->phys + s.l2_used * 1024u;
    uint32_t *t = (uint32_t *)(bo->va + s.l2_used * 1024u);
    s.l2_used++;
    for (uint32_t k = 0; k < 256; k++)
        t[k] = (e & 3u) == 2u ? L2_PAGE((i << 20) | (k << 12)) : 0;
    clean(t, 1024);
    s.l1[i] = L1_TABLE(phys);
    clean(&s.l1[i], 4);
    return t;
}

/* va (page aligned) -> pa for n pages; 0 or -1 (no table memory). */
int gpu_smmu_map(uint32_t va, const uint32_t *pa, uint32_t n)
{
    for (uint32_t k = 0; k < n; k++) {
        uint32_t v = va + k * 4096u, *t = l2_of(v, 1);
        if (!t)
            return -1;
        t[(v >> 12) & 255u] = L2_PAGE(pa[k]);
        clean(&t[(v >> 12) & 255u], 4);
    }
    s.mapped_pages += n;
    if (s.state == 1)
        tlb_flush();
    return 0;
}

/* Back to identity (RAM) or nothing (the window). */
void gpu_smmu_unmap(uint32_t va, uint32_t n)
{
    for (uint32_t k = 0; k < n; k++) {
        uint32_t v = va + k * 4096u, *t = l2_of(v, 0);
        if (!t)
            continue;
        t[(v >> 12) & 255u] = v >= IDENTITY_FROM ? L2_PAGE(v) : 0;
        clean(&t[(v >> 12) & 255u], 4);
    }
    s.mapped_pages -= n < s.mapped_pages ? n : s.mapped_pages;
    if (s.state == 1)
        tlb_flush();
}

static void set_translation(int on)
{
    for (int cb = 0; cb < NCB; cb++) {
        if (on) {
            wr(cb, CB_SCTLR, s.sctlr0[cb] & ~(SCTLR_M | SCTLR_TRE | SCTLR_AFE | SCTLR_CFRE | SCTLR_CFIE |
                                              SCTLR_CFCFG));
            wr(cb, CB_TTBCR, 0);
            wr(cb, CB_TTBR0, s.l1_phys);
            wr(cb, CB_CONTEXTIDR, 0);
            wr(cb, CB_FSR, 0xffffffffu);            /* write-one-to-clear */
        }
    }
    tlb_flush();
    for (int cb = 0; cb < NCB; cb++) {
        if (on) {
            wr(cb, CB_SCTLR, (rd(cb, CB_SCTLR) & ~(SCTLR_TRE | SCTLR_AFE | SCTLR_CFRE | SCTLR_CFIE | SCTLR_CFCFG)) |
                                 SCTLR_M);
        } else {
            wr(cb, CB_SCTLR, s.sctlr0[cb]);
            wr(cb, CB_TTBR0, s.ttbr0_0[cb]);
            wr(cb, CB_TTBCR, s.ttbcr0[cb]);
        }
    }
    tlb_flush();
}

/* The fault state of both banks, for the logs. */
static void log_faults(const char *when)
{
    for (int cb = 0; cb < NCB; cb++)
        LOG("%s: bank %d SCTLR %08x TTBR0 %08x FSR %08x FAR %08x FSYNR0 %08x", when, cb, rd(cb, CB_SCTLR),
            rd(cb, CB_TTBR0), rd(cb, CB_FSR), rd(cb, CB_FAR), rd(cb, CB_FSYNR0));
}

/* Steps 1-3 (registers, tables, translation on). The GPU proof is the
 * caller's (gpusvc.c); it calls gpu_smmu_result with what it saw. */
/* Votes the SMMU's clocks on and waits for each to run; 0 when all do. */
static int clocks_on(void)
{
    volatile uint32_t *vote = (volatile uint32_t *)(uintptr_t)ml_io_map(GCC_VOTE_PHYS, 0x1000);
    volatile uint32_t *halt = (volatile uint32_t *)(uintptr_t)ml_io_map(GCC_HALT_PHYS, 0x1000);
    if (!vote || !halt)
        return -1;
    uint32_t bits = 0;
    for (unsigned i = 0; i < NCLK; i++)
        bits |= 1u << smmu_clk[i].bit;
    uint32_t before = vote[VOTE_OFF / 4];
    vote[VOTE_OFF / 4] = before | bits;
    __asm__ volatile("dsb sy" ::: "memory");
    int off = 0;
    for (int t = 0; t < 200; t++) {
        off = 0;
        for (unsigned i = 0; i < NCLK; i++)
            off |= (halt[smmu_clk[i].halt / 4] >> 31) << i;
        if (!off)
            break;
        IODelay(10);
    }
    LOG("clocks: vote %08x -> %08x; %s %08x, %s %08x, %s %08x, %s %08x", before, vote[VOTE_OFF / 4],
        smmu_clk[0].name, halt[smmu_clk[0].halt / 4], smmu_clk[1].name, halt[smmu_clk[1].halt / 4],
        smmu_clk[2].name, halt[smmu_clk[2].halt / 4], smmu_clk[3].name, halt[smmu_clk[3].halt / 4]);
    return off ? -1 : 0;
}

int gpu_smmu_prepare(void)
{
    if (clocks_on()) {
        LOG("a clock did not start: not touched, left in bypass");
        return s.state = -5;
    }
    s.cb = (volatile uint8_t *)(uintptr_t)ml_io_map(CB_PHYS, CB_LEN);
    if (!s.cb)
        return s.state = -1;
    for (int cb = 0; cb < NCB; cb++) {
        s.sctlr0[cb] = rd(cb, CB_SCTLR);
        s.ttbr0_0[cb] = rd(cb, CB_TTBR0);
        s.ttbcr0[cb] = rd(cb, CB_TTBCR);
        LOG("bank %d as TZ left it: SCTLR %08x TTBR0 %08x TTBR1 %08x TTBCR %08x CONTEXTIDR %08x PRRR %08x NMRR %08x "
            "FSR %08x", cb, s.sctlr0[cb], s.ttbr0_0[cb], rd(cb, CB_TTBR1), s.ttbcr0[cb], rd(cb, CB_CONTEXTIDR),
            rd(cb, CB_PRRR), rd(cb, CB_NMRR), rd(cb, CB_FSR));
    }
    /* Do the bank registers take a write? (M is 0: nothing uses them yet.) */
    for (int cb = 0; cb < NCB; cb++) {
        wr(cb, CB_TTBR0, 0x5a5a4000u);
        uint32_t got = rd(cb, CB_TTBR0);
        wr(cb, CB_TTBR0, s.ttbr0_0[cb]);
        if ((got & 0xffffc000u) != 0x5a5a4000u) {
            LOG("bank %d: TTBR0 does not take a write (read %08x): secure, left in bypass", cb, got);
            return s.state = -2;
        }
    }
    /* The first-level table: 16 KB aligned to 16 KB, from the pool. */
    s.l1_bo = gpu_bo_new(32768, MSM_BO_WC);
    if (!s.l1_bo)
        return s.state = -3;
    uint32_t off = (16384u - (s.l1_bo->phys & 16383u)) & 16383u;
    s.l1 = (uint32_t *)(s.l1_bo->va + off);
    s.l1_phys = s.l1_bo->phys + off;
    for (uint32_t i = 0; i < 4096; i++)
        s.l1[i] = (i << 20) >= IDENTITY_FROM ? L1_SECTION(i << 20) : 0;
    clean(s.l1, 16384);
    return 0;
}

/* Translation on (after the caller remapped its test page). */
void gpu_smmu_enable(void)
{
    set_translation(1);
    s.state = 1;
    log_faults("translating");
}

/* The GPU's verdict: ok = the remapped write landed where it should. */
void gpu_smmu_result(int ok, uint32_t in_target, uint32_t in_original)
{
    if (ok) {
        LOG("translation WORKS (the GPU's write reached the remapped page: %08x; the original page holds %08x); "
            "identity for RAM, window below %08x for imports",
            in_target, in_original, IDENTITY_FROM);
        log_faults("after the test");
        return;
    }
    LOG("translation test failed (remapped page %08x, original page %08x): back to bypass", in_target, in_original);
    log_faults("failed test");
    set_translation(0);
    s.state = -4;
}

void gpu_smmu_report(void)
{
    if (!s.cb) {
        LOG("not tried (state %d)", s.state);
        return;
    }
    LOG("state %d (1 = translating), %u pages mapped, %u second-level tables; bank 0 FSR %08x FAR %08x", s.state,
        s.mapped_pages, s.nl2_bo * 4u - (s.nl2_bo ? 4u - s.l2_used : 0), rd(0, CB_FSR), rd(0, CB_FAR));
}
