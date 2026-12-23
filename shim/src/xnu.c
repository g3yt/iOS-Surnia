/*
 * Milestone 2: load the iOS 6 kernelcache from the payload and hand over
 * (device only; the planning and device tree work is in xnu_prep.c).
 *
 * Nothing here can see the kernel run: the screen (XNU video console,
 * "-v") and the post-mortem on the next boot (msgbuf, L1 table at top)
 * are the only windows. See docs/MILESTONE-2.md.
 */
#include "arch.h"
#include "console.h"
#include "fb.h"
#include "hw.h"
#include "lib.h"
#include "log.h"
#include "fbmem.h"
#include "mdp.h"
#include "soc.h"
#include "xnu.h"
#include "xnu_dev.h"
#include "macho.h"
#include "lzma.h"
#include "payload.h"

/* Stores XSTEP_CACHES to *step after the cache clean, right before the branch. */
extern void xnu_jump(uint32_t entry_phys, uint32_t boot_args_phys, volatile uint32_t *step)
    __attribute__((noreturn));

/* Physical addresses are used directly: the MMU is off. */
static void copy_to_phys(uint32_t dst, const uint8_t *src, uint32_t n)
{
    k_copy32((void *)(uintptr_t)dst, src, n);
}

/*
 * Segment tails start wherever the file data ends: __PRELINK_INFO's
 * filesize is 0x83d8d, so its zero fill starts at an odd address. A word
 * store there was an alignment fault on the phone (DFSR 0x801).
 */
static void fill_phys(uint32_t dst, uint32_t word, uint32_t n)
{
    k_fill32((void *)(uintptr_t)dst, word, n);
}

static void dt_note(const char *what, int rc)
{
    klog(CON_BAD, " dt: %s failed (%d)\n", what, rc);
}

static void lzma_tick(uint32_t done)
{
    static char t[24];
    k_snprintf(t, sizeof(t), "root %uM", done >> 20);
    shim_status(t);
}

/* Decode the LZMA root entry into [p->rd_phys, +p->rd_size) and check its CRC. */
static int decode_root(const struct xnu_plan *p, const struct xnu_root *root, uint32_t ucrc)
{
    uint8_t *dst = (uint8_t *)(uintptr_t)p->rd_phys;
    uint32_t got = 0;
    uint64_t t0 = timer_us();
    klog(CON_NORMAL, " root: %uM LZMA -> %08x+%uM\n", root->size >> 20, p->rd_phys, p->rd_size >> 20);
    lzma_progress = lzma_tick;
    int rc = lzma_decode(dst, p->rd_size, root->data + PAYLOAD_LZMA_HDR, root->size - PAYLOAD_LZMA_HDR, &got);
    lzma_progress = 0;
    uint32_t ms = (uint32_t)((timer_us() - t0) / 1000);
    if (rc || got != p->rd_size) {
        klog(CON_BAD, " root: %s at %u of %u bytes (%ums)\n", lzma_strerror(rc), got, p->rd_size, ms);
        return -1;
    }
    uint32_t crc = crc32(0, dst, p->rd_size);
    if (crc != ucrc) {
        klog(CON_BAD, " root: crc %08x, want %08x\n", crc, ucrc);
        return -1;
    }
    klog(CON_GOOD, " root decoded in %ums, crc ok\n", ms);
    return 0;
}

int xnu_stage(struct xnu_stage *st, const uint8_t *kernel, uint32_t ksize, const uint8_t *dtree,
              uint32_t dsize, const struct xnu_root *root, const struct xnu_split *split,
              const struct memmap *m, const char *bootargs, uint32_t fill)
{
    k_memset(st, 0, sizeof(*st));
    int rc = macho_parse(kernel, ksize, &st->k);
    if (rc) {
        klog(CON_BAD, "kernel: %s\n", macho_strerror(rc));
        return rc;
    }
    klog(CON_NORMAL, "kernel: entry %08x vm %08x-%08x\n", st->k.entry, st->k.vm_lo, st->k.vm_hi);
    uint32_t rsize = 0, ucrc = 0;
    if (root && root->lzma) {
        if (root->size < PAYLOAD_LZMA_HDR || k_strncmp((const char *)root->data, PAYLOAD_LZMA_MAGIC, 8)) {
            klog(CON_BAD, "root: not an LZMA entry\n");
            return XNU_EIMAGE;
        }
        rsize = ld_le32(root->data + 8);
        ucrc = ld_le32(root->data + 12);
        if (!split) {
            klog(CON_BAD, "root: LZMA needs a split layout\n");
            return XNU_ENOROOM;
        }
        if (!xnu_identity_late(kernel, ksize, &st->k)) {
            klog(CON_BAD, "kernel: no identlate patch, cannot span %08x-%08x\n", split->lo_base, split->hi_end);
            return XNU_EIDENT;
        }
        rc = xnu_plan_split(&st->k, split, dsize, rsize, &st->p);
    } else {
        rsize = root ? root->size : 0;
        rc = rsize || !xnu_has_holeskip(kernel, ksize, &st->k) ? XNU_ENOROOM : xnu_plan_hole(&st->k, m, dsize, &st->p);
        if (rc)
            rc = xnu_plan(&st->k, m, dsize, rsize, &st->p);
    }
    if (rc) {
        klog(CON_BAD, "kernel: no room (%d)\n", rc);
        return rc;
    }
    const struct xnu_plan *p = &st->p;
    klog(CON_GOOD, "phys %08x mem %uM\n", p->phys_base, p->mem_size >> 20);
    klog(CON_DIM, " entry %08x top %08x\n", p->entry_phys, p->top);

    uint64_t tz = timer_us();
    if (root && root->lzma) {
        /*
         * Split: the LZMA stream sits in the high range and the expanded
         * kernel somewhere outside the low one, so decode first, then the
         * kernel, then clear everything else the kernel owns. The carve-outs
         * between the ranges are never written.
         */
        if (decode_root(p, root, ucrc))
            return XNU_EIMAGE;
        tz = timer_us();
        fill_phys(p->phys_base, fill, p->rd_phys - p->phys_base);
    } else {
        /*
         * Zero all of the kernel's memory first: RAM survives the warm reset that
         * ends a hang, so the post-mortem's whole-RAM search must only find what
         * this run wrote.
         */
        uint32_t end = p->phys_base + p->mem_size, low = p->hole_size ? p->hole_phys : end;
        fill_phys(p->phys_base, fill, low - p->phys_base);
        if (p->hole_size)               /* tzlog, wdog_cpuctx, ramoops: not ours to clear */
            fill_phys(low + p->hole_size, fill, end - low - p->hole_size);
    }
    if (fill)
        klog(CON_WARN, " filled with %08x in %ums\n", fill, (uint32_t)((timer_us() - tz) / 1000));
    uint64_t t0 = timer_us();
    for (uint32_t i = 0; i < st->k.nseg; i++) {
        const struct macho_seg *s = &st->k.seg[i];
        uint32_t dst = xnu_phys(p, s->vmaddr);
        copy_to_phys(dst, kernel + s->fileoff, s->filesize);
        if (s->vmsize > s->filesize)
            fill_phys(dst + s->filesize, 0, s->vmsize - s->filesize);
    }
    klog(CON_DIM, " %u segments copied in %ums\n", st->k.nseg, (uint32_t)((timer_us() - t0) / 1000));

    if (!(root && root->lzma) && p->rd_size) {
        uint64_t tr = timer_us();
        copy_to_phys(p->rd_phys, root->data, p->rd_size);
        klog(CON_DIM, " ramdisk %08x+%x in %ums\n", p->rd_phys, p->rd_size,
             (uint32_t)((timer_us() - tr) / 1000));
    }

    /* /pram starts empty: whatever is in it after a run came from this kernel. */
    fill_phys(p->pram_phys, 0, p->pram_size);
    klog(CON_DIM, " pram %08x+%x\n", p->pram_phys, p->pram_size);

    /* The device tree is edited in place at its final address. */
    copy_to_phys(p->dt_phys, dtree, dsize);
    if (root && root->lzma) {
        /* Last: the expanded kernel and the device tree may have come from the high range. */
        uint32_t rd_end = p->rd_phys + ((p->rd_size + XNU_PAGE - 1) & ~(XNU_PAGE - 1));
        tz = timer_us();
        fill_phys(rd_end, fill, split->lo_end - rd_end);
        fill_phys(p->args_phys, fill, p->phys_base + p->mem_size - p->args_phys);
        klog(CON_DIM, " %08x-%08x, %08x-%08x cleared in %ums\n", rd_end, split->lo_end, p->args_phys,
             p->phys_base + p->mem_size, (uint32_t)((timer_us() - tz) / 1000));
    }
    struct adt a;
    rc = adt_open(&a, (void *)(uintptr_t)p->dt_phys, dsize);
    if (rc) {
        klog(CON_BAD, "devicetree unreadable (%d)\n", rc);
        return rc;
    }
    st->dtp.timebase_hz = timer_freq();
    st->dtp.cpu_hz = 1209600000u;
    st->dtp.seed = (uint32_t)read_cntvct() * 2654435761u ^ (uint32_t)(read_cntvct() >> 7);
    st->bootargs = bootargs;
    return 0;
}

/*
 * The XRGB8888 buffer the kernel's video console draws into: inside the
 * cont_splash carve-out (reserved for the display, outside the kernel's
 * RAM), after LK's own splash buffer.
 */
int xnu_setup_video(struct xnu_stage *st, const struct dt_info *dt, struct mdp_scanout *so,
                    struct fb *fb)
{
    uint32_t size = so->width * 4u * so->height;
    for (int i = 0; i < dt->nrsv; i++) {
        uint64_t rb = dt->rsv[i].base, re = rb + dt->rsv[i].size;
        if (so->addr < rb || so->addr >= re)
            continue;
        uint32_t base = (so->addr + so->stride * so->height + 0xFFFFFu) & ~0xFFFFFu;
        if (base + (uint64_t)size > re)
            break;
        fill_phys(base, 0, size);
        if (fb_setup(fb, (void *)(uintptr_t)base, so->width, so->height, so->width * 4u, 4,
                     MDP_UNPACK_XRGB8888))
            break;
        mdp_retarget_xrgb8888(so, base, so->width * 4u);
        /*
         * /vram (IOSurface's "PurpleGfxMem") starts after the display
         * driver's two flip buffers (fbmem.h) and runs to the end of the
         * carve-out. Without room for them it covers the console buffer, as
         * before the driver existed: the driver then refuses to start and
         * the console stays on screen.
         */
        uint32_t vram = fbmem_vram_base(base, size);
        if ((uint64_t)vram + FB_ALIGN <= re) {
            st->dtp.fb_phys = vram;
            st->dtp.fb_size = (uint32_t)(re - vram);
        } else {
            st->dtp.fb_phys = base;
            st->dtp.fb_size = size;
        }
        st->video.base = base;
        st->video.display = 1;
        st->video.stride = so->width * 4u;
        st->video.width = so->width;
        st->video.height = so->height;
        st->video.depth = 32;
        return 0;
    }
    k_memset(&st->video, 0, sizeof(st->video));
    st->dtp.fb_phys = st->dtp.fb_size = 0;
    return -1;
}

int xnu_finish(struct xnu_stage *st)
{
    const struct xnu_plan *p = &st->p;
    struct adt a;
    if (adt_open(&a, (void *)(uintptr_t)p->dt_phys, p->dt_size))
        return -1;
    int bad = xnu_fix_dt(&a, p, &st->k, &st->dtp, dt_note);
    klog(bad ? CON_WARN : CON_DIM, " devicetree: %d edits failed\n", bad);
    int ne = xnu_no_effaceable_storage(&a);
    if (ne)
        klog(CON_WARN, " /defaults no-effaceable-storage not set (%d): AppleKeyStore will wait\n", ne);
    uint32_t off = 0;
    int miss = xnu_disable_iphone_devices(&a, &off);
    klog(miss ? CON_WARN : CON_DIM, " iPhone devices disabled: %u (%d not found)\n", off, miss);
    if (st->smp_cpu1) {
        int sb = xnu_smp_dt(&a);
        klog(sb ? CON_BAD : CON_DIM, " cpu1 enabled for iOS: %d edits failed\n", sb);
        if (sb)
            st->smp_cpu1 = 0;   /* main.c then leaves the mailbox without a hand-off */
    }
    xnu_bootargs((uint8_t *)(uintptr_t)p->args_phys, p, &st->video, st->bootargs);
    klog(CON_DIM, " bootargs \"%s\" fb %08x vram %08x+%x\n", st->bootargs, st->video.base,
         st->dtp.fb_phys, st->dtp.fb_size);
    /* Overwritten by the kernel's first steps: proof it ran (post-mortem). */
    fill_phys(p->top, XNU_MARKER, 0x4000);
    return bad;
}

void xnu_record_write(volatile struct xnu_record *r, const struct xnu_stage *st, uint32_t boot_count,
                      uint32_t watchdog_s)
{
    const struct xnu_plan *p = &st->p;
    r->magic = 0;
    r->version = XREC_VERSION;
    r->boot_count = boot_count;
    r->state = XREC_JUMPED;
    r->virt_base = p->virt_base;
    r->phys_base = p->phys_base;
    r->mem_size = p->mem_size;
    r->top = p->top;
    r->entry_phys = p->entry_phys;
    r->dt_phys = p->dt_phys;
    r->args_phys = p->args_phys;
    r->kernel_end = p->kernel_end;
    r->watchdog_s = watchdog_s;
    r->pram_phys = p->pram_phys;
    r->pram_size = p->pram_size;
    r->step = XSTEP_RECORD;
    r->magic_inv = ~XREC_MAGIC;
    __asm__ volatile("dsb sy" ::: "memory");
    r->magic = XREC_MAGIC;
    __asm__ volatile("dsb sy" ::: "memory");
}

void xnu_handoff(const struct xnu_stage *st, uint32_t watchdog_s, volatile struct xnu_record *r)
{
    pmic_set_ps_hold_type(PON_PS_HOLD_WARM_RESET); /* warm reset: DRAM (and this post-mortem) survives */
    r->step = XSTEP_PSHOLD;
    if (watchdog_s)
        wdt_arm(watchdog_s);
    r->step = XSTEP_WDT;
    gic_quiesce();
    r->step = XSTEP_GIC;
    arch_timers_off();
    r->step = XSTEP_TIMERS;
    xnu_jump(st->p.entry_phys, st->p.args_phys, &r->step);
}

/* One klog line per piece: printable text, newlines shown as '|'. */
static void show_text(const uint8_t *p, uint32_t n)
{
    char line[100];
    while (n) {
        uint32_t k = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
        for (uint32_t i = 0; i < k; i++)
            line[i] = (p[i] == '\n' || p[i] == '\t') ? '|' : (char)p[i];
        line[k] = 0;
        klog(CON_NORMAL, " %s\n", line);
        p += k;
        n -= k;
    }
}

static void show_data_diff(const struct xnu_record *rec, const uint8_t *mem, const struct xnu_pm_diff *d)
{
    klog(d->changed ? CON_GOOD : CON_WARN, " __DATA: %u words changed, %u pages\n", d->changed, d->pages);
    if (d->stack_hi)
        klog(CON_DIM, " stacks %08x-%08x\n", d->stack_lo, d->stack_hi);
    if (d->stack_low)
        klog(CON_NORMAL, " deepest stack write %08x\n", d->stack_low);
    klog(CON_NORMAL, " code ptrs: %u, %u on stacks\n", d->text_ptrs, d->stack_ptrs);
    /* Two per line, slot as 6 hex digits (all of __DATA is 0x80xxxxxx). */
    for (uint32_t i = 0; i < d->nptr; i += 2) {
        if (i + 1 < d->nptr)
            klog(CON_NORMAL, " %06x %08x %06x %08x\n", d->ptr[i].va & 0xFFFFFFu, d->ptr[i].val,
                 d->ptr[i + 1].va & 0xFFFFFFu, d->ptr[i + 1].val);
        else
            klog(CON_NORMAL, " %06x %08x\n", d->ptr[i].va & 0xFFFFFFu, d->ptr[i].val);
    }
    for (uint32_t i = 0; i < d->nstr; i++) {
        klog(CON_TITLE, "-- text at %08x (%u) --\n", d->str[i].va, d->str[i].len);
        uint32_t n = d->str[i].len > 297 ? 297 : d->str[i].len;
        show_text(mem + (d->str[i].va - rec->virt_base), n);
    }
}

/* The kernel's own panic log, if it wrote one to /pram (mapped uncached by the kernel). */
static char panic_log[16 * 1024];
static uint32_t panic_len;

const char *xnu_panic_log(uint32_t *len)
{
    *len = panic_len;
    return panic_len ? panic_log : 0;
}

/* Lines of the decoded log worth having on the post-mortem screen itself. */
static int panic_key_line(const char *l, uint32_t n)
{
    static const char *const keys[] = { "panic(", "Backtrace", "Panicked task", "Panicked thread", "lr:", "pc:" };
    for (uint32_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        uint32_t m = (uint32_t)k_strlen(keys[i]);
        for (uint32_t j = 0; j + m <= n; j++)
            if (!k_strncmp(l + j, keys[i], m))
                return 1;
    }
    return 0;
}

static void show_pram(const struct xnu_record *rec)
{
    static struct xnu_text_run runs[8];
    panic_len = 0;
    if (!rec->pram_phys || !rec->pram_size)
        return;
    const uint8_t *pr = (const uint8_t *)(uintptr_t)rec->pram_phys;
    if (ld_le32(pr) == XNU_PANIC_MAGIC) {
        /* Decode up to the last nonzero byte: the log can hold NULs between pieces. */
        uint32_t end = rec->pram_size;
        while (end > XNU_PANIC_HDR && !pr[end - 1])
            end--;
        uint32_t body = end - XNU_PANIC_HDR, first_nul = 0;
        body = (body + 6) / 7 * 7;
        if (XNU_PANIC_HDR + body > rec->pram_size)
            body -= 7;
        panic_len = xnu_unpack7_all(pr + XNU_PANIC_HDR, body, panic_log, sizeof(panic_log) - 1024, &first_nul);
        uint32_t lines = 0;
        for (uint32_t i = 0; i < panic_len; i++)
            lines += panic_log[i] == '\n';
        klog(CON_GOOD, " pram: panic log %uB packed, %u chars %u lines\n", body, panic_len, lines);
        if (first_nul < body)
            klog(CON_WARN, " first NUL in group at +%x\n", XNU_PANIC_HDR + first_nul);
        for (uint32_t i = 0, shown = 0; i < panic_len && shown < 12;) {
            uint32_t e = i;
            while (e < panic_len && panic_log[e] != '\n')
                e++;
            if (panic_key_line(panic_log + i, e - i)) {
                klog(CON_NORMAL, "%.*s\n", (int)(e - i), panic_log + i);
                shown++;
            }
            i = e + 1;
        }
        /* Append the raw bytes around the first NUL, in case what follows is not packed text. */
        if (first_nul < body) {
            uint32_t at = XNU_PANIC_HDR + first_nul;
            panic_len += k_snprintf(panic_log + panic_len, sizeof(panic_log) - panic_len,
                                    "\n-- raw pram +%x --\n", at);
            for (uint32_t r = 0; r < 16 && at + 8 * r + 8 <= end + 8 && at + 8 * r + 8 <= rec->pram_size; r++) {
                const uint8_t *b = pr + at + 8 * r;
                panic_len += k_snprintf(panic_log + panic_len, sizeof(panic_log) - panic_len,
                                        "%03x %02x%02x%02x%02x %02x%02x%02x%02x\n", at + 8 * r - XNU_PANIC_HDR, b[0],
                                        b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
            }
        }
        klog(CON_TITLE, "tap PWR: read the whole panic log\n");
        return;
    }
    uint32_t n = xnu_text_runs(pr, rec->pram_size, 16, runs, 8), shown = 0;
    klog(n ? CON_GOOD : CON_DIM, " pram %08x: %u text runs\n", rec->pram_phys, n);
    for (uint32_t i = 0; i < n && shown < 600; i++) {
        uint32_t len = runs[i].len > 600 - shown ? 600 - shown : runs[i].len;
        klog(CON_TITLE, "-- pram +%x (%u) --\n", runs[i].off, runs[i].len);
        show_text(pr + runs[i].off, len);
        shown += len;
    }
}

static void scan_progress(uint32_t done, uint32_t total)
{
    char t[32];
    k_snprintf(t, sizeof(t), "searching RAM %u%%", (uint32_t)((uint64_t)done * 100u / total));
    shim_status(t);
}

/* Whole-RAM search: panic text and pram state. Returns the scan for the frames. */
static const struct xnu_pm_scan *scan_ram(const struct xnu_record *rec, const uint8_t *mem, const uint8_t *kernel,
                                          uint32_t ksize)
{
    static struct xnu_pm_scan sc;
    const uint8_t *pram = rec->pram_size ? (const uint8_t *)(uintptr_t)rec->pram_phys : 0;
    uint64_t t0 = timer_us();
    xnu_pm_scan(rec, mem, pram, kernel, ksize, &sc, scan_progress);
    klog(CON_DIM, " searched %uM in %ums: %u frames, %u panic texts\n", rec->mem_size >> 20,
         (uint32_t)((timer_us() - t0) / 1000), sc.nframe, sc.npanic);
    if (pram) {
        klog(sc.pram_nonzero ? CON_GOOD : CON_DIM, " pram %08x: %u bytes set, first +%x\n", rec->pram_phys,
             sc.pram_nonzero, sc.pram_first);
        if (sc.pram_nonzero)
            klog(CON_NORMAL, " pram hdr %08x %08x %08x %08x\n", ld_le32(pram), ld_le32(pram + 4), ld_le32(pram + 8),
                 ld_le32(pram + 12));
    }
    for (uint32_t i = 0; i < sc.npanic; i++) {
        klog(CON_TITLE, "-- panic text at %08x (%u) --\n", sc.panic[i].pa, sc.panic[i].len);
        uint32_t n = sc.panic[i].len > 400 ? 400 : sc.panic[i].len;
        show_text((const uint8_t *)(uintptr_t)sc.panic[i].pa, n);
    }
    return &sc;
}

static void show_bytes(const char *what, const struct xnu_record *rec, const uint8_t *mem, uint32_t pa)
{
    if (pa < rec->phys_base || pa - rec->phys_base > rec->mem_size - 32) {
        klog(CON_DIM, "  %s %08x: not kernel RAM\n", what, pa);
        return;
    }
    const uint8_t *p = mem + ((pa & ~3u) - rec->phys_base);
    klog(CON_NORMAL, "  %s %08x:\n   %08x %08x %08x %08x\n   %08x %08x %08x %08x\n", what, pa & ~3u, ld_le32(p),
         ld_le32(p + 4), ld_le32(p + 8), ld_le32(p + 12), ld_le32(p + 16), ld_le32(p + 20), ld_le32(p + 24),
         ld_le32(p + 28));
}

/* config peek=VA: how the kernel's page tables map it and what DRAM holds there. */
static void show_peeks(const struct xnu_record *rec, const uint8_t *mem, const uint32_t *peek)
{
    static const char *const kinds[] = { "fault", "section", "page", "L2 not in kmem", "L1 not in kmem" };
    for (uint32_t i = 0; peek && i < 4; i++) {
        uint32_t va = peek[i];
        if (!va)
            continue;
        klog(CON_TITLE, "-- peek %08x --\n", va);
        for (uint32_t t = 0; t < 2; t++) {
            struct xnu_walk w;
            uint32_t l1 = rec->top + t * 0x4000u;
            xnu_va_walk(rec, mem, l1, va, &w);
            klog(CON_NORMAL, " L1@%08x: %s l1e %08x l2e %08x\n", l1, kinds[w.kind], w.l1e, w.l2e);
            if (w.kind == XNU_WALK_SECTION || w.kind == XNU_WALK_PAGE)
                show_bytes("mapped", rec, mem, w.pa);
        }
        if (va >= rec->virt_base && va - rec->virt_base < rec->mem_size)
            show_bytes("linear", rec, mem, va - rec->virt_base + rec->phys_base);
    }
}

/* The processes the previous kernel had: which daemons ran, and whether the ones the Lock Screen needs did. */
static void show_procs(const struct xnu_record *rec, const uint8_t *mem, const uint8_t *kernel, uint32_t ksize)
{
    static struct xnu_proc procs[160];
    uint32_t kp, n;
    if (!kernel || macho_symbol(kernel, ksize, "_kernproc", &kp)) {
        klog(CON_WARN, " no _kernproc symbol: no process list\n");
        return;
    }
    uint32_t ents, cands;
    uint32_t l1 = xnu_pm_find_l1(rec, mem, &ents, &cands);
    klog(l1 ? CON_NORMAL : CON_WARN, " kernel L1 %08x: %u entries (%u tables like it)\n", l1, ents, cands);
    int rc = xnu_pm_procs(rec, mem, l1, kp, procs, sizeof(procs) / sizeof(procs[0]), &n);
    uint32_t kpv = 0;
    int kpr = xnu_pm_read32(rec, mem, l1, kp, &kpv);
    klog(CON_TITLE, "-- %u processes (kernproc %08x = %s%08x)%s --\n", n, kp, kpr ? "unreadable " : "", kpv,
         rc == XNU_PROCS_EREAD ? ", list unreadable past here" : rc == XNU_PROCS_ELOOP ? ", list too long" : "");
    char line[80];
    uint32_t len = 0;
    for (uint32_t i = 0; i < n; i++) {
        const struct xnu_proc *p = &procs[i];
        /* p_stat: 1 idle (being created), 2 run, 3 sleep, 4 stopped, 5 zombie. */
        len += (uint32_t)k_snprintf(line + len, sizeof(line) - len, "%4u%c%-15.15s", p->pid,
                                    p->stat == 5 ? 'z' : p->stat == 4 ? 's' : p->stat == 1 ? 'i' : ' ', p->comm);
        if (i % 3 == 2 || i + 1 == n) {
            klog(CON_NORMAL, "%s\n", line);
            len = 0;
        }
    }
}

/* Printed last, so it is what stays on screen. */
static void show_frames(const struct xnu_pm_frame *frames, uint32_t nframe)
{
    for (uint32_t i = 0; i < nframe; i++) {
        const struct xnu_pm_frame *f = &frames[i];
        klog(CON_TITLE, "-- exception frame %08x --\n", f->va);
        klog(CON_BAD, " pc %08x lr %08x\n", f->pc, f->lr);
        klog(CON_BAD, " far %08x fsr %08x\n", f->far, f->fsr);
        klog(CON_NORMAL, " cpsr %08x sp %08x\n", f->cpsr, f->sp);
        for (uint32_t r = 0; r < 13; r += 2) {
            if (r + 1 < 13)
                klog(CON_NORMAL, " r%-2u %08x r%-2u %08x\n", r, f->r[r], r + 1, f->r[r + 1]);
            else
                klog(CON_NORMAL, " r%-2u %08x\n", r, f->r[r]);
        }
        for (uint32_t c = 0; c < f->ncaller; c += 3) {
            char line[40];
            uint32_t n = 0;
            for (uint32_t k = c; k < f->ncaller && k < c + 3; k++)
                n += (uint32_t)k_snprintf(line + n, sizeof(line) - n, " %08x", f->caller[k]);
            klog(CON_DIM, "%s\n", line);
        }
    }
}

/* Where iOS's cores were at their last timer ticks (kext/msmaudio/watch.c leaves them in
 * its own data). The last entry of a core that hung is at most 10 ms before the end. */
static void show_ticks(const struct xnu_record *rec, const uint8_t *mem)
{
    const uint32_t from = 0x00ae9000u, to = 0x00b01000u;    /* the audio kext, from the kernel's 0x80000000 */
    for (uint32_t o = from; to <= rec->mem_size && o + 64 + 2 * 16 * 32 <= to; o += 64) {
        const uint8_t *p = mem + o;
        if (ld_le32(p) != 0x4b434954u || ld_le32(p + 4) != 0x53574f48u)
            continue;
        for (uint32_t c = 0; c < 2; c++) {
            const uint8_t *t = p + 64 + c * 16 * 32;
            uint32_t last = 0;
            for (uint32_t i = 1; i < 16; i++)
                if (ld_le32(t + 32 * i) >= ld_le32(t + 32 * last) && !(last == 0 && i > 1 && ld_le32(t + 32 * i) == ld_le32(t)))
                    last = i;
            for (uint32_t k = 0; k < 16; k++) {             /* oldest first */
                const uint8_t *e = t + 32 * ((last + 1 + k) & 15u);
                if (ld_le32(e))
                    klog(CON_DIM, "tick cpu%u %u ms pc %08x lr %08x cpsr %08x thr %08x pend %x act %x tval %d\n", c,
                         ld_le32(e), ld_le32(e + 4), ld_le32(e + 16), ld_le32(e + 8), ld_le32(e + 12), ld_le32(e + 20),
                         ld_le32(e + 24), (int)ld_le32(e + 28));
            }
        }
        return;
    }
    klog(CON_DIM, " no tick record\n");
}

int xnu_postmortem(volatile struct xnu_record *r, const uint8_t *kernel, uint32_t ksize, const uint32_t *peek)
{
    static char text[4200];
    if (!xnu_record_valid(r) || r->state != XREC_JUMPED)
        return 0;
    struct xnu_record rec;
    k_memcpy(&rec, (const void *)r, sizeof(rec));
    r->state = XREC_REPORTED;

    klog(CON_TITLE, "== kernel run from boot #%u ==\n", rec.boot_count);
    klog(CON_DIM, " phys %08x mem %uM wdt %us\n", rec.phys_base, rec.mem_size >> 20, rec.watchdog_s);
    klog(rec.step == XSTEP_CACHES ? CON_GOOD : CON_BAD, " handoff reached: %s (%u/%u)\n",
         xnu_step_name(rec.step), rec.step, XSTEP_CACHES);
    struct xnu_pm pm;
    const uint8_t *mem = (const uint8_t *)(uintptr_t)rec.phys_base;
    xnu_pm_analyze(&rec, mem, &pm);
    if (pm.l1_marker_left == 4096)
        klog(CON_BAD, " L1 untouched: _start never ran\n");
    else
        klog(CON_GOOD, " L1: %u sections %u tables\n", pm.l1_sections, pm.l1_tables);
    static struct xnu_pm_diff d;
    int have_diff = kernel && !xnu_pm_diff(&rec, mem, kernel, ksize, &d);
    if (kernel && !have_diff)
        klog(CON_BAD, " __DATA compare: kernel file unusable\n");
    if (have_diff)
        show_data_diff(&rec, mem, &d);
    const struct xnu_pm_scan *sc = scan_ram(&rec, mem, kernel, ksize);
    if (!pm.msgbuf_found) {
        klog(CON_BAD, " no msgbuf found\n");
        show_pram(&rec);
    show_ticks(&rec, mem);
        show_peeks(&rec, mem, peek);
        show_procs(&rec, mem, kernel, ksize);
        show_frames(sc->frame, sc->nframe);
        return 1;
    }
    klog(pm.msg_bufx ? CON_GOOD : CON_WARN, " msgbuf %08x: %u/%u bytes\n", pm.msgbuf_pa, pm.msg_bufx,
         pm.msg_size);
    uint32_t n = xnu_pm_msgbuf_text(&rec, mem, &pm, text, sizeof(text));
    if (n) {
        klog(CON_TITLE, "-- kernel log --\n");
        /* klog formats into a small buffer: one line (or 120-byte piece) at a time. */
        for (uint32_t i = 0; i < n;) {
            uint32_t e = i;
            while (e < n && text[e] != '\n' && e - i < 120)
                e++;
            klog(CON_NORMAL, "%.*s\n", (int)(e - i), text + i);
            i = (e < n && text[e] == '\n') ? e + 1 : e;
        }
        klog(CON_TITLE, "-- end --\n");
    }
    show_pram(&rec);
    show_ticks(&rec, mem);
    show_peeks(&rec, mem, peek);
    show_procs(&rec, mem, kernel, ksize);
    show_frames(sc->frame, sc->nframe);
    return 1;
}
