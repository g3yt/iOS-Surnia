/*
 * Placement, boot_args and Apple device tree preparation for the kernel.
 * Portable: runs in the shim and, unchanged, in the host tests and in
 * tools/host/xnuplan (against the real kernelcache and DeviceTree).
 */
#include "xnu.h"
#include "lib.h"
#include "smp.h"

static uint32_t align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1) & ~(a - 1);
}

struct pick {
    const struct macho_image *k;
    uint32_t virt_base, need;
    uint32_t best_base, best_mem;
};

/*
 * Largest memSize the kernel can have when physBase = base inside a free
 * range of size len. The identity section of the entry code must not fall
 * in the linear window [virtBase, virtBase + memSize) unless the two
 * mappings coincide (physBase == virtBase).
 */
static void consider(void *ctx, uint64_t base64, uint64_t len64)
{
    struct pick *pk = ctx;
    if (base64 >= 0x100000000ull)
        return;
    uint32_t base = (uint32_t)base64;
    uint64_t lim = len64;
    if (base64 + len64 > 0x100000000ull)
        lim = 0x100000000ull - base64;
    if (base != pk->virt_base) {
        uint32_t entry_sec = (base + (pk->k->entry - pk->virt_base)) & ~(XNU_SECTION - 1);
        if (entry_sec >= pk->virt_base && (uint64_t)(entry_sec - pk->virt_base) < lim)
            lim = entry_sec - pk->virt_base;
    }
    uint32_t mem = (uint32_t)(lim & ~(uint64_t)(XNU_SECTION - 1));
    if (mem >= pk->need && mem > pk->best_mem) {
        pk->best_base = base;
        pk->best_mem = mem;
    }
}

int xnu_plan(const struct macho_image *k, const struct memmap *m, uint32_t dt_size, uint32_t rd_size,
             struct xnu_plan *p)
{
    k_memset(p, 0, sizeof(*p));
    uint32_t virt_base = k->vm_lo & ~(XNU_SECTION - 1);
    if (k->entry < k->vm_lo || k->entry >= k->vm_hi)
        return XNU_EIMAGE;

    uint32_t span = align_up(k->vm_hi - virt_base, XNU_PAGE);
    if (rd_size > 0x40000000u)
        return XNU_ENOROOM;
    uint32_t layout = span + align_up(dt_size, XNU_PAGE) + align_up(rd_size, XNU_PAGE) +
                      XNU_PAGE /* boot_args */;
    struct pick pk = { k, virt_base, layout + XNU_TABLES_SIZE + XNU_MIN_FREE + XNU_PRAM_SIZE, 0, 0 };
    memmap_free_ranges(m, XNU_SECTION, consider, &pk);
    if (!pk.best_mem)
        return XNU_ENOROOM;

    p->virt_base = virt_base;
    p->phys_base = pk.best_base;
    p->mem_size = pk.best_mem - XNU_PRAM_SIZE;   /* pram: the top of the range, outside the kernel's RAM */
    p->pram_phys = p->phys_base + p->mem_size;
    p->pram_size = XNU_PRAM_SIZE;
    p->entry_phys = xnu_phys(p, k->entry);
    p->kernel_end = p->phys_base + span;
    p->dt_phys = p->kernel_end;
    p->dt_size = dt_size;
    p->rd_phys = align_up(p->dt_phys + dt_size, XNU_PAGE);
    p->rd_size = rd_size;
    p->args_phys = p->rd_phys + align_up(rd_size, XNU_PAGE);
    p->top = p->args_phys + XNU_PAGE;
    return 0;
}

static int kernel_word(const uint8_t *kernel, uint32_t ksize, const struct macho_image *k, uint32_t va, uint32_t want)
{
    for (uint32_t i = 0; i < k->nseg; i++) {
        const struct macho_seg *s = &k->seg[i];
        if (va < s->vmaddr || va - s->vmaddr >= s->filesize || s->filesize - (va - s->vmaddr) < 4)
            continue;
        uint32_t o = s->fileoff + (va - s->vmaddr);
        return o + 4 <= ksize && ld_le32(kernel + o) == want;
    }
    return 0;
}

int xnu_has_holeskip(const uint8_t *kernel, uint32_t ksize, const struct macho_image *k)
{
    return kernel_word(kernel, ksize, k, 0x80077e08u, 0xbe7af00bu) &&      /* b.w 0x80083b00 */
           kernel_word(kernel, ksize, k, 0x80077e40u, 0xbe5ef00bu) &&      /* b.w 0x80083b00 */
           kernel_word(kernel, ksize, k, 0x80083b08u, 0xf2416813u) &&      /* ldr r3, [r2]; movw r1, #0x1000 */
           kernel_word(kernel, ksize, k, 0x80083b0cu, 0xf6ca0100u);        /* ...; movt r1, #0xaeff */
}

struct end_of {
    uint64_t at, end;
};

static void find_end(void *ctx, uint64_t base, uint64_t size)
{
    struct end_of *e = ctx;
    if (base <= e->at && e->at < base + size)
        e->end = base + size;
}

int xnu_plan_hole(const struct macho_image *k, const struct memmap *m, uint32_t dt_size, struct xnu_plan *p)
{
    k_memset(p, 0, sizeof(*p));
    uint32_t virt_base = k->vm_lo & ~(XNU_SECTION - 1);
    if (k->entry < k->vm_lo || k->entry >= k->vm_hi)
        return XNU_EIMAGE;
    struct end_of e = { XNU_HOLE_END, 0 };
    memmap_free_ranges(m, XNU_PAGE, find_end, &e);
    if (e.end > 0x100000000ull)
        e.end = 0x100000000ull;
    uint32_t end = (uint32_t)(e.end & ~(uint64_t)(XNU_SECTION - 1));
    if (e.end < XNU_HOLE_END + (uint64_t)XNU_SECTION || !memmap_in_ram(m, XNU_BIG_BASE, end - XNU_BIG_BASE) ||
        memmap_overlap(m, XNU_BIG_BASE, XNU_HOLE - XNU_BIG_BASE) >= 0)
        return XNU_ENOROOM;
    uint32_t span = align_up(k->vm_hi - virt_base, XNU_PAGE);
    uint32_t mem = end - XNU_BIG_BASE - XNU_PRAM_SIZE;
    /* the identity section outside [virtBase, virtBase + memSize), as in consider() */
    if (((XNU_BIG_BASE + (k->entry - virt_base)) & ~(XNU_SECTION - 1)) - virt_base < mem)
        return XNU_ENOROOM;
    p->virt_base = virt_base;
    p->phys_base = XNU_BIG_BASE;
    p->mem_size = mem;
    p->pram_phys = XNU_BIG_BASE + mem;
    p->pram_size = XNU_PRAM_SIZE;
    p->entry_phys = xnu_phys(p, k->entry);
    p->kernel_end = p->phys_base + span;
    p->dt_phys = p->kernel_end;
    p->dt_size = dt_size;
    p->rd_phys = align_up(p->dt_phys + dt_size, XNU_PAGE);
    p->args_phys = p->rd_phys;
    p->top = p->args_phys + XNU_PAGE;
    p->hole_phys = XNU_HOLE;
    p->hole_size = XNU_HOLE_END - XNU_HOLE;
    /* everything the kernel takes before it hands out pages one by one stays below the hole */
    if ((uint64_t)p->top + XNU_TABLES_SIZE + XNU_MIN_FREE > XNU_HOLE)
        return XNU_ENOROOM;
    return 0;
}

/*
 * _start (10B329, 0x80086228): lsr r7, pc, #20; add r5, r4, r7, lsl #2;
 * lsl r7, r7, #20; orr fp, r7, r6; then str fp, [r5] (stock) or a nop
 * (identlate writes the entry later).
 */
int xnu_identity_late(const uint8_t *kernel, uint32_t ksize, const struct macho_image *k)
{
    static const uint32_t seq[4] = { 0xe1a07a2fu, 0xe0845107u, 0xe1a07a07u, 0xe187b006u };
    for (uint32_t i = 0; i < k->nseg; i++) {
        const struct macho_seg *s = &k->seg[i];
        if (k->entry < s->vmaddr || k->entry - s->vmaddr >= s->filesize)
            continue;
        uint32_t at = s->fileoff + ((k->entry - s->vmaddr) & ~3u);
        uint32_t end = s->fileoff + s->filesize;
        if (end > ksize)
            end = ksize;
        for (uint32_t o = at; o + 20 <= end && o < at + 0x800; o += 4) {
            if (ld_le32(kernel + o) != seq[0] || ld_le32(kernel + o + 4) != seq[1] ||
                ld_le32(kernel + o + 8) != seq[2] || ld_le32(kernel + o + 12) != seq[3])
                continue;
            return ld_le32(kernel + o + 16) == 0xe320f000u;
        }
    }
    return 0;
}

int xnu_plan_split(const struct macho_image *k, const struct xnu_split *s, uint32_t dt_size,
                   uint32_t rd_size, struct xnu_plan *p)
{
    k_memset(p, 0, sizeof(*p));
    uint32_t virt_base = k->vm_lo & ~(XNU_SECTION - 1);
    if (k->entry < k->vm_lo || k->entry >= k->vm_hi)
        return XNU_EIMAGE;
    uint32_t span = align_up(k->vm_hi - virt_base, XNU_PAGE);
    uint32_t phys_base = align_up(s->lo_base, XNU_SECTION);
    if (phys_base < s->lo_base || s->lo_end <= phys_base || s->hi_base < s->lo_end || s->hi_end <= s->hi_base)
        return XNU_ENOROOM;
    uint64_t rd_phys = align_up(phys_base + span + dt_size, XNU_PAGE);
    uint64_t rd_end = rd_phys + align_up(rd_size, XNU_PAGE);
    if (rd_end > s->lo_end)
        return XNU_ENOROOM;
    uint32_t args = align_up(s->hi_base, XNU_PAGE);
    uint32_t wend = s->hi_end & ~(XNU_SECTION - 1);
    if ((uint64_t)args + XNU_PAGE + XNU_TABLES_SIZE + XNU_MIN_FREE + XNU_PRAM_SIZE > wend)
        return XNU_ENOROOM;
    uint32_t mem = wend - phys_base - XNU_PRAM_SIZE;
    if (mem > 0x40000000u)                   /* arm_vm_init caps max_mem at 1 GiB */
        return XNU_ENOROOM;

    p->virt_base = virt_base;
    p->phys_base = phys_base;
    p->mem_size = mem;
    p->pram_phys = phys_base + mem;
    p->pram_size = XNU_PRAM_SIZE;
    p->entry_phys = xnu_phys(p, k->entry);
    p->kernel_end = phys_base + span;
    p->dt_phys = p->kernel_end;
    p->dt_size = dt_size;
    p->rd_phys = (uint32_t)rd_phys;
    p->rd_size = rd_size;
    p->args_phys = args;
    p->top = args + XNU_PAGE;

    /*
     * Until idfix runs (first thing at the kernel's VAs), the window section
     * at VA = the entry's physical section maps that physical section instead
     * of its linear one. _start's stack is in the kernel image; boot_args and
     * the tables it builds must not be behind that section either.
     */
    uint32_t sec = p->entry_phys & ~(XNU_SECTION - 1);
    if (sec >= virt_base && sec - virt_base < mem) {
        if (sec - virt_base < span)
            return XNU_EALIAS;
        uint32_t alias = sec - virt_base + phys_base;
        if (alias < p->top + XNU_TABLES_SIZE && args < alias + XNU_SECTION)
            return XNU_EALIAS;
    }
    return 0;
}

void xnu_bootargs(uint8_t *ba, const struct xnu_plan *p, const struct xnu_video *v, const char *cmdline)
{
    for (uint32_t i = 0; i < XNU_BOOTARGS_SIZE; i++)
        ba[i] = 0;
    /*
     * pe_identify_machine (0x802794c0 in 10B329, called by PE_init_platform
     * with this struct) panics "Epoch Mismatch" unless Version == 18:
     * "ldrh r0,[r0,#2]; cmp r0,#18". Seen on hardware (debug kernel, run 5).
     * Revision is not checked there; 1 as in iBoot's struct.
     */
    st_le16(ba + BA_REVISION, 1);
    st_le16(ba + BA_VERSION, XNU_BOOTARGS_EPOCH);
    st_le32(ba + BA_VIRTBASE, p->virt_base);
    st_le32(ba + BA_PHYSBASE, p->phys_base);
    st_le32(ba + BA_MEMSIZE, p->mem_size);
    st_le32(ba + BA_TOPKERNEL, p->top);
    st_le32(ba + BA_VIDEO + 0, v->base);
    st_le32(ba + BA_VIDEO + 4, v->display);
    st_le32(ba + BA_VIDEO + 8, v->stride);
    st_le32(ba + BA_VIDEO + 12, v->width);
    st_le32(ba + BA_VIDEO + 16, v->height);
    st_le32(ba + BA_VIDEO + 20, v->depth);
    st_le32(ba + BA_MACHTYPE, 0);
    st_le32(ba + BA_DTREE, p->dt_phys - p->phys_base + p->virt_base);
    st_le32(ba + BA_DTREE_LEN, p->dt_size);
    uint32_t i = 0;
    for (; cmdline && cmdline[i] && i < XNU_CMDLINE_LEN - 1; i++)
        ba[XNU_CMDLINE_OFF + i] = (uint8_t)cmdline[i];
    ba[XNU_CMDLINE_OFF + i] = 0;
    /*
     * The RAM disk again, for the kernel patch in IOFindBSDRoot that falls back
     * to these when /chosen/memory-map "RAMDisk" is missing from the registry
     * (hardware runs 33-34). Only appended whole: a cut-off number would be
     * worse than none.
     */
    if (p->rd_size) {
        char extra[48];
        int n = k_snprintf(extra, sizeof(extra), "%srd-base=0x%x rd-size=0x%x", i ? " " : "",
                           p->rd_phys, p->rd_size);
        if (n > 0 && i + (uint32_t)n < XNU_CMDLINE_LEN) {
            for (int j = 0; j < n; j++)
                ba[XNU_CMDLINE_OFF + i + j] = (uint8_t)extra[j];
            ba[XNU_CMDLINE_OFF + i + n] = 0;
        }
    }
}

static int fix(int rc, const char *what, void (*note)(const char *, int))
{
    if (rc && note)
        note(what, rc);
    return rc != 0;
}

/* memory-map entries iBoot names; placeholders are claimed in index order. */
static int claim_slot(struct adt *a, int mm, int *next, const char *name, uint32_t addr, uint32_t size)
{
    char ph[24];
    for (; *next < 16; (*next)++) {
        k_snprintf(ph, sizeof(ph), "MemoryMapReserved-%d", *next);
        if (adt_prop(a, mm, ph) < 0)
            continue;
        int rc = adt_rename(a, mm, ph, name);
        if (!rc)
            rc = adt_set_u32x2(a, mm, name, addr, size);
        (*next)++;
        return rc;
    }
    return ADT_ENOENT;
}

static const char *const iphone_by_compat[] = {
    "/arm-io/aic", "/arm-io/gpio", "/arm-io/pmgr", "/arm-io/wdt", "/arm-io/pl310",
    "/arm-io/flash-controller0", "/arm-io/spi1", "/arm-io/spi1/multi-touch", "/arm-io/uart0",
    "/arm-io/uart1", "/arm-io/uart3", "/arm-io/uart5", "/arm-io/uart5/gas-gauge", "/arm-io/pke",
    "/arm-io/i2c0", "/arm-io/i2c0/pmu", "/arm-io/i2c0/audio0", "/arm-io/i2c0/headset-switch",
    "/arm-io/i2c1", "/arm-io/i2c1/compass", "/arm-io/i2c1/als", "/arm-io/i2c2",
    "/arm-io/i2c2/accelerometer", "/arm-io/i2c2/gyro", "/arm-io/i2c2/gyro1", "/arm-io/otgphyctrl",
    "/arm-io/usb-complex", "/arm-io/usb-complex/usb-device", "/arm-io/usb-complex/usb-ehci",
    "/arm-io/usb-complex/usb-ohci0", "/arm-io/usb-complex/usb-ohci1", "/arm-io/iop", "/arm-io/dwi",
    "/arm-io/clcd", "/arm-io/mipi-dsim", "/arm-io/mipi-dsim/lcd", "/arm-io/rgbout",
    "/arm-io/tv-out", "/arm-io/displayport", "/arm-io/ae2", "/arm-io/highland-park",
    "/arm-io/i2s-switch", "/arm-io/i2s0", "/arm-io/i2s1", "/arm-io/i2s1/audio-baseband-voice",
    "/arm-io/i2s2", "/arm-io/i2s2/audio2", "/arm-io/i2s3", "/arm-io/i2s3/audio3",
    "/arm-io/i2s3/audio-baseband", "/arm-io/dart-nrt", "/arm-io/dart-nrt/mapper-jpeg",
    "/arm-io/dart-nrt/mapper-scaler", "/arm-io/scaler", "/arm-io/jpeg", "/arm-io/vxe",
    "/arm-io/vxd", "/arm-io/sgx", "/arm-io/dart-rt", "/arm-io/dart-rt/mapper-isp", "/arm-io/isp",
    "/dock", "/backlight",
};
static const char *const iphone_by_name[] = {
    "/arm-io/cdma", "/arm-io/uart0/iap", "/arm-io/uart3/bluetooth",
    "/arm-io/usb-complex/usb-ehci/hsic-baseband", "/arm-io/usb-complex/usb-ehci/wlan", "/buttons",
    "/baseband", "/sacm",
    "/arm-io/scaler", "/backlight",   /* matched by name as well as compatible */
};

int xnu_disable_iphone_devices(struct adt *a, uint32_t *disabled)
{
    int missing = 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof(iphone_by_compat) / sizeof(iphone_by_compat[0]); i++) {
        int node = adt_find(a, iphone_by_compat[i]);
        if (node < 0 || adt_rename(a, node, "compatible", "compatible~")) {
            missing++;
            continue;
        }
        n++;
    }
    for (uint32_t i = 0; i < sizeof(iphone_by_name) / sizeof(iphone_by_name[0]); i++) {
        /* Every node at this path: N94 has two /arm-io/scaler nodes, and a
         * renamed node no longer resolves, so the next lookup finds the next. */
        uint32_t found = 0;
        for (;;) {
            int node = adt_find(a, iphone_by_name[i]);
            int pr = node < 0 ? node : adt_prop(a, node, "name");
            if (pr < 0 || adt_prop_len(a, pr) < 2)
                break;
            adt_prop_value(a, pr)[0] = '~';
            int ty = adt_prop(a, node, "device_type");
            if (ty >= 0 && adt_prop_len(a, ty) >= 2)
                adt_prop_value(a, ty)[0] = '~';
            if (adt_prop(a, node, "compatible") >= 0)
                adt_rename(a, node, "compatible", "compatible~");
            found++;
        }
        if (!found)
            missing++;
        n += found;
    }
    /* CPU1: its device_type "cpu" matches AppleARMCPU, which would start it the
     * S5L way. xnu_smp_dt gives it back when the shim hands core 1 to iOS
     * (config smp_kernel=1, shim/include/smp.h). */
    int c1 = adt_find(a, "/cpus/cpu1");
    int ty = c1 < 0 ? c1 : adt_prop(a, c1, "device_type");
    if (ty < 0 || adt_prop_len(a, ty) < 2)
        missing++;
    else {
        adt_prop_value(a, ty)[0] = '~';
        n++;
    }
    /*
     * "/" secure-root-prefix ("md" on N94): with a matching root (rd=md0),
     * AppleARMPE's "SecureRootName" (from IOSecureBSDRoot) waits for the AES
     * engine's IOAESAccelerator to answer "SecureRoot". Its node is disabled
     * above (surnia has no such engine), so bsd_init would wait forever after
     * mounting root (hardware run 39). Without the prefix, "SecureRootName"
     * returns 0 at once and the RAM disk stays the root.
     */
    if (adt_rename(a, adt_find(a, "/"), "secure-root-prefix", "secure-root-prefix~"))
        missing++;
    else
        n++;
    if (disabled)
        *disabled = n;
    return missing;
}

static uint32_t le32_at(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A platform-function property <phandle code arg>: checks the first two
 * words and, if set, writes the third. Returns 0, or 1 if not as expected. */
static int smp_fn_arg(struct adt *a, int node, const char *name, uint32_t phandle, uint32_t code, uint32_t arg,
                      int set)
{
    int pr = adt_prop(a, node, name);
    if (pr < 0 || adt_prop_len(a, pr) < 12)
        return 1;
    uint8_t *v = adt_prop_value(a, pr);
    if (le32_at(v) != phandle || le32_at(v + 4) != code)
        return 1;
    for (int i = 0; set && i < 4; i++)
        v[8 + i] = (uint8_t)(arg >> (8 * i));
    return 0;
}

/* Pass 0 checks every property, pass 1 edits: a tree that is not as
 * expected is left alone (cpu1 stays disabled). */
int xnu_smp_dt(struct adt *a)
{
    for (int set = 0; set < 2; set++) {
        int bad = 0;
        for (uint32_t c = 0; c < SMP_IOS_CPUS; c++) {
            char path[] = "/cpus/cpu0";
            path[9] = (char)('0' + c);
            int node = adt_find(a, path);
            if (node < 0) {
                bad++;
                continue;
            }
            if (c) {
                /* xnu_disable_iphone_devices made it "~pu". */
                int ty = adt_prop(a, node, "device_type");
                if (ty < 0 || adt_prop_len(a, ty) < 4 || k_memcmp(adt_prop_value(a, ty), "~pu", 4))
                    bad++;
                else if (set)
                    adt_prop_value(a, ty)[0] = 'c';
            }
            bad += smp_fn_arg(a, node, "function-enable_core", SMP_PH_PMGR, SMP_FN_CORE, c, set);
            bad += smp_fn_arg(a, node, "function-ipi_dispatch", SMP_PH_AIC, SMP_FN_IPID, SMP_IPI_SELF | c, set);
            bad += smp_fn_arg(a, node, "function-ipi_dispatch_other", SMP_PH_AIC, SMP_FN_IPID, 0, set);
            static const char *const gone[2] = { "function-cpu_idle", "function-platform_cache" };
            for (int g = 0; g < 2; g++) {
                if (adt_prop(a, node, gone[g]) < 0)
                    bad++;
                else if (set) {
                    char to[40];
                    uint32_t n = k_strlen(gone[g]);
                    k_memcpy(to, gone[g], n);
                    to[n] = '~';
                    to[n + 1] = 0;
                    bad += adt_rename(a, node, gone[g], to) != 0;
                }
            }
        }
        if (bad)
            return bad;
    }
    return 0;
}

int xnu_no_effaceable_storage(struct adt *a)
{
    int d = adt_find(a, "/defaults");
    if (d < 0)
        return d;
    if (adt_prop(a, d, "no-effaceable-storage") >= 0)
        return 0;
    return adt_rename(a, d, "kern.hibernation_min_processes", "no-effaceable-storage");
}

uint8_t xnu_nvram_cksum(const uint8_t *hdr)
{
    uint8_t sum = hdr[0];
    for (int i = 2; i < 16; i++) {
        uint8_t t = (uint8_t)(sum + hdr[i]);
        if (t < sum)
            t++;
        sum = t;
    }
    return sum;
}

static void nvram_part(uint8_t *h, uint8_t sig, uint32_t bytes, const char *name)
{
    h[0] = sig;
    h[2] = (uint8_t)(bytes >> 4);
    h[3] = (uint8_t)(bytes >> 12);
    for (int i = 0; i < 12; i++)
        h[4 + i] = 0;
    for (int i = 0; i < 12 && name[i]; i++)
        h[4 + i] = (uint8_t)name[i];
    h[1] = xnu_nvram_cksum(h);
}

int xnu_nvram_image(uint8_t *buf, uint32_t len)
{
    if (len < 64 || (len & 15) || len >= 0x100000u)
        return -1;
    for (uint32_t i = 0; i < len; i++)
        buf[i] = 0;
    uint32_t common = (len / 2) & ~15u;
    nvram_part(buf, 0x70, common, "common");
    nvram_part(buf + common, 0x7f, len - common, "wwwwwwwwwwww");
    return 0;
}

int xnu_fix_dt(struct adt *a, const struct xnu_plan *p, const struct macho_image *k,
               const struct xnu_dt_params *dp, void (*note)(const char *what, int rc))
{
    int bad = 0;

    int mm = adt_find(a, "/chosen/memory-map");
    bad += fix(mm < 0 ? mm : 0, "/chosen/memory-map", note);
    if (mm >= 0) {
        int next = 0;
        char name[ADT_NAME_LEN];
        for (uint32_t i = 0; i < k->nseg; i++) {
            k_snprintf(name, sizeof(name), "Kernel-%s", k->seg[i].name);
            bad += fix(claim_slot(a, mm, &next, name, xnu_phys(p, k->seg[i].vmaddr),
                                  align_up(k->seg[i].vmsize, 0x1000)), name, note);
        }
        bad += fix(claim_slot(a, mm, &next, "DeviceTree", p->dt_phys, align_up(p->dt_size, 0x1000)),
                   "DeviceTree", note);
        if (p->rd_size)
            bad += fix(claim_slot(a, mm, &next, "RAMDisk", p->rd_phys, p->rd_size), "RAMDisk", note);
        bad += fix(claim_slot(a, mm, &next, "BootArgs", p->args_phys, XNU_PAGE), "BootArgs", note);
    }

    int cpu0 = adt_find(a, "/cpus/cpu0");
    bad += fix(cpu0 < 0 ? cpu0 : 0, "/cpus/cpu0", note);
    if (cpu0 >= 0) {
        bad += fix(adt_set_u32(a, cpu0, "timebase-frequency", dp->timebase_hz), "timebase-frequency", note);
        bad += fix(adt_set_u32(a, cpu0, "clock-frequency", dp->cpu_hz), "clock-frequency", note);
        /* Informational on this kernel; MSM8916 bus (PCNoC) and DDR rates. */
        bad += fix(adt_set_u32(a, cpu0, "bus-frequency", 100000000u), "bus-frequency", note);
        bad += fix(adt_set_u32(a, cpu0, "memory-frequency", 533000000u), "memory-frequency", note);
        bad += fix(adt_set_u32(a, cpu0, "peripheral-frequency", 100000000u), "peripheral-frequency", note);
        bad += fix(adt_set_u32(a, cpu0, "fixed-frequency", dp->timebase_hz), "fixed-frequency", note);
    }

    int mem = adt_find(a, "/memory");
    bad += fix(mem < 0 ? mem : adt_set_u32x2(a, mem, "reg", p->phys_base, p->mem_size), "/memory reg", note);
    int pram = adt_find(a, "/pram");
    bad += fix(pram < 0 ? pram : adt_set_u32x2(a, pram, "reg", p->pram_phys, p->pram_size), "/pram reg", note);
    if (dp->fb_phys) {
        int vram = adt_find(a, "/vram");
        bad += fix(vram < 0 ? vram : adt_set_u32x2(a, vram, "reg", dp->fb_phys, dp->fb_size), "/vram reg", note);
    }

    /* The panel's dot pitch, also left 0 for iBoot to fill in
     * (IOMobileFramebufferGetDotPitch). iOS lays out surnia's frame as the
     * iPhone 4S's screen, so it gets that screen's 326 dots per inch; the
     * node itself stays disabled (iphone_by_compat), the kext drives the
     * panel. */
    int clcd = adt_find(a, "/arm-io/clcd");
    bad += fix(clcd < 0 ? clcd : adt_set_u32(a, clcd, "dot-pitch", 326), "clcd dot-pitch", note);

    /* Bluetooth: plain H4 framing (the 4S's 3 is Broadcom's, with a wake line) and
     * the address BTServer asks for, the one kext/msmaudio/wcnss.c gives the radio. */
    int bt = adt_find(a, "/arm-io/uart3/bluetooth");
    if (bt >= 0) {
        static const uint8_t addr[6] = { 0x02, 0x53, 0x55, 0x52, 0x4e, 0x02 };
        bad += fix(adt_set_u32(a, bt, "transport-encoding", 1), "bluetooth transport", note);
        int mac = adt_prop(a, bt, "local-mac-address");
        if (mac >= 0 && adt_prop_len(a, mac) == 6u)
            for (int i = 0; i < 6; i++)
                adt_prop_value(a, mac)[i] = addr[i];
    }

    int chosen = adt_find(a, "/chosen");
    bad += fix(chosen < 0 ? chosen : 0, "/chosen", note);
    if (chosen >= 0) {
        bad += fix(adt_set_u32(a, chosen, "debug-enabled", 1), "debug-enabled", note);
        /* iBoot fills in the display's scale; the template holds 0. With 0,
         * QuartzCore's main display has infinite bounds (640x960 pixels over
         * scale 0), and backboardd maps every touch to inf, inf: it scales
         * the digitizer's 0..1 position by [[CADisplay displays][0] bounds]
         * (backboardd+0x73be, +0xd146), so no touch landed anywhere (run
         * 77). iOS draws surnia's frame as an iPhone 4S's 640x960 Retina
         * screen: 2 pixels a point. */
        bad += fix(adt_set_u32(a, chosen, "display-scale", 2), "display-scale", note);
        int nv = adt_prop(a, chosen, "nvram-proxy-data");
        bad += fix(nv < 0 ? nv : xnu_nvram_image(adt_prop_value(a, nv), adt_prop_len(a, nv)),
                   "nvram-proxy-data", note);
        if (dp->unique_id)
            bad += fix(adt_set_u32x2(a, chosen, "unique-chip-id", (uint32_t)dp->unique_id,
                                     (uint32_t)(dp->unique_id >> 32)), "unique-chip-id", note);
        int rs = adt_prop(a, chosen, "random-seed");
        if (rs >= 0) {
            /* xorshift32 stretched from the caller's entropy. */
            uint32_t x = dp->seed ? dp->seed : 0x2545F491u;
            uint32_t len = adt_prop_len(a, rs);
            uint8_t *v = adt_prop_value(a, rs);
            for (uint32_t i = 0; i < len; i++) {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;
                v[i] = (uint8_t)(x >> 24);
            }
        } else {
            bad += fix(rs, "random-seed", note);
        }
    }
    return bad;
}

uint64_t xnu_unique_id(const char *serial)
{
    if (!serial || !*serial)
        return 0;
    uint64_t h = 0xCBF29CE484222325ull;
    for (; *serial; serial++) {
        h ^= (uint8_t)*serial;
        h *= 0x100000001B3ull;
    }
    return h ? h : 1;
}

/* ---------------- post-mortem ---------------- */

int xnu_record_valid(const volatile struct xnu_record *r)
{
    return r->magic == XREC_MAGIC && r->magic_inv == ~XREC_MAGIC && r->version == XREC_VERSION &&
           r->mem_size && r->top > r->phys_base && r->top - r->phys_base < r->mem_size &&
           r->kernel_end > r->phys_base && r->kernel_end - r->phys_base <= r->mem_size;
}

const char *xnu_step_name(uint32_t step)
{
    static const char *const names[] = {
        "none", "record", "ps_hold", "watchdog", "gic", "timers", "in kernel",
    };
    return step < sizeof(names) / sizeof(names[0]) ? names[step] : "?";
}

static uint32_t rd32(const uint8_t *mem, const struct xnu_record *r, uint32_t pa)
{
    return ld_le32(mem + (pa - r->phys_base));
}

void xnu_pm_analyze(const struct xnu_record *r, const uint8_t *mem, struct xnu_pm *pm)
{
    k_memset(pm, 0, sizeof(*pm));

    /* L1: 4096 entries at top. The kernel zeroes them and writes sections. */
    if (r->top - r->phys_base + 0x4000u <= r->mem_size) {
        for (uint32_t i = 0; i < 4096; i++) {
            uint32_t d = rd32(mem, r, r->top + 4 * i);
            if (d == XNU_MARKER)
                pm->l1_marker_left++;
            else if ((d & 3u) == 2u)
                pm->l1_sections++;
            else if ((d & 3u) == 1u)
                pm->l1_tables++;
        }
    }

    pm->kl1_pa = xnu_pm_find_l1(r, mem, &pm->kl1_entries, &pm->kl1_count);

    /*
     * msgbuf header: the kernel's static one lives in __DATA (0x802e8ef8 in
     * 10B329), so scanning the loaded image is enough. The header is in the
     * image with msg_bufx = 0 before the kernel runs; its buffer is in
     * __bss, zeroed by the loader. Take the candidate with the most text.
     */
    uint32_t end = r->kernel_end - 20;
    for (uint32_t pa = r->phys_base; pa < end; pa += 4) {
        if (rd32(mem, r, pa) != MSG_MAGIC)
            continue;
        uint32_t size = rd32(mem, r, pa + 4), bufx = rd32(mem, r, pa + 8);
        uint32_t bufr = rd32(mem, r, pa + 12), bufc = rd32(mem, r, pa + 16);
        if (size < 256 || size > 0x400000 || bufx >= size || bufr >= size)
            continue;
        /* The buffer: in the linear map, or kmem (mapped through the kernel's L1). */
        uint32_t w0;
        if (bufc & 3u || xnu_pm_read32(r, mem, pm->kl1_pa, bufc, &w0) ||
            xnu_pm_read32(r, mem, pm->kl1_pa, bufc + ((size - 1) & ~3u), &w0))
            continue;
        if (pm->msgbuf_found && bufx <= pm->msg_bufx)
            continue;
        pm->msgbuf_found = 1;
        pm->msgbuf_pa = pa;
        pm->msg_size = size;
        pm->msg_bufx = bufx;
        pm->msg_bufr = bufr;
        pm->bufc_va = bufc;
    }
}

uint32_t xnu_pm_msgbuf_text(const struct xnu_record *r, const uint8_t *mem, const struct xnu_pm *pm,
                            char *out, uint32_t max)
{
    if (!pm->msgbuf_found || !max)
        return 0;
    uint32_t n = 0, wva = 1, w = 0;
    /* Ring: the oldest byte is at the write index once it has wrapped. */
    for (uint32_t i = 0; i < pm->msg_size && n < max - 1; i++) {
        uint32_t va = pm->bufc_va + (pm->msg_bufx + i) % pm->msg_size;
        if ((va & ~3u) != wva) {
            wva = va & ~3u;
            if (xnu_pm_read32(r, mem, pm->kl1_pa, wva, &w))
                w = 0;              /* an unmapped page: its bytes are skipped like NULs */
        }
        uint8_t c = (uint8_t)(w >> (8 * (va & 3u)));
        if (c == 0)
            continue;
        out[n++] = (c == '\n' || (c >= 32 && c < 127)) ? (char)c : '?';
    }
    out[n] = 0;
    return n;
}

/* ---------------- __DATA comparison ---------------- */

static int is_code(const struct macho_image *img, uint32_t v)
{
    v &= ~1u;  /* Thumb bit */
    for (uint32_t i = 0; i < img->nseg; i++) {
        const struct macho_seg *s = &img->seg[i];
        if ((!k_strncmp(s->name, "__TEXT", 7) || !k_strncmp(s->name, "__PRELINK_TEXT", 15)) &&
            v - s->vmaddr < s->vmsize)
            return 1;
    }
    return 0;
}

static uint8_t file_byte(const uint8_t *kernel, const struct macho_seg *s, uint32_t off)
{
    return off < s->filesize ? kernel[s->fileoff + off] : 0;
}

static uint32_t file_word(const uint8_t *kernel, const struct macho_seg *s, uint32_t off)
{
    if (off + 4 <= s->filesize)
        return ld_le32(kernel + s->fileoff + off);
    uint32_t w = 0;
    for (uint32_t i = 0; i < 4; i++)
        w |= (uint32_t)file_byte(kernel, s, off + i) << (8 * i);
    return w;
}

/* The saved sp equals the frame's address + 0x170 and the saved cpsr holds a valid mode. */
static int is_frame(const uint8_t *w, uint32_t va)
{
    uint32_t mode = ld_le32(w + 0x40) & 0x1Fu;
    int mode_ok = mode == 0x10 || mode == 0x11 || mode == 0x12 || mode == 0x13 || mode == 0x17 ||
                  mode == 0x1B || mode == 0x1F;
    return ld_le32(w + 0x34) == va + XNU_KFRAME_SIZE && mode_ok && ld_le32(w + 0x3C) != 0;
}

/* above: the memory just above the frame (the interrupted stack), n bytes of it. */
static void read_frame(const uint8_t *w, uint32_t va, const struct macho_image *img, const uint8_t *above,
                       uint32_t n, struct xnu_pm_frame *f)
{
    k_memset(f, 0, sizeof(*f));
    f->va = va;
    for (uint32_t i = 0; i < 13; i++)
        f->r[i] = ld_le32(w + 4 * i);
    f->sp = ld_le32(w + 0x34);
    f->lr = ld_le32(w + 0x38);
    f->pc = ld_le32(w + 0x3C);
    f->cpsr = ld_le32(w + 0x40);
    f->fsr = ld_le32(w + 0x44);
    f->far = ld_le32(w + 0x48);
    for (uint32_t c = 0; img && c + 4 <= n && f->ncaller < XNU_PM_MAXCALLER; c += 4) {
        uint32_t v = ld_le32(above + c);
        if (is_code(img, v))
            f->caller[f->ncaller++] = v;
    }
}

int xnu_pm_diff(const struct xnu_record *r, const uint8_t *mem, const uint8_t *kernel, uint32_t ksize,
                struct xnu_pm_diff *d)
{
    struct macho_image img;
    k_memset(d, 0, sizeof(*d));
    if (macho_parse(kernel, ksize, &img))
        return -1;
    const struct macho_seg *ds = 0;
    for (uint32_t i = 0; i < img.nseg; i++)
        if (!k_strncmp(img.seg[i].name, "__DATA", 7))
            ds = &img.seg[i];
    if (!ds || ds->vmaddr < r->virt_base || ds->vmaddr - r->virt_base > r->mem_size ||
        r->mem_size - (ds->vmaddr - r->virt_base) < ds->vmsize)
        return -1;
    const uint8_t *ram = mem + (ds->vmaddr - r->virt_base);  /* mem is phys_base */
    uint32_t size = ds->vmsize & ~3u;
    d->seg_va = ds->vmaddr;
    d->seg_size = ds->vmsize;

    /* The stacks are zero-filled arrays in the file's data: the longest zero run. */
    uint32_t run = 0, best = 0, best_end = 0, fsize = ds->filesize & ~3u;
    for (uint32_t off = 0; off <= fsize; off += 4) {
        if (off < fsize && !ld_le32(kernel + ds->fileoff + off)) {
            run += 4;
            continue;
        }
        if (run > best) {
            best = run;
            best_end = off;
        }
        run = 0;
    }
    uint32_t s_lo = 0, s_hi = 0;
    if (best >= 0x800) {
        s_lo = best_end - best;
        s_hi = best_end;
        d->stack_lo = ds->vmaddr + s_lo;
        d->stack_hi = ds->vmaddr + s_hi;
    }

    uint32_t last_page = ~0u;
    for (uint32_t off = 0; off < size; off += 4) {
        uint32_t got = ld_le32(ram + off);
        if (got == file_word(kernel, ds, off))
            continue;
        d->changed++;
        if (off >> 12 != last_page) {
            d->pages++;
            last_page = off >> 12;
        }
        int in_stack = off >= s_lo && off < s_hi;
        if (in_stack && !d->stack_low)
            d->stack_low = ds->vmaddr + off;
        if (!is_code(&img, got))
            continue;
        d->text_ptrs++;
        if (!in_stack)
            continue;
        d->stack_ptrs++;
        if (d->nptr < XNU_PM_MAXPTR) {
            d->ptr[d->nptr].va = ds->vmaddr + off;
            d->ptr[d->nptr].val = got;
            d->nptr++;
        }
    }

    /*
     * Exception frames: scanned from the top of the stacks down, so the first
     * one found is the oldest (the original fault).
     */
    if (s_hi - s_lo >= XNU_KFRAME_SIZE) {
        for (uint32_t off = s_hi - XNU_KFRAME_SIZE; ; off -= 4) {
            uint32_t va = ds->vmaddr + off;
            if (d->nframe < XNU_PM_MAXFRAME && is_frame(ram + off, va))
                read_frame(ram + off, va, &img, ram + off + XNU_KFRAME_SIZE, s_hi - off - XNU_KFRAME_SIZE,
                           &d->frame[d->nframe++]);
            if (off < s_lo + 4)
                break;
        }
    }

    /* New text: printable runs (panic strings, log buffers) that differ from the file. */
    uint32_t start = 0, len = 0, chg = 0;
    for (uint32_t off = 0; off <= ds->vmsize; off++) {
        uint8_t b = off < ds->vmsize ? ram[off] : 0;
        int t = off < ds->vmsize && ((b >= 0x20 && b < 0x7f) || b == '\n' || b == '\t');
        if (t) {
            if (!len)
                start = off;
            len++;
            chg += b != file_byte(kernel, ds, off);
            continue;
        }
        if (len >= 16 && chg >= 8 && d->nstr < XNU_PM_MAXSTR) {
            d->str[d->nstr].va = ds->vmaddr + start;
            d->str[d->nstr].len = len;
            d->nstr++;
        }
        len = chg = 0;
    }
    return 0;
}

uint32_t xnu_text_runs(const uint8_t *buf, uint32_t n, uint32_t minlen, struct xnu_text_run *out, uint32_t max)
{
    uint32_t cnt = 0, start = 0, len = 0;
    for (uint32_t i = 0; i <= n && cnt < max; i++) {
        uint8_t b = i < n ? buf[i] : 0;
        if (i < n && ((b >= 0x20 && b < 0x7f) || b == '\n' || b == '\t')) {
            if (!len)
                start = i;
            len++;
            continue;
        }
        if (len >= minlen) {
            out[cnt].off = start;
            out[cnt].len = len;
            cnt++;
        }
        len = 0;
    }
    return cnt;
}

/* ---------------- whole-RAM search ---------------- */

static int panic_at(const uint8_t *p, uint32_t left)
{
    static const char pat[] = "panic(";
    if (left < sizeof(pat) - 1)
        return 0;
    for (uint32_t i = 0; i < sizeof(pat) - 1; i++)
        if (p[i] != (uint8_t)pat[i])
            return 0;
    return 1;
}

/* 1 if the 6 bytes at va (p) are loaded unchanged from the kernel file: a format string, not a message. */
static int in_kernel_file(const struct macho_image *img, const uint8_t *kernel, uint32_t va, const uint8_t *p)
{
    for (uint32_t i = 0; img && i < img->nseg; i++) {
        const struct macho_seg *sg = &img->seg[i];
        if (va < sg->vmaddr || va - sg->vmaddr + 6 > sg->filesize)
            continue;
        const uint8_t *f = kernel + sg->fileoff + (va - sg->vmaddr);
        for (uint32_t j = 0; j < 6; j++)
            if (f[j] != p[j])
                return 0;
        return 1;
    }
    return 0;
}

void xnu_pm_scan(const struct xnu_record *r, const uint8_t *mem, const uint8_t *pram,
                 const uint8_t *kernel, uint32_t ksize, struct xnu_pm_scan *s,
                 void (*progress)(uint32_t done, uint32_t total))
{
    struct macho_image img;
    const struct macho_image *ip = 0;
    k_memset(s, 0, sizeof(*s));
    if (kernel && !macho_parse(kernel, ksize, &img))
        ip = &img;

    /*
     * One aligned word load per word: on the phone this memory is uncached
     * (MMU off), so every load is a bus access. A word v at offset off is the
     * saved-sp slot (+0x34) of a frame at off - 0x34 if v == va(off) + 0x13C.
     * Scanned top down, so frames come out oldest-first on each stack.
     */
    uint32_t size = r->mem_size & ~3u;
    if ((uintptr_t)mem & 3u)
        return;
    const volatile uint32_t *wp = (const volatile uint32_t *)(const void *)mem;
    /* the hole of xnu_plan_hole is not the kernel's (tzlog is TrustZone's) */
    uint32_t hole = r->phys_base < XNU_HOLE && XNU_HOLE - r->phys_base < size ? XNU_HOLE - r->phys_base : size;
    for (uint32_t off = size; off >= 4;) {
        off -= 4;
        if (off >= hole && off < hole + (XNU_HOLE_END - XNU_HOLE))
            off = hole - 4u;
        if (progress && !(off & 0xFFFFFFu))
            progress(size - off, size);
        uint32_t v = wp[off >> 2];
        if (!v)
            continue;
        uint32_t va = r->virt_base + off;
        if (v == va - 0x34u + XNU_KFRAME_SIZE && off >= 0x34u && s->nframe < XNU_PM_MAXFRAME) {
            uint32_t fo = off - 0x34u;
            if (fo + XNU_KFRAME_SIZE <= size && is_frame(mem + fo, va - 0x34u)) {
                uint32_t above = size - fo - XNU_KFRAME_SIZE;
                read_frame(mem + fo, va - 0x34u, ip, mem + fo + XNU_KFRAME_SIZE, above < 0x400 ? above : 0x400,
                           &s->frame[s->nframe++]);
            }
        }
        /* "panic(" can start at any byte: only words holding a 'p' are looked at closer. */
        uint32_t x = v ^ 0x70707070u;
        if (s->npanic < XNU_PM_MAXPANIC && ((x - 0x01010101u) & ~x & 0x80808080u)) {
            for (uint32_t k = 0; k < 4; k++) {
                if (!panic_at(mem + off + k, size - off - k) || in_kernel_file(ip, kernel, va + k, mem + off + k))
                    continue;
                uint32_t n = 0;
                const uint8_t *t = mem + off + k;
                while (off + k + n < size && n < 2000 && ((t[n] >= 0x20 && t[n] < 0x7f) || t[n] == '\n' || t[n] == '\t'))
                    n++;
                s->panic[s->npanic].pa = r->phys_base + off + k;
                s->panic[s->npanic].len = n;
                s->npanic++;
                break;
            }
        }
    }
    s->pram_first = r->pram_size;
    for (uint32_t i = 0; pram && i + 4 <= r->pram_size && !((uintptr_t)pram & 3u); i += 4) {
        uint32_t v = ((const volatile uint32_t *)(const void *)pram)[i >> 2];
        for (uint32_t k = 0; k < 4; k++)
            if ((v >> (8 * k)) & 0xFFu) {
                if (!s->pram_nonzero)
                    s->pram_first = i + k;
                s->pram_nonzero++;
            }
    }
}

uint32_t xnu_unpack7(const uint8_t *in, uint32_t n, char *out, uint32_t outmax)
{
    uint32_t len = 0;
    if (!outmax)
        return 0;
    for (uint32_t g = 0; g + 7 <= n; g += 7) {
        uint64_t acc = 0;
        for (uint32_t b = 0; b < 7; b++)
            acc |= (uint64_t)in[g + b] << (8 * b);
        for (uint32_t k = 0; k < 8; k++) {
            char c = (char)((acc >> (7 * k)) & 0x7F);
            if (!c || len + 1 >= outmax)
                goto done;
            out[len++] = c;
        }
    }
done:
    out[len] = '\0';
    return len;
}

uint32_t xnu_unpack7_all(const uint8_t *in, uint32_t n, char *out, uint32_t outmax, uint32_t *first_nul)
{
    static const char mark[] = "\n~~\n";
    uint32_t len = 0;
    int in_nul = 0;
    if (first_nul)
        *first_nul = n;
    if (!outmax)
        return 0;
    for (uint32_t g = 0; g + 7 <= n; g += 7) {
        uint64_t acc = 0;
        for (uint32_t b = 0; b < 7; b++)
            acc |= (uint64_t)in[g + b] << (8 * b);
        for (uint32_t k = 0; k < 8; k++) {
            char c = (char)((acc >> (7 * k)) & 0x7F);
            if (!c) {
                if (first_nul && *first_nul == n)
                    *first_nul = g;
                in_nul = 1;
                continue;
            }
            if (in_nul) {
                in_nul = 0;
                for (uint32_t m = 0; m < sizeof(mark) - 1 && len + 1 < outmax; m++)
                    out[len++] = mark[m];
            }
            if (len + 1 >= outmax)
                goto done;
            out[len++] = c;
        }
    }
done:
    out[len] = '\0';
    return len;
}

static int in_kmem(const struct xnu_record *r, uint32_t pa, uint32_t n)
{
    return pa >= r->phys_base && pa - r->phys_base <= r->mem_size && r->mem_size - (pa - r->phys_base) >= n;
}

void xnu_va_walk(const struct xnu_record *r, const uint8_t *mem, uint32_t l1_pa, uint32_t va,
                 struct xnu_walk *w)
{
    k_memset(w, 0, sizeof(*w));
    uint32_t l1a = l1_pa + (va >> 20) * 4;
    if (!in_kmem(r, l1_pa, 0x4000)) {
        w->kind = XNU_WALK_L1_OUT;
        return;
    }
    uint32_t e = ld_le32(mem + (l1a - r->phys_base));
    w->l1e = e;
    switch (e & 3) {
    case 2:
        w->kind = XNU_WALK_SECTION;
        if (e & (1u << 18))         /* supersection: 16 MB */
            w->pa = (e & 0xFF000000u) | (va & 0x00FFFFFFu);
        else
            w->pa = (e & 0xFFF00000u) | (va & 0x000FFFFFu);
        return;
    case 1: {
        uint32_t l2a = (e & 0xFFFFFC00u) + ((va >> 12) & 0xFFu) * 4;
        if (!in_kmem(r, l2a, 4)) {
            w->kind = XNU_WALK_L2_OUT;
            return;
        }
        uint32_t e2 = ld_le32(mem + (l2a - r->phys_base));
        w->l2e = e2;
        if (e2 & 2) {
            w->kind = XNU_WALK_PAGE;
            w->pa = (e2 & 0xFFFFF000u) | (va & 0xFFFu);
        } else if (e2 & 1) {
            w->kind = XNU_WALK_PAGE;
            w->pa = (e2 & 0xFFFF0000u) | (va & 0xFFFFu);
        }
        return;
    }
    default:
        return;                     /* fault (or reserved) */
    }
}

int xnu_pm_read32(const struct xnu_record *r, const uint8_t *mem, uint32_t l1_pa, uint32_t va, uint32_t *out)
{
    if (va & 3u)
        return -1;
    if (va >= r->virt_base && va - r->virt_base < r->mem_size) {
        *out = ld_le32(mem + (va - r->virt_base));
        return 0;
    }
    if (!l1_pa)
        return -1;
    struct xnu_walk w;
    xnu_va_walk(r, mem, l1_pa, va, &w);
    if ((w.kind == XNU_WALK_SECTION || w.kind == XNU_WALK_PAGE) && in_kmem(r, w.pa, 4)) {
        *out = ld_le32(mem + (w.pa - r->phys_base));
        return 0;
    }
    return -1;
}

uint32_t xnu_pm_find_l1(const struct xnu_record *r, const uint8_t *mem, uint32_t *entries, uint32_t *count)
{
    uint32_t best = 0, best_n = 0, cand = 0;
    uint32_t sec0 = r->phys_base & 0xFFF00000u, i0 = r->virt_base >> 20;
    uint32_t first = (r->phys_base + 0x3FFFu) & ~0x3FFFu;
    for (uint32_t pa = first; in_kmem(r, pa, 0x4000); pa += 0x4000) {
        const uint8_t *t = mem + (pa - r->phys_base);
        uint32_t e0 = ld_le32(t + i0 * 4), e1 = ld_le32(t + (i0 + 1) * 4);
        if ((e0 & 3u) != 2u || (e1 & 3u) != 2u || (e0 & (1u << 18)) ||
            (e0 & 0xFFF00000u) != sec0 || (e1 & 0xFFF00000u) != sec0 + 0x100000u)
            continue;
        cand++;
        uint32_t n = 0;
        for (uint32_t i = 0x800; i < 4096; i++)
            if (ld_le32(t + i * 4) & 3u)
                n++;
        if (n > best_n) {
            best_n = n;
            best = pa;
        }
    }
    if (entries)
        *entries = best_n;
    if (count)
        *count = cand;
    return best;
}

static int read_proc(const struct xnu_record *r, const uint8_t *mem, uint32_t l1, uint32_t va, struct xnu_proc *p)
{
    uint32_t stat, comm[XNU_COMM_LEN / 4];
    k_memset(p, 0, sizeof(*p));
    p->va = va;
    if (xnu_pm_read32(r, mem, l1, va + XNU_PROC_PID, &p->pid) ||
        xnu_pm_read32(r, mem, l1, va + XNU_PROC_PPID, &p->ppid) ||
        xnu_pm_read32(r, mem, l1, va + XNU_PROC_TASK, &p->task) ||
        xnu_pm_read32(r, mem, l1, va + XNU_PROC_STAT, &stat))
        return -1;
    p->stat = stat & 0xFFu;
    for (uint32_t i = 0; i < XNU_COMM_LEN / 4; i++)
        if (xnu_pm_read32(r, mem, l1, va + XNU_PROC_COMM + 4 * i, &comm[i]))
            return -1;
    for (uint32_t i = 0; i < XNU_COMM_LEN; i++) {
        char c = (char)((comm[i / 4] >> (8 * (i % 4))) & 0xFFu);
        if (!c)
            break;
        p->comm[i] = (c >= 32 && c < 127) ? c : '?';
    }
    return 0;
}

int xnu_pm_procs(const struct xnu_record *r, const uint8_t *mem, uint32_t l1, uint32_t kernproc_va,
                 struct xnu_proc *out, uint32_t max, uint32_t *n)
{
    uint32_t count = 0, p;
    /* The kernel image (where allproc lives) is linear: [virt_base, + kernel_end - phys_base). */
    uint32_t img_end = r->virt_base + (r->kernel_end - r->phys_base);
    int rc = 0;
    if (n)
        *n = 0;
    if (xnu_pm_read32(r, mem, l1, kernproc_va, &p) || !p)
        return XNU_PROCS_EREAD;
    for (;;) {
        if (count == max) {
            rc = XNU_PROCS_ELOOP;
            break;
        }
        if (read_proc(r, mem, l1, p, &out[count])) {
            rc = XNU_PROCS_EREAD;
            break;
        }
        count++;
        uint32_t prev;
        if (xnu_pm_read32(r, mem, l1, p + XNU_PROC_PREV, &prev)) {
            rc = XNU_PROCS_EREAD;
            break;
        }
        if (prev >= r->virt_base && prev < img_end)
            break;                  /* &allproc: this was the newest process */
        p = prev;
    }
    if (n)
        *n = count;
    return rc ? rc : (int)count;
}
