/*
 * surnia shim: milestone 1 (boot, display, logs) and milestone 2 (load and
 * start the iOS 6 kernel from the payload; see xnu.c).
 *
 * LK (aboot) jumps here in AArch32 SVC with r2 = its device tree, exactly
 * as it would start a 32-bit Linux zImage. This stage takes the CPU over
 * from LK, finds the panel LK left scanning out, and reports everything
 * it learns on the screen and in the persistent RAM log. It is the base
 * the XNU loader (milestone 2) grows from: the device tree, memory map,
 * payload and framebuffer it discovers are what that stage hands to the
 * kernel as boot_args and the Apple device tree.
 */
#include "arch.h"
#include "console.h"
#include "fb.h"
#include "fdt.h"
#include "hw.h"
#include "lib.h"
#include "log.h"
#include "mdp.h"
#include "memmap.h"
#include "payload.h"
#include "lzss.h"
#include "mmu.h"
#include "plog.h"
#include "smp.h"
#include "soc.h"
#include "xnu.h"
#include "xnu_dev.h"

#ifndef SHIM_VERSION
#define SHIM_VERSION "m1"
#endif
/* Persistent log: 1 MiB at the top of DRAM, above LK's fastboot download area. */
#ifndef PLOG_BASE
#define PLOG_BASE 0xBFF00000u
#endif
#ifndef PLOG_SIZE
#define PLOG_SIZE 0x00100000u
#endif
/* Last 4 KiB of the persistent region: the kernel-run record (post-mortem),
 * and the SMP pen and mailbox (smp.h) in the same page. */
#define XREC_AREA 0x1000u
#define XREC ((volatile struct xnu_record *)(uintptr_t)(PLOG_BASE + PLOG_SIZE - XREC_AREA))
/* Below that, the SMP bring-up table (smp.h); the log proper ends there. */
#define PLOG_LOG_SIZE (SMP_TTB_PHYS - PLOG_BASE)
_Static_assert(PLOG_BASE + PLOG_SIZE - XREC_AREA == SMP_PAGE_PHYS, "XREC and SMP page");
_Static_assert(SMP_TTB_PHYS >= PLOG_BASE && SMP_TTB_PHYS + SMP_TTB_SIZE <= SMP_PAGE_PHYS, "bring-up table");

#define TEXT_SCALE 2
#define HOLD_REBOOT_US 1500000ull
#define SHORT_PRESS_US 800000ull

struct boot_entry {
    uint32_t r0, r1, r2;
    uint32_t cpsr;
    uint32_t sctlr;
    uint32_t load_addr;
};

struct fault_frame {
    uint32_t spsr, sp_svc, lr_svc;
    uint32_t r[13];
    uint32_t pc;
};

extern uint8_t __image_start[], __bss_end[];

static struct plog plog;
static struct console con;
static struct fb fb;
static struct mdp_scanout scanout;
static struct mdp_snapshot snap;
static int have_fb;
static struct dt_info dt;
static struct memmap mm;
static struct shim_config cfg;
static uint32_t status_y;
static uint64_t t_boot;
/* When each step ended, ms on the counter (which the kernel's heartbeat lines
 * go by too); logged before the jump on a line the kernel copies ("smp"). */
static uint32_t stamps[10];
static unsigned stamp_n;
static void stamp(void)
{
    if (stamp_n < sizeof(stamps) / sizeof(stamps[0]))
        stamps[stamp_n++] = (uint32_t)(timer_us() / 1000u);
}
static int viewer_on;                   /* 0 off, VIEW_PANIC or VIEW_PREV */
static uint32_t viewer_page;
#define VIEW_PANIC 1
#define VIEW_PREV  2
static struct payload_entry kernel_ent, devtree_ent, ramdisk_ent;
static struct payload_entry logo_ent;
static int have_kernel;

static void display_flush(void)
{
    if (have_fb)
        mdp_kick(&scanout);
}

/* One line of progress in the status bar (used by long post-mortem steps). */
void shim_status(const char *text)
{
    if (!have_fb)
        return;
    char line[40];
    k_snprintf(line, sizeof(line), " %-32s", text);
    fb_text(&fb, 4, status_y, line, TEXT_SCALE, C_BLACK, C_ORANGE);
    display_flush();
}

static void buzz(uint32_t times, uint32_t ms)
{
    if (!cfg.vibrate)
        return;
    for (uint32_t i = 0; i < times; i++) {
        pmic_vibrate(ms);
        mdelay(ms);
    }
}

static const char *restart_name(uint32_t r)
{
    if (r == RESTART_REASON_BOOTLOADER)
        return "fastboot";
    if (r == RESTART_REASON_RECOVERY)
        return "recovery";
    return "?";
}

__attribute__((noreturn)) static void reboot_to(uint32_t reason, uint32_t why)
{
    klog(CON_WARN, "rebooting to %s\n", restart_name(reason));
    plog_set_flags(&plog, PLOG_F_REBOOT | why, reason);
    buzz(1, 60);
    soc_reboot(reason);
}

/* ---------------- boot reports ---------------- */

static void report_cpu(const struct boot_entry *be, uint32_t wdt_en)
{
    klog(CON_NORMAL, "LK r0 %x r1 %x dtb %08x\n", be->r0, be->r1, be->r2);
    klog(CON_NORMAL, "load %08x link %08x\n", be->load_addr, (uint32_t)(uintptr_t)__image_start);
    klog(CON_NORMAL, "MIDR %08x MPIDR %08x\n", read_midr(), read_mpidr());
    klog(CON_NORMAL, "entry CPSR %08x SCTLR %08x\n", be->cpsr, be->sctlr);
    klog(CON_NORMAL, "now   CPSR %08x SCTLR %08x\n", read_cpsr(), read_sctlr());
    klog(CON_NORMAL, "CNTFRQ %u WDT_EN %x\n", timer_freq(), wdt_en);
}

static void report_dt(const struct boot_entry *be)
{
    if (be->r2 < DRAM_BASE || be->r2 >= DRAM_END) {
        klog(CON_BAD, "DTB pointer %08x is not in DRAM\n", be->r2);
        return;
    }
    int rc = dt_parse((const void *)(uintptr_t)be->r2, DRAM_END - be->r2 < 0x400000u ? DRAM_END - be->r2 : 0x400000u, &dt);
    if (rc) {
        klog(CON_BAD, "DTB at %08x unreadable (%d)\n", be->r2, rc);
        return;
    }
    klog(CON_GOOD, "DTB ok: %s\n", dt.model[0] ? dt.model : "(no model)");
    klog(CON_DIM, " compat %s\n", dt.compatible);
    if (dt.n_msm_id)
        klog(CON_DIM, " msm-id %u/%x board-id %x/%x\n", dt.msm_id[0], dt.n_msm_id > 1 ? dt.msm_id[1] : 0,
             dt.n_board_id ? dt.board_id[0] : 0, dt.n_board_id > 1 ? dt.board_id[1] : 0);
    for (int i = 0; i < dt.nram; i++)
        klog(CON_NORMAL, "RAM %08llx+%08llx %lluM\n", (unsigned long long)dt.ram[i].base,
             (unsigned long long)dt.ram[i].size, (unsigned long long)(dt.ram[i].size >> 20));
    for (int i = 0; i < dt.nrsv; i++)
        klog(CON_DIM, "r %08llx+%08llx %.13s\n", (unsigned long long)dt.rsv[i].base,
             (unsigned long long)dt.rsv[i].size, dt.rsv[i].label);
    if (dt.ndynamic)
        klog(CON_DIM, " %d Linux-placed pools ignored\n", dt.ndynamic);
    if (dt.rsv_truncated)
        klog(CON_WARN, "reserved list cut at %d\n", DT_MAX_RSV);
    if (dt.has_initrd)
        klog(CON_NORMAL, "initrd %08llx-%08llx\n", (unsigned long long)dt.initrd_start,
             (unsigned long long)dt.initrd_end);
    klog(CON_DIM, "cmdline: %.150s\n", dt.bootargs);
}

/* Where the payload in use lies, for the memory map. */
static uint32_t payload_base, payload_size;

/*
 * The kernel-slot payload (payload.h): read only when the initrd holds an
 * empty container, which is what the image builder puts there in that case.
 * It may run up to LK's device tree (r2) or, without one, to 0x81E00000.
 */
static int open_kslot_payload(struct payload *pl, const struct boot_entry *be)
{
    uint32_t base = (uint32_t)(uintptr_t)__image_start + PAYLOAD_KSLOT_OFFSET;
    uint32_t end = be->r2 > base && be->r2 < DRAM_END ? be->r2 : 0x81E00000u;
    if ((uintptr_t)__bss_end > base || end <= base)
        return -1;
    int rc = payload_open(pl, (const void *)(uintptr_t)base, end - base);
    if (rc) {
        klog(CON_BAD, "kernel-slot payload at %08x bad (%d)\n", base, rc);
        return rc;
    }
    klog(CON_GOOD, "payload in the kernel slot at %08x+%x\n", base, pl->size);
    return 0;
}

/*
 * The LZMA root filesystem in fastboot's download buffer (payload.h): parts
 * "ramdisk", "ramdisk.1", ... cut around what LK overwrites after the
 * download (surnia_bootimg.py LK_HOLES), joined when moved; root_size 0 if none.
 */
#define ROOT_PARTS 4
#define ROOT_CRC_CHUNK 0x100000u
static struct payload_entry root_part[ROOT_PARTS];
static uint32_t root_nparts, root_size;
static const uint8_t *root_crcs;    /* crc32 of each MiB of the joined stream, or 0 */
static struct xnu_split root_split;
static uint32_t root_dst;           /* where the LZMA stream is moved before decoding */

static uint32_t round_to(uint32_t v, uint32_t a)
{
    return (v + a - 1) & ~(a - 1);
}

/*
 * The container appended to the boot image that `fastboot boot` left at
 * the start of LK's download buffer. RAM keeps what an earlier download left
 * past a shorter image, so the container must carry this image's id (the
 * header's SHA-1 field) in its "boot-id" entry.
 */
static struct payload appended;
static int have_appended;

static void find_appended(void)
{
    const uint8_t *b = (const uint8_t *)(uintptr_t)FASTBOOT_BUF_BASE;
    if (k_strncmp((const char *)b, "ANDROID!", 8)) {
        klog(CON_DIM, "no boot image at %08x: nothing appended\n", FASTBOOT_BUF_BASE);
        return;
    }
    uint32_t ps = ld_le32(b + 36), off;
    if (ps < 2048 || ps > 65536 || (ps & (ps - 1)))
        return;
    off = ps;
    static const uint8_t size_at[4] = { 8, 16, 24, 40 };   /* kernel, ramdisk, second, dt */
    for (int i = 0; i < 4; i++) {
        uint32_t n = ld_le32(b + size_at[i]);
        if (n > FASTBOOT_BUF_SIZE)
            return;
        off += round_to(n, ps);
    }
    off = round_to(off, 0x1000);
    struct payload pl;
    if (off >= FASTBOOT_BUF_SIZE - PAYLOAD_HDR_SIZE ||
        payload_open(&pl, b + off, FASTBOOT_BUF_SIZE - off)) {
        klog(CON_DIM, "no appended container at %08x\n", FASTBOOT_BUF_BASE + off);
        return;
    }
    /* payload_entry_at, not payload_find: that would hash the 233 MiB entry, uncached. */
    struct payload_entry e;
    int id_ok = 0;
    for (uint32_t i = 0; i < pl.count; i++)
        if (!payload_entry_at(&pl, i, &e) && !k_strcmp(e.name, "boot-id") && e.size == 32 &&
            crc32(0, e.data, 32) == e.crc && !k_memcmp(e.data, b + 576, 32))
            id_ok = 1;
    if (!id_ok) {
        klog(CON_WARN, "container at %08x is from another image\n", FASTBOOT_BUF_BASE + off);
        return;
    }
    appended = pl;
    have_appended = 1;
}

/* The root filesystem in it, or the modem's firmware (modem.c). */
static int appended_modem;

static void find_root(void)
{
    find_appended();
    if (!have_appended)
        return;
    struct payload pl = appended;
    struct payload_entry e;
    for (uint32_t i = 0; i < pl.count; i++)
        if (!payload_entry_at(&pl, i, &e) && !k_strcmp(e.name, "modem.mdt"))
            appended_modem = 1;
    if (appended_modem)
        return;
    for (uint32_t k = 0; k < ROOT_PARTS; k++) {
        char want[16] = "ramdisk";
        if (k) {
            want[7] = '.';
            want[8] = (char)('0' + k);
            want[9] = '\0';
        }
        uint32_t i;
        for (i = 0; i < pl.count; i++)
            if (!payload_entry_at(&pl, i, &e) && !k_strcmp(e.name, want))
                break;
        if (i == pl.count)
            break;
        if (!k && (!(e.flags & PAYLOAD_F_LZMA) || e.size < PAYLOAD_LZMA_HDR ||
                   k_strncmp((const char *)e.data, PAYLOAD_LZMA_MAGIC, 8))) {
            klog(CON_BAD, "root container's ramdisk entry is not LZMA\n");
            return;
        }
        if (e.size > FASTBOOT_BUF_SIZE - root_size)
            return;
        root_part[k] = e;
        root_size += e.size;
        root_nparts = k + 1;
    }
    if (!root_nparts) {
        klog(CON_BAD, "root container has no LZMA ramdisk entry\n");
        return;
    }
    for (uint32_t i = 0; i < pl.count; i++)
        if (!payload_entry_at(&pl, i, &e) && !k_strcmp(e.name, "root-crcs") &&
            e.size == (root_size + ROOT_CRC_CHUNK - 1) / ROOT_CRC_CHUNK * 4)
            root_crcs = e.data;
    klog(CON_GOOD, "root: %uM LZMA in %u part%s at %08x -> %uM\n", root_size >> 20, root_nparts,
         root_nparts == 1 ? "" : "s", (uint32_t)(uintptr_t)root_part[0].data, ld_le32(root_part[0].data + 8) >> 20);
    if (!root_crcs)
        klog(CON_WARN, "root: no per-MiB CRCs; damage shows only after decoding\n");
}

/* Download-buffer address of byte `off` of the joined stream. */
static uint32_t root_src_addr(uint32_t off)
{
    for (uint32_t k = 0; k < root_nparts; k++) {
        if (off < root_part[k].size)
            return (uint32_t)(uintptr_t)root_part[k].data + off;
        off -= root_part[k].size;
    }
    return 0;
}

/*
 * Join the parts at root_dst (cached: run under cached_on) and check every MiB
 * against root-crcs, naming the download-buffer addresses something
 * overwrote between fastboot's download and the shim. 0 if all match.
 */
static int root_gather(void)
{
    uint8_t *d = (uint8_t *)(uintptr_t)root_dst;
    uint32_t at = 0;
    for (uint32_t k = 0; k < root_nparts; k++) {
        k_copy32(d + at, root_part[k].data, root_part[k].size);
        at += root_part[k].size;
    }
    if (!root_crcs)
        return 0;
    uint32_t bad = 0;
    for (uint32_t off = 0; off < root_size; off += ROOT_CRC_CHUNK) {
        uint32_t n = root_size - off < ROOT_CRC_CHUNK ? root_size - off : ROOT_CRC_CHUNK;
        if (crc32(0, d + off, n) == ld_le32(root_crcs + off / ROOT_CRC_CHUNK * 4))
            continue;
        if (bad++ < 6)
            klog(CON_BAD, " root MiB %u damaged: download %08x-%08x\n", off >> 20, root_src_addr(off),
                 root_src_addr(off + n - 1) + 1);
    }
    if (bad)
        klog(CON_BAD, "root: %u of %u MiB damaged in the download buffer\n", bad,
             (root_size + ROOT_CRC_CHUNK - 1) >> 20);
    return bad ? -1 : 0;
}

static int wcnss_bad;       /* a radio file failed its CRC */

static void load_payload(const struct boot_entry *be)
{
    struct payload pl;
    struct payload_entry e;

    config_defaults(&cfg);
    if (!dt.has_initrd) {
        klog(CON_WARN, "no initrd: default config\n");
        return;
    }
    uint64_t len = dt.initrd_end - dt.initrd_start;
    int rc = payload_open(&pl, (const void *)(uintptr_t)dt.initrd_start, (uint32_t)len);
    if (rc) {
        klog(CON_BAD, "payload bad (%d): defaults\n", rc);
        return;
    }
    if (pl.count == 0 && open_kslot_payload(&pl, be))
        return;
    payload_base = (uint32_t)(uintptr_t)pl.base;
    payload_size = pl.size;
    klog(CON_GOOD, "payload: %u entries\n", pl.count);
    int nk = 0;
    for (uint32_t i = 0; i < pl.count; i++) {
        if (payload_get(&pl, i, &e))
            continue;
        klog(e.crc_ok ? CON_DIM : CON_BAD, " %-14s %8u crc %s\n", e.name, e.size, e.crc_ok ? "ok" : "BAD");
        if (!e.crc_ok && !k_strncmp(e.name, "wcnss.", 6))
            wcnss_bad = 1;
        if (e.crc_ok && !k_strcmp(e.name, "kernel")) {
            kernel_ent = e;
            nk |= 1;
        } else if (e.crc_ok && !k_strcmp(e.name, "devicetree")) {
            devtree_ent = e;
            nk |= 2;
        } else if (e.crc_ok && !k_strcmp(e.name, "ramdisk")) {
            ramdisk_ent = e;          /* optional: the kernel's root filesystem image */
        } else if (e.crc_ok && !k_strcmp(e.name, "logo")) {
            logo_ent = e;             /* optional: shown instead of "starting iOS" */
        }
    }
    have_kernel = nk == 3;
    if (!payload_find(&pl, "config", &e)) {
        int unknown = config_parse(&cfg, (const char *)e.data, e.size);
        if (unknown)
            klog(CON_WARN, "config: %d lines not understood\n", unknown);
    }
    if (!payload_find(&pl, "build-info", &e)) {
        uint32_t n = 0;
        while (n < e.size && n < 60 && e.data[n] != '\n')
            n++;
        klog(CON_DIM, " built: %.*s\n", (int)n, (const char *)e.data);
    }
    klog(CON_NORMAL, "config: deadline=%us vibrate=%u\n", cfg.deadline_s, cfg.vibrate);
    if (have_kernel)
        klog(CON_NORMAL, "config: xnu=%u wait=%us wdt=%us\n", cfg.xnu, cfg.xnu_wait_s, cfg.watchdog_s);
    if (have_kernel)
        find_root();
}

static void build_memmap(const struct boot_entry *be)
{
    memmap_init(&mm, &dt);
    memmap_add_busy(&mm, (uintptr_t)__image_start, (uintptr_t)__bss_end - (uintptr_t)__image_start, "shim");
    if (be->r2 >= DRAM_BASE && be->r2 < DRAM_END)
        memmap_add_busy(&mm, be->r2, 0x100000, "lk-dtb");
    if (dt.has_initrd)
        memmap_add_busy(&mm, dt.initrd_start, dt.initrd_end - dt.initrd_start, "initrd");
    if (payload_size && payload_base != dt.initrd_start)
        memmap_add_busy(&mm, payload_base, payload_size, "payload");

    if (mm.nram && !memmap_in_ram(&mm, PLOG_BASE, PLOG_SIZE))
        klog(CON_BAD, "plog %08x not in RAM!\n", PLOG_BASE);
    int ov = memmap_overlap(&mm, PLOG_BASE, PLOG_SIZE);
    if (ov >= 0)
        klog(CON_BAD, "plog %08x overlaps %s\n", PLOG_BASE, mm.busy[ov].what);
    memmap_add_busy(&mm, PLOG_BASE, PLOG_SIZE, "plog");
}

/* ---- the root filesystem's split layout (xnu.h) ---- */

struct free_list {
    uint64_t base[16], size[16];
    int n;
};

static void collect_free(void *ctx, uint64_t base, uint64_t size)
{
    struct free_list *f = ctx;
    if (f->n < 16) {
        f->base[f->n] = base;
        f->size[f->n] = size;
        f->n++;
    }
}

/* 1 if every busy range overlapping [a, b) is one of the device tree's carve-outs. */
static int only_carveouts(uint64_t a, uint64_t b)
{
    for (int i = 0; i < mm.nbusy; i++) {
        const struct busy *u = &mm.busy[i];
        if (u->base >= b || u->base + u->size <= a)
            continue;
        int dt_rsv = 0;
        for (int r = 0; r < dt.nrsv; r++)
            if (dt.rsv[r].base == u->base && dt.rsv[r].size == u->size)
                dt_rsv = 1;
        if (!dt_rsv)
            return 0;
    }
    return 1;
}

/*
 * Before the kernel is expanded: choose the two ranges (the highest free one
 * and the one just below it), keep the low one for the kernel, device tree
 * and decoded root, and reserve the top of the high one, under /pram, for the
 * LZMA stream, which is moved there just before decoding (its download-buffer
 * copy is inside the low range).
 */
static void plan_root(void)
{
    if (!root_size)
        return;
    struct free_list f;
    k_memset(&f, 0, sizeof(f));
    memmap_free_ranges(&mm, 0x1000, collect_free, &f);
    int hi = -1, lo = -1;
    for (int i = 0; i < f.n; i++)
        if (hi < 0 || f.base[i] > f.base[hi])
            hi = i;
    for (int i = 0; i < f.n && hi >= 0; i++)
        if (i != hi && f.base[i] + f.size[i] <= f.base[hi] && (lo < 0 || f.base[i] > f.base[lo]))
            lo = i;
    if (lo < 0 || f.base[hi] + f.size[hi] > 0x100000000ull ||
        !only_carveouts(f.base[lo] + f.size[lo], f.base[hi])) {
        klog(CON_BAD, "root: no pair of free ranges to span\n");
        root_size = 0;
        return;
    }
    root_split.lo_base = (uint32_t)f.base[lo];
    root_split.lo_end = (uint32_t)(f.base[lo] + f.size[lo]);
    root_split.hi_base = (uint32_t)f.base[hi];
    root_split.hi_end = (uint32_t)(f.base[hi] + f.size[hi]);
    uint32_t pram = (root_split.hi_end & ~(XNU_SECTION - 1)) - XNU_PRAM_SIZE;
    /* The parts lie in order in the download buffer: [src, src_end) holds them all. */
    uint32_t src = (uint32_t)(uintptr_t)root_part[0].data;
    uint32_t src_end = (uint32_t)(uintptr_t)root_part[root_nparts - 1].data + root_part[root_nparts - 1].size;
    root_dst = (pram - root_size) & ~0xFFFu;
    if (root_size > pram - root_split.hi_base ||
        root_dst < root_split.hi_base + XNU_PAGE + XNU_TABLES_SIZE ||
        (src < pram && root_dst < src_end)) {
        klog(CON_BAD, "root: %uM LZMA does not fit under %08x\n", root_size >> 20, pram);
        root_size = 0;
        return;
    }
    memmap_add_busy(&mm, root_split.lo_base, root_split.lo_end - root_split.lo_base, "xnu-low");
    memmap_add_busy(&mm, root_dst, pram - root_dst, "root-lzma");
    klog(CON_NORMAL, "root: kernel %08x-%08x + %08x-%08x\n", root_split.lo_base, root_split.lo_end,
         root_split.hi_base, root_split.hi_end);
}

/*
 * quiet=1: drawing the log costs seconds (uncached pixels, a redraw per
 * scroll), so the screen has one line, and the log appears only when the
 * loader is going to stay: console_show, from run_loop and on a failure.
 */
static uint32_t quiet_top;      /* where the console would begin; 0: it is there */

static void quiet_screen(void)
{
    fb_fill(&fb, 0, 0, fb.width, fb.height, C_BLACK);
    if (fb_logo(&fb, logo_ent.data, logo_ent.size))
        fb_text(&fb, fb.width / 2 - 12 * 8 * TEXT_SCALE / 2, fb.height / 2, "starting iOS", TEXT_SCALE, C_WHITE,
                C_BLACK);
    display_flush();
}

static void console_show(void)
{
    static char tail[4096];
    if (!have_fb || !quiet_top)
        return;
    fb_draw_calibration(&fb);
    con_init(&con, &fb, 4, quiet_top, fb.width - 8, fb.height - quiet_top - 4, TEXT_SCALE);
    quiet_top = 0;
    con_write(&con, tail, plog_tail(plog.cur, plog.cur_data, tail, sizeof(tail)));
    log_attach_console(&con, display_flush);
    display_flush();
}

static void setup_display(void)
{
    mdp_read_snapshot(&snap);
    klog(CON_NORMAL, "clk %08x %08x %08x\n", snap.cbcr_ahb, snap.cbcr_axi, snap.cbcr_mdp);
    if (!snap.clocks_on) {
        klog(CON_BAD, "MDSS clocks off: no splash\n");
        buzz(3, 400);
        return;
    }
    klog(CON_NORMAL, "MDP %08x lay %x op %x tg %x\n", snap.hw_version, snap.ctl0_layer0,
         snap.ctl0_op, snap.intf1_timing_en);
    for (int i = 0; i < MDP_NPIPES; i++) {
        const struct mdp_pipe_regs *p = &snap.pipe[i];
        klog(CON_DIM, "%s %08x %ux%u s%u f%x\n", mdp_pipe_name(i), p->src0_addr, p->src_size & 0xFFFF,
             p->src_size >> 16, p->stride_a & 0xFFFF, p->src_format);
    }

    int rc = mdp_pick_scanout(&snap, &mm, &scanout);
    if (rc) {
        klog(CON_BAD, "no scanout found (%d)\n", rc);
        buzz(3, 400);
        return;
    }
    rc = fb_setup(&fb, (void *)(uintptr_t)scanout.addr, scanout.width, scanout.height, scanout.stride,
                  scanout.cpp, scanout.unpack);
    if (rc) {
        klog(CON_BAD, "pipe %s format not drawable (%d)\n", mdp_pipe_name(scanout.pipe), rc);
        buzz(3, 400);
        return;
    }
    memmap_add_busy(&mm, scanout.addr, (uint64_t)scanout.stride * scanout.height, "framebuffer");
    have_fb = 1;

    uint32_t y = cfg.quiet ? fb.height / 12 + fb.height / 40 + 4 : fb_draw_calibration(&fb);
    status_y = y;
    uint32_t top = y + 8 * TEXT_SCALE + 6;
    if (cfg.quiet) {
        quiet_top = top;
        quiet_screen();
    } else {
        con_init(&con, &fb, 4, top, fb.width - 8, fb.height - top - 4, TEXT_SCALE);
        log_attach_console(&con, display_flush);
    }

    klog(CON_GOOD, "FB %s @%08x %ux%u\n", mdp_pipe_name(scanout.pipe), scanout.addr, scanout.width,
         scanout.height);
    klog(CON_NORMAL, " stride %u cpp %u unpack %08x\n", scanout.stride, scanout.cpp, scanout.unpack);
    klog(CON_NORMAL, " out %ux%u %s%s%s\n", scanout.out_w, scanout.out_h,
         scanout.cmd_mode ? "cmd-mode" : "video-mode", scanout.timing_engine_on ? " tg-on" : "",
         scanout.staged ? " staged" : " NOT-staged");
    if (scanout.flips)
        klog(CON_WARN, " pipe flips %x: mirrored?\n", scanout.flips);
    /* Read one pixel back: proves the writes reached the buffer LK scans out. */
    uint32_t px = fb_get(&fb, fb.width / 16, 4);
    klog(px == C_WHITE ? CON_GOOD : CON_BAD, " readback %06x want ffffff\n", px);
}

static void show_previous_log(void)
{
    static char tail[4096];
    if (!plog.prev) {
        klog(CON_DIM, "no previous log (cold boot or first run)\n");
        return;
    }
    uint32_t f = plog.prev->flags;
    klog(CON_TITLE, "prev boot #%u %uB end: %s%s%s%s%s%s\n", plog.prev->boot_count, plog.prev->head,
         (f & PLOG_F_FAULT) ? "FAULT " : "", (f & PLOG_F_DEADLINE) ? "deadline " : "",
         (f & PLOG_F_XNU) ? "kernel " : "", (f & PLOG_F_WDT_TEST) ? "wdt-test " : "",
         (f & PLOG_F_REBOOT) ? "reboot" : "",
         f ? "" : "hang/power-cut");
    uint32_t n = plog_tail(plog.prev, plog.prev_data, tail, sizeof(tail));
    uint32_t lines = 0, start = n;
    while (start > 0) {
        if (tail[start - 1] == '\n' && start != n && ++lines >= cfg.prev_log_lines)
            break;
        start--;
    }
    for (uint32_t i = start; i < n;) {
        uint32_t e = i;
        while (e < n && tail[e] != '\n')
            e++;
        char line[96];
        uint32_t len = e - i < sizeof(line) - 1 ? e - i : sizeof(line) - 1;
        k_memcpy(line, tail + i, len);
        line[len] = '\0';
        klog(CON_DIM, "| %s\n", line);
        i = e + 1;
    }
}

/* ---------------- previous-log viewer ---------------- */

static char vbuf[48 * 1024];
static uint32_t vlen;

/* Copies text into vbuf, breaking lines longer than the console is wide. */
static void viewer_load(const char *t, uint32_t n)
{
    uint32_t col = 0, cols = con.cols ? con.cols : 32;
    vlen = 0;
    for (uint32_t i = 0; i < n && vlen + 2 < sizeof(vbuf); i++) {
        char c = t[i] == '\t' ? ' ' : t[i];
        if (c == '\r')
            continue;
        if (c != '\n' && col == cols) {
            vbuf[vlen++] = '\n';
            col = 0;
        }
        vbuf[vlen++] = c;
        col = c == '\n' ? 0 : col + 1;
    }
    if (vlen && vbuf[vlen - 1] != '\n')
        vbuf[vlen++] = '\n';
}

static void viewer_draw(void)
{
    if (!have_fb)
        return;
    uint32_t per_page = con.rows - 1;
    uint32_t total = 0;
    for (uint32_t i = 0; i < vlen; i++)
        if (vbuf[i] == '\n')
            total++;
    uint32_t pages = total / per_page + 1;
    if (viewer_page >= pages)
        viewer_page = pages - 1;

    /* Page 0 is the newest; find the first line of the requested page. */
    uint32_t last = total > viewer_page * per_page ? total - viewer_page * per_page : 0;
    uint32_t first = last > per_page ? last - per_page : 0;
    uint32_t line = 0, i = 0;
    while (i < vlen && line < first)
        if (vbuf[i++] == '\n')
            line++;

    con_clear(&con);
    char title[64];
    /* Numbered from the start of the text, so page 1 is its first page. */
    if (viewer_on == VIEW_PANIC)
        k_snprintf(title, sizeof(title), "PANIC %u/%u V- next V+ back PWR\n", pages - viewer_page, pages);
    else
        k_snprintf(title, sizeof(title), "PREV #%u %u/%u V- next V+ back PWR\n",
                   plog.prev ? plog.prev->boot_count : 0, pages - viewer_page, pages);
    con_set_color(&con, CON_TITLE);
    con_write(&con, title, k_strlen(title));
    con_set_color(&con, CON_NORMAL);
    uint32_t j = i;
    while (j < vlen && line < last)
        if (vbuf[j++] == '\n')
            line++;
    /* Without the page's last newline: a full page plus the title fills the screen
       exactly, and that newline would scroll the title off. */
    uint32_t n = j - i;
    if (n && vbuf[j - 1] == '\n')
        n--;
    con_write(&con, vbuf + i, n);
    display_flush();
}

static void viewer_close(void)
{
    if (!viewer_on)
        return;
    viewer_on = 0;
    log_attach_console(&con, display_flush);   /* replays the live log */
}

/* Tap PWR: kernel panic log (if the post-mortem found one), previous boot's log, back to the console. */
static void viewer_toggle(void)
{
    static char tail[48 * 1024];
    if (!have_fb)
        return;
    uint32_t plen = 0;
    const char *panic = xnu_panic_log(&plen);
    int next = viewer_on == 0 && panic ? VIEW_PANIC : viewer_on != VIEW_PREV && plog.prev ? VIEW_PREV : 0;
    if (!next) {
        if (viewer_on)
            viewer_close();
        else
            klog(CON_WARN, "no log to show\n");
        return;
    }
    if (next == VIEW_PANIC) {
        viewer_load(panic, plen);
        viewer_page = ~0u;                 /* clamped to the first page */
    } else {
        uint32_t n = plog_tail(plog.prev, plog.prev_data, tail, sizeof(tail));
        viewer_load(tail, n);
        viewer_page = 0;                   /* newest */
    }
    if (!viewer_on)
        log_detach_console();
    viewer_on = next;
    viewer_draw();
}

/*
 * LZSS entries (kernel, RAM disk) are expanded into free RAM once the memory
 * map is known, both for the kernel boot and for the post-mortem (which reads
 * the kernel's Mach-O). The space is marked busy, so the kernel's placement
 * keeps clear of it. An entry that does not expand to its recorded size and
 * CRC is dropped, as one with a bad CRC is.
 */
static int expand_entry(struct payload_entry *e)
{
    if (!(e->flags & PAYLOAD_F_LZSS) || !e->data)
        return 0;
    if (e->size < PAYLOAD_LZSS_HDR || k_strncmp((const char *)e->data, PAYLOAD_LZSS_MAGIC, 8)) {
        klog(CON_BAD, " %s: not an LZSS entry\n", e->name);
        return -1;
    }
    uint32_t usize = ld_le32(e->data + 8), ucrc = ld_le32(e->data + 12);
    uint64_t base, size;
    if (!memmap_largest_free(&mm, 0x100000, &base, &size) || size < usize || base + size > 0x100000000ull) {
        klog(CON_BAD, " %s: no room to expand %u bytes\n", e->name, usize);
        return -1;
    }
    uint8_t *dst = (uint8_t *)(uintptr_t)base;
    uint64_t t0 = timer_us();
    uint32_t n = lzss_decode(dst, usize, e->data + PAYLOAD_LZSS_HDR, e->size - PAYLOAD_LZSS_HDR);
    if (n != usize || crc32(0, dst, usize) != ucrc) {
        klog(CON_BAD, " %s: LZSS gave %u of %u bytes, crc %s\n", e->name, n, usize,
             n == usize ? "BAD" : "-");
        return -1;
    }
    memmap_add_busy(&mm, base, (usize + 0xFFFFFu) & ~0xFFFFFu, e->name);
    klog(CON_DIM, " %s: %u -> %u bytes at %08x in %ums\n", e->name, e->size, usize, (uint32_t)base,
         (uint32_t)((timer_us() - t0) / 1000));
    e->data = dst;
    e->size = usize;
    e->crc = ucrc;            /* the uncompressed data's, as logged for uncompressed kernels */
    return 0;
}

static void expand_payload(void)
{
    if (have_kernel && (expand_entry(&kernel_ent) || expand_entry(&devtree_ent)))
        have_kernel = 0;
    if (expand_entry(&ramdisk_ent))
        k_memset(&ramdisk_ent, 0, sizeof(ramdisk_ent));
}

/*
 * Bulk work over hundreds of MiB (decoding the root, the post-mortem's RAM
 * search) runs with a temporary identity map and the D-cache on (mmu.h):
 * the screen and the persistent log stay uncached, carve-outs unmapped.
 */
static uint32_t mmu_l1[4096] __attribute__((aligned(16384)));

static void cached_on(void)
{
    struct mmu_range nc[2] = { { PLOG_BASE, PLOG_SIZE }, { 0, 0 } };
    if (have_fb) {
        nc[1].base = (uint32_t)(uintptr_t)fb.base;
        nc[1].size = fb.stride * fb.height;
    }
    uint32_t wb = mmu_build(mmu_l1, &dt, nc, 2);
    mmu_on(mmu_l1);
    klog(CON_DIM, "mmu on: %uM cached\n", wb);
}

static void cached_off(void)
{
    mmu_off();
    klog(CON_DIM, "mmu off\n");
}

/* ---------------- the crash record, kept for the Mac ---------------- */

/* What the post-mortem found used to be on the screen only, and starting Android to read
 * the kernel's log then overwrote it (2026-12-23). It goes to the end of that log now: the
 * console buffer of Android's ramoops (kext/msmaudio/gpu.c, gpu_ramlog, writes the same). */
#define RL_PHYS 0xaf020000u
#define RL_CAP  (0x40000u - 12u)
static void ramoops_add(const volatile uint8_t *s, uint32_t n)
{
    volatile uint32_t *hdr = (volatile uint32_t *)RL_PHYS;
    volatile uint8_t *d = (volatile uint8_t *)(hdr + 3);
    uint32_t at = hdr[1], size = hdr[2];
    if (hdr[0] != 0x43474244u || at >= RL_CAP || size > RL_CAP) {
        hdr[0] = 0x43474244u;
        at = size = 0;
    }
    while (n--) {
        d[at] = *s++;
        at = at + 1u < RL_CAP ? at + 1u : 0;
        if (size < RL_CAP)
            size++;
    }
    hdr[1] = at;
    hdr[2] = size;
}

static void keep_postmortem(uint32_t head)
{
    static const char a[] = "\n[shim: post-mortem]\n", b[] = "\n[shim: panic log]\n", z[] = "\n[shim: end]\n";
    uint32_t cap = plog.cur->capacity, end = plog.cur->head, n;
    ramoops_add((const volatile uint8_t *)a, sizeof(a) - 1);
    for (; head < end; head += n) {
        uint32_t at = head % cap;
        n = end - head < cap - at ? end - head : cap - at;
        ramoops_add(plog.cur_data + at, n);
    }
    const char *p = xnu_panic_log(&n);
    if (p) {
        ramoops_add((const volatile uint8_t *)b, sizeof(b) - 1);
        ramoops_add((const volatile uint8_t *)p, n);
    }
    ramoops_add((const volatile uint8_t *)z, sizeof(z) - 1);
}

/* Why the PMIC last came on and went off (PM8916 PON): tells a crash from a power cut. */
static void show_pon(void)
{
    uint8_t v[7] = { 0 };
    for (uint32_t i = 0; i < 7; i++)
        spmi_read(0, (uint16_t)(0x808u + i), &v[i]);
    klog(CON_DIM, "pmic: on %02x, warm %02x %02x, off %02x %02x, soft %02x\n", v[0], v[2], v[3], v[4], v[5], v[6]);
}

/* ---------------- milestone 2: the kernel ---------------- */

static void boot_xnu(void)
{
    static struct xnu_stage st;
    if (!have_kernel)
        return;
    viewer_close();
    klog(CON_TITLE, "== loading iOS kernel ==\n");
    /* Which kernel build this is (normal or the uncached debug variant): compare with crc32 on the Mac. */
    klog(CON_DIM, "kernel crc %08x\n", kernel_ent.crc);
    struct xnu_root root = { ramdisk_ent.data, ramdisk_ent.size, 0 };
    const struct xnu_split *split = 0;
    if (root_size) {
        /*
         * Decoding 530 MiB needs the D-cache: identity map with RAM cached,
         * the screen and the persistent log uncached, carve-outs unmapped.
         */
        cached_on();
        uint64_t t0 = timer_us();
        int bad = root_gather();
        klog(CON_DIM, " root LZMA moved to %08x and checked in %ums\n", root_dst,
             (uint32_t)((timer_us() - t0) / 1000));
        if (bad) {
            cached_off();
            buzz(3, 400);
            return;
        }
        root.data = (const uint8_t *)(uintptr_t)root_dst;
        root.size = root_size;
        root.lzma = 1;
        split = &root_split;
    } else {
        cached_on();                       /* clearing 510 MB */
    }
    int rc = xnu_stage(&st, kernel_ent.data, kernel_ent.size, devtree_ent.data, devtree_ent.size,
                       root.size ? &root : 0, split, &mm, cfg.bootargs, cfg.fill);
    /* Core 1 to iOS (smp.h) only if it is parked in the pen now. */
    st.smp_cpu1 = cfg.smp_kernel && smp_cpu1_parked();
    if (cfg.smp_kernel && !st.smp_cpu1)
        klog(CON_WARN, "smp_kernel: core 1 is not parked (cpus=%u): iOS runs on one core\n", cfg.cpus);
    cached_off();
    if (rc) {
        buzz(3, 400);
        return;
    }
    st.dtp.unique_id = xnu_unique_id(dt.serialno);
    if (st.dtp.unique_id)
        klog(CON_DIM, "unique-chip-id %08x%08x (from the serial)\n", (uint32_t)(st.dtp.unique_id >> 32),
             (uint32_t)st.dtp.unique_id);
    else
        klog(CON_WARN, "no androidboot.serialno: unique-chip-id stays 0\n");
    if (have_fb) {
        if (xnu_setup_video(&st, &dt, &scanout, &fb) == 0) {
            st.video.display = cfg.video_display;
            /* fb now points at the XRGB8888 buffer: repaint it. */
            if (quiet_top) {
                quiet_screen();
            } else {
                fb_draw_calibration(&fb);
                con_redraw(&con);
            }
            klog(CON_GOOD, "fb XRGB8888 @%08x display %u\n", st.video.base, st.video.display);
        } else {
            klog(CON_WARN, "no room for a 32bpp fb: kernel gets no screen\n");
        }
    }
    if (xnu_finish(&st) < 0) {
        klog(CON_BAD, "device tree lost: not jumping\n");
        buzz(3, 400);
        return;
    }
    if (st.smp_cpu1 && smp_handoff_prepare(st.p.phys_base))
        klog(CON_BAD, "smp: core 1 left the pen: iOS would wait for it\n");
    uint32_t wdt = cfg.watchdog_s > APSS_WDT_MAX_S ? APSS_WDT_MAX_S : cfg.watchdog_s;
    xnu_record_write(XREC, &st, plog.cur->boot_count, wdt);
    if (wdt)
        klog(CON_WARN, "watchdog resets in %us\n", wdt);
    else
        klog(CON_DIM, "watchdog off\n");
    klog(CON_WARN, "if stuck: hold PWR ~9s (warm reset)\n");
    klog(CON_TITLE, "jumping to %08x\n", st.p.entry_phys);
    if (!cfg.quiet)
        buzz(2, 80);
    stamp();                               /* 7: kernel in place */
    klog(CON_DIM, "smp times ms: %u %u %u %u %u %u %u %u\n", stamps[0], stamps[1], stamps[2], stamps[3], stamps[4],
         stamps[5], stamps[6], stamps[7]);
    plog_set_flags(&plog, PLOG_F_XNU, 0);
    xnu_handoff(&st, wdt, XREC);
}

/*
 * Watchdog self-test (config wdt_test=N): arm it and spin, exactly as the
 * kernel would. A working watchdog resets the phone warm after N s; the
 * next boot reports it from the persistent log's flags.
 */
/* Returns 1 if the previous boot's watchdog test ended in a reset. */
static int watchdog_verdict(void)
{
    if (!plog.prev || !(plog.prev->flags & PLOG_F_WDT_TEST))
        return 0;
    if (plog.prev->flags & PLOG_F_REBOOT) {
        klog(CON_WARN, "wdt test: prev boot gave up and rebooted\n");
        return 0;
    }
    klog(CON_GOOD, "wdt test: the watchdog reset the phone, RAM kept\n");
    return 1;
}

static void watchdog_test(int just_passed)
{
    if (!cfg.wdt_test_s)
        return;
    if (just_passed) {
        klog(CON_DIM, "wdt test not repeated (boot again to rerun)\n");
        return;
    }
    uint32_t n = cfg.wdt_test_s > APSS_WDT_MAX_S ? APSS_WDT_MAX_S : cfg.wdt_test_s;
    klog(CON_TITLE, "== watchdog test: bite in %us ==\n", n);
    pmic_set_ps_hold_type(PON_PS_HOLD_WARM_RESET);
    plog_set_flags(&plog, PLOG_F_WDT_TEST, 0);
    wdt_arm(n);
    uint64_t start = timer_us();
    uint32_t shown = ~0u;
    for (;;) {
        uint32_t el = (uint32_t)((timer_us() - start) / 1000000u);
        if (el != shown) {
            shown = el;
            char s[48];
            k_snprintf(s, sizeof(s), " wdt test: %us of %us         ", el, n);
            if (have_fb) {
                fb_text(&fb, 4, status_y, s, TEXT_SCALE, C_BLACK, C_ORANGE);
                display_flush();
            }
        }
        if (el >= n + 15) {
            klog(CON_BAD, "watchdog did NOT bite after %us\n", el);
            buzz(3, 400);
            wdt_disable();
            return;
        }
        mdelay(50);
    }
}

/* Returns 1 to boot now, 0 if a key cancelled. */
static int xnu_countdown(void)
{
    uint64_t start = timer_us(), last = 0;
    uint64_t total = (uint64_t)cfg.xnu_wait_s * 1000000u;
    for (;;) {
        uint64_t now = timer_us();
        if (keys_read(NULL)) {             /* first: xnu_wait=0 still looks once */
            klog(CON_WARN, "cancelled: hold PWR to boot the kernel\n");
            return 0;
        }
        if (now - start >= total)
            return 1;
        if (have_fb && now - last >= 250000u) {
            last = now;
            char s[48];
            k_snprintf(s, sizeof(s), " kernel in %us - any key stays ", (uint32_t)((total - (now - start)) / 1000000u) + 1);
            fb_text(&fb, 4, status_y, s, TEXT_SCALE, C_BLACK, C_YELLOW);
            display_flush();
        }
        mdelay(20);
    }
}

static void xnu_decide(int postmortem_shown)
{
    if (!have_kernel) {
        klog(CON_DIM, "no kernel in payload (M1 mode)\n");
        return;
    }
    if (!cfg.xnu) {
        klog(CON_DIM, "xnu=0: hold PWR to boot kernel\n");
        return;
    }
    if (postmortem_shown) {
        klog(CON_TITLE, "hold PWR: boot the kernel again\n");
        return;
    }
    if (xnu_countdown()) {
        stamp();                           /* 6: countdown */
        boot_xnu();
    }
}

/* ---------------- main loop ---------------- */

static void draw_status(uint64_t now, uint32_t keys, int pmic_ok)
{
    if (!have_fb)
        return;
    char s[48];
    uint32_t up = (uint32_t)((now - t_boot) / 1000000u);
    uint32_t left = cfg.deadline_s > up ? cfg.deadline_s - up : 0;
    if (cfg.deadline_s)
        k_snprintf(s, sizeof(s), "#%u up %4us reboot in %4us ", plog.cur->boot_count, up, left);
    else
        k_snprintf(s, sizeof(s), "#%u up %4us no deadline     ", plog.cur->boot_count, up);
    fb_text(&fb, 4, status_y, s, TEXT_SCALE, C_WHITE, RGB(0, 0, 90));
    uint32_t x = 4 + (uint32_t)k_strlen(s) * 8 * TEXT_SCALE;
    fb_text(&fb, x, status_y, "+", TEXT_SCALE, (keys & KEY_VOL_UP) ? C_BLACK : C_GREY,
            (keys & KEY_VOL_UP) ? C_GREEN : RGB(0, 0, 90));
    fb_text(&fb, x + 16, status_y, "-", TEXT_SCALE, (keys & KEY_VOL_DOWN) ? C_BLACK : C_GREY,
            (keys & KEY_VOL_DOWN) ? C_GREEN : RGB(0, 0, 90));
    fb_text(&fb, x + 32, status_y, pmic_ok ? "P" : "!", TEXT_SCALE, (keys & KEY_POWER) ? C_BLACK : C_GREY,
            (keys & KEY_POWER) ? C_GREEN : RGB(0, 0, 90));
    display_flush();
}

static void short_press(uint32_t key)
{
    if (key == KEY_POWER) {
        viewer_toggle();
    } else if (viewer_on && key == KEY_VOL_UP) {      /* back: towards the start */
        viewer_page++;
        viewer_draw();
    } else if (viewer_on && key == KEY_VOL_DOWN) {    /* next: towards the end */
        if (viewer_page)
            viewer_page--;
        viewer_draw();
    }
}

__attribute__((noreturn)) static void run_loop(void)
{
    static const uint32_t key_bits[3] = { KEY_VOL_UP, KEY_VOL_DOWN, KEY_POWER };
    uint64_t pressed_at[3] = { 0, 0, 0 };
    int armed[3] = { 0, 0, 0 };
    uint64_t last_status = 0;

    console_show();

    for (;;) {
        int pmic_ok = 0;
        uint32_t keys = keys_read(&pmic_ok);
        uint64_t now = timer_us();

        for (int k = 0; k < 3; k++) {
            int down = (keys & key_bits[k]) != 0;
            if (!down) {
                if (armed[k] && pressed_at[k] && now - pressed_at[k] < SHORT_PRESS_US)
                    short_press(key_bits[k]);
                pressed_at[k] = 0;
                armed[k] = 1; /* a key held since LK must be released once first */
                continue;
            }
            if (!armed[k])
                continue;
            if (!pressed_at[k])
                pressed_at[k] = now;
            if (now - pressed_at[k] >= HOLD_REBOOT_US) {
                if (key_bits[k] == KEY_VOL_UP)
                    reboot_to(RESTART_REASON_BOOTLOADER, 0);
                if (key_bits[k] == KEY_VOL_DOWN)
                    reboot_to(RESTART_REASON_RECOVERY, 0);
                if (key_bits[k] == KEY_POWER && have_kernel) {
                    armed[k] = 0; /* if loading fails, wait for a release */
                    pressed_at[k] = 0;
                    boot_xnu();
                }
            }
        }

        if (now - last_status >= 250000u) {
            last_status = now;
            draw_status(now, keys, pmic_ok);
        }
        if (cfg.deadline_s && now - t_boot >= (uint64_t)cfg.deadline_s * 1000000u) {
            klog(CON_WARN, "deadline of %us reached\n", cfg.deadline_s);
            reboot_to(RESTART_REASON_BOOTLOADER, PLOG_F_DEADLINE);
        }
        mdelay(20);
    }
}

/* ---------------- faults ---------------- */

static const char *const fault_names[8] = {
    "reset", "undefined instruction", "svc", "prefetch abort",
    "data abort", "hyp trap", "irq", "fiq",
};

void fault_entry(uint32_t kind, const struct fault_frame *f)
{
    static volatile int in_fault;
    if (in_fault++)
        for (;;)
            __asm__ volatile("wfi");

    /* A fault while drawing means the framebuffer itself is the problem. */
    if (log_in_console()) {
        log_detach_console();
        have_fb = 0;
    }
    plog_set_flags(&plog, PLOG_F_FAULT, 0);
    klog(CON_BAD, "*** %s at pc %08x\n", fault_names[kind & 7], f->pc);
    klog(CON_BAD, "spsr %08x pc %08x\n", f->spsr, f->pc);
    klog(CON_BAD, "sp %08x lr %08x\n", f->sp_svc, f->lr_svc);
    klog(CON_BAD, "DFSR %08x DFAR %08x\n", read_dfsr(), read_dfar());
    klog(CON_BAD, "IFSR %08x IFAR %08x\n", read_ifsr(), read_ifar());
    for (int i = 0; i < 13; i += 3)
        klog(CON_BAD, "r%-2d %08x %08x %08x\n", i, f->r[i], i + 1 < 13 ? f->r[i + 1] : 0,
             i + 2 < 13 ? f->r[i + 2] : 0);
    buzz(5, 100);
    run_loop();
}

/* ---------------- entry ---------------- */

int wcnss_stage(uint32_t payload_base, uint32_t payload_size);   /* wcnss.c */
#include "modem.h"

void shim_main(const struct boot_entry *be)
{
    timer_init();
    t_boot = timer_us();
    stamp();                               /* 0: started */
    config_defaults(&cfg);

    /* From here on, any reset that keeps IMEM lands in fastboot, not Android. */
    soc_arm_restart_reason(RESTART_REASON_BOOTLOADER);
    uint32_t wdt_en = wdt_disable();
    pmic_update(PM8916_SID_0, PON_WD_S2_CNTL2, PON_S2_ENABLE, 0);    /* a stress test's (gpustress.c) */

    plog_init(&plog, (void *)(uintptr_t)PLOG_BASE, PLOG_LOG_SIZE);
    log_init(&plog);
    klog(CON_TITLE, "surnia shim %s  boot #%u\n", SHIM_VERSION, plog.cur->boot_count);
    report_cpu(be, wdt_en);
    report_dt(be);
    cached_on();                           /* 12 MB to hash and expand: seconds without it */
    load_payload(be);
    stamp();                               /* 1: payload checked */
    build_memmap(be);
    plan_root();
    expand_payload();
    cached_off();
    stamp();                               /* 2: kernel expanded */

    /*
     * Holding Power must reset the phone *warm* (DRAM kept, so the next boot
     * can read what the kernel left) even if the CPU or the bus is hung. The
     * PMIC does this on its own once configured.
     */
    struct pon_s2 pk;
    if (!pmic_kpdpwr_reset_read(&pk))
        klog(CON_DIM, "pwr reset was s1 %u s2 %u type %u en %x\n", pk.s1 & 15u, pk.s2 & 7u, pk.type & 15u,
             pk.en & PON_S2_ENABLE);
    int prc = pmic_kpdpwr_reset_config(PON_S1_6720MS, PON_S2_2000MS, PON_RESET_WARM);
    klog(prc ? CON_BAD : CON_NORMAL, "pwr hold 8.7s = warm reset: %s\n", spmi_strerror(prc));

    /* First sign of life that needs no display: one short buzz. */
    if (cfg.vibrate) {
        int rc = pmic_vibrate(150);
        klog(rc ? CON_BAD : CON_NORMAL, "vibrator: %s\n", spmi_strerror(rc));
    }

    setup_display();
    show_previous_log();
    stamp();                               /* 3: screen */
    /* Before anything is loaded over the last kernel's memory. */
    uint32_t pm_head = plog.cur->head;
    show_pon();
    cached_on();
    int pm = xnu_postmortem(XREC, have_kernel ? kernel_ent.data : 0, have_kernel ? kernel_ent.size : 0, cfg.peek);
    cached_off();
    if (pm)
        keep_postmortem(pm_head);
    stamp();                               /* 4: last kernel's traces */
    int wdt_ok = watchdog_verdict();
    int parked = smp_probe(cfg.cpus);
    if (cfg.cpus > 1)
        klog(CON_NORMAL, "smp: %d of %u other cores parked\n", parked, cfg.cpus - 1u);

    wcnss_stage(payload_base, wcnss_bad ? 0 : payload_size);    /* uncached: its memory is not in the map */
    int modem_ok = 0;
    if (appended_modem) {
        cached_on();
        modem_ok = !modem_check(&appended);
        cached_off();
    }
    modem_start(modem_ok ? &appended : 0);
    stamp();                               /* 5: cores, radio images */

    uint64_t xb, xs;
    if (memmap_largest_free(&mm, 0x100000, &xb, &xs))
        klog(CON_GOOD, "free %08llx+%08llx %lluM\n", (unsigned long long)xb,
             (unsigned long long)xs, (unsigned long long)(xs >> 20));
    else
        klog(CON_BAD, "no free RAM range found\n");

    klog(CON_TITLE, "hold V+: fastboot V-: recovery\n");
    klog(CON_TITLE, "tap PWR: previous boot log\n");
    watchdog_test(wdt_ok);
    xnu_decide(pm);
    run_loop();
}
