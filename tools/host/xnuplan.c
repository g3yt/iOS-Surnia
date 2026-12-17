/*
 * xnuplan: runs the shim's kernel loader planning (macho.c, adt.c,
 * xnu_prep.c, memmap.c, fdt.c) on the host against the real inputs.
 *
 *   xnuplan kernel.macho DeviceTree.bin lk.dtb [out-devicetree.bin [ramdisk]]
 *
 * RAM is modelled as LK reports it on surnia (two 512 MiB banks), plus the
 * busy ranges the shim adds (shim, LK dtb, payload, plog, framebuffer).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adt.h"
#include "fdt.h"
#include "macho.h"
#include "memmap.h"
#include "xnu.h"

static unsigned char *slurp(const char *path, uint32_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        fprintf(stderr, "%s: read failed\n", path);
        exit(2);
    }
    fclose(f);
    *len = (uint32_t)n;
    return b;
}

static void note(const char *what, int rc)
{
    printf("  dt fix FAILED: %s (%d)\n", what, rc);
}

struct fr {
    uint64_t base[16], size[16];
    int n;
};

static void collect(void *ctx, uint64_t base, uint64_t size)
{
    struct fr *f = ctx;
    if (f->n < 16) {
        f->base[f->n] = base;
        f->size[f->n] = size;
        f->n++;
    }
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: xnuplan kernel.macho DeviceTree.bin lk.dtb [out.bin [ramdisk]]\n");
        return 2;
    }
    uint32_t klen, dlen, flen;
    unsigned char *kb = slurp(argv[1], &klen), *db = slurp(argv[2], &dlen), *fb = slurp(argv[3], &flen);

    static struct macho_image k;
    int rc = macho_parse(kb, klen, &k);
    if (rc) {
        printf("kernel: %s\n", macho_strerror(rc));
        return 1;
    }
    printf("kernel: entry %#x, vm %#x-%#x, %u segments\n", k.entry, k.vm_lo, k.vm_hi, k.nseg);
    for (uint32_t i = 0; i < k.nseg; i++)
        printf("  %-16s vm %#010x +%#09x file %#09x +%#09x\n", k.seg[i].name, k.seg[i].vmaddr,
               k.seg[i].vmsize, k.seg[i].fileoff, k.seg[i].filesize);

    static struct dt_info dt;
    if (dt_parse(fb, flen, &dt)) {
        printf("lk dtb unreadable\n");
        return 1;
    }
    dt.nram = 2; /* as LK reports it on hardware */
    dt.ram[0].base = 0x80000000;
    dt.ram[0].size = 0x20000000;
    dt.ram[1].base = 0xA0000000;
    dt.ram[1].size = 0x20000000;
    static struct memmap m;
    memmap_init(&m, &dt);
    memmap_add_busy(&m, 0x80008000, 0x40000, "shim");
    memmap_add_busy(&m, 0x81E00000, 0x100000, "lk-dtb");
    uint32_t rlen = 0;
    if (argc > 5)
        free(slurp(argv[5], &rlen));
    /* LK loads the payload at 0x82000000; the kernel and RAM disk in it are LZSS
     * (about half size) and expand into the largest free range, like the shim does. */
    memmap_add_busy(&m, 0x82000000, 0x1000000, "payload");
    {
        uint64_t b, sz;
        if (memmap_largest_free(&m, 0x100000, &b, &sz))
            memmap_add_busy(&m, b, ((uint64_t)klen + rlen + 0x1FFFFF) & ~0xFFFFFull, "expanded");
    }
    memmap_add_busy(&m, 0xBFF00000, 0x100000, "plog");

    static struct xnu_plan p;
    if (rlen > 0x4000000u) {
        /* A root filesystem: the shim's split layout (main.c plan_root), from the free
         * ranges before anything is expanded: the highest one and the one below it. */
        memmap_init(&m, &dt);
        memmap_add_busy(&m, 0x80008000, 0x40000, "shim");
        memmap_add_busy(&m, 0x81E00000, 0x100000, "lk-dtb");
        memmap_add_busy(&m, 0x82000000, 0x1000000, "payload");
        memmap_add_busy(&m, 0xBFF00000, 0x100000, "plog");
        struct fr f = { { 0 }, { 0 }, 0 };
        memmap_free_ranges(&m, 0x1000, collect, &f);
        int hi = -1, lo = -1;
        for (int i = 0; i < f.n; i++)
            if (hi < 0 || f.base[i] > f.base[hi])
                hi = i;
        for (int i = 0; i < f.n && hi >= 0; i++)
            if (i != hi && f.base[i] + f.size[i] <= f.base[hi] && (lo < 0 || f.base[i] > f.base[lo]))
                lo = i;
        if (lo < 0) {
            printf("no split layout\n");
            return 1;
        }
        struct xnu_split sp = { (uint32_t)f.base[lo], (uint32_t)(f.base[lo] + f.size[lo]), (uint32_t)f.base[hi],
                                (uint32_t)(f.base[hi] + f.size[hi]) };
        printf("split: %#x-%#x + %#x-%#x, identlate patch %s\n", sp.lo_base, sp.lo_end, sp.hi_base, sp.hi_end,
               xnu_identity_late(kb, klen, &k) ? "present" : "MISSING");
        rc = xnu_plan_split(&k, &sp, dlen, rlen, &p);
    } else {
        rc = xnu_plan(&k, &m, dlen, rlen, &p);
    }
    if (rc) {
        printf("plan failed: %d\n", rc);
        return 1;
    }
    printf("plan: physBase %#x memSize %#x (%u MiB) entry_phys %#x\n", p.phys_base, p.mem_size,
           p.mem_size >> 20, p.entry_phys);
    printf("      kernel_end %#x dt %#x+%#x rd %#x+%#x args %#x top %#x (+tables %#x)\n", p.kernel_end,
           p.dt_phys, p.dt_size, p.rd_phys, p.rd_size, p.args_phys, p.top, p.top + XNU_TABLES_SIZE);
    uint32_t entry_sec = p.entry_phys & ~(XNU_SECTION - 1);
    printf("      identity section %#x vs window %#x-%#x: %s\n", entry_sec, p.virt_base,
           p.virt_base + p.mem_size,
           entry_sec >= p.virt_base && entry_sec < p.virt_base + p.mem_size
               ? (rlen > 0x4000000u ? "inside (put back by idfix)" : "COLLIDES") : "clear");

    struct adt a;
    rc = adt_open(&a, db, dlen);
    if (rc) {
        printf("devicetree unreadable: %d\n", rc);
        return 1;
    }
    struct xnu_dt_params dp = { 19200000u, 1209600000u, 0x12345678u, 0x83400000u, 540u * 960u * 4u, 0x0123456789abcdefull };
    int bad = xnu_fix_dt(&a, &p, &k, &dp, note);
    printf("devicetree: %u bytes, %d failed edits\n", a.size, bad);
    int ne = xnu_no_effaceable_storage(&a);
    printf("/defaults no-effaceable-storage: %s (%d)\n", ne ? "NOT set" : "set", ne);
    bad += ne != 0;
    uint32_t off = 0;
    int miss = xnu_disable_iphone_devices(&a, &off);
    printf("iPhone devices disabled: %u, not found: %d\n", off, miss);
    bad += miss;
    {
        /* Core 1 for iOS (config smp_kernel=1), on a copy: the output tree stays single-core. */
        unsigned char *smp_db = malloc(dlen);
        struct adt sa;
        int sb = -1;
        if (smp_db) {
            memcpy(smp_db, db, dlen);
            sb = adt_open(&sa, smp_db, dlen) ? -1 : xnu_smp_dt(&sa);
            free(smp_db);
        }
        printf("cpu1 for iOS (smp_kernel=1): %d failed edits\n", sb);
        bad += sb != 0;
    }
    if (argc > 4) {
        FILE *o = fopen(argv[4], "wb");
        if (!o || fwrite(db, 1, dlen, o) != dlen) {
            perror(argv[4]);
            return 2;
        }
        fclose(o);
    }
    static uint8_t ba[XNU_BOOTARGS_SIZE];
    struct xnu_video v = { 0x83400000u, 1, 2160, 540, 960, 32 };
    xnu_bootargs(ba, &p, &v, "-v");
    printf("boot_args:");
    for (int i = 0; i < 0x40; i += 4)
        printf(" %08x", ba[i] | ba[i + 1] << 8 | ba[i + 2] << 16 | (uint32_t)ba[i + 3] << 24);
    printf("\n");
    free(kb);
    free(db);
    free(fb);
    return bad ? 1 : 0;
}
