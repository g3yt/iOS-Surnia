/*
 * dtinfo: runs the shim's own device tree code (shim/src/fdt.c, memmap.c)
 * on the host against real DTBs, e.g. those inside a stock boot image.
 *   dtinfo file.dtb [plog_base] [ram_size]
 * LK fills /memory in at boot, so stock trees carry no RAM size; pass
 * ram_size (e.g. 0x40000000 for surnia) to model it.
 */
#include <stdio.h>
#include <stdlib.h>
#include "fdt.h"
#include "memmap.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: dtinfo file.dtb [plog_base]\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f)
        return perror(argv[1]), 2;
    static unsigned char buf[4 << 20];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    uint64_t plog = argc > 2 ? strtoull(argv[2], 0, 0) : 0xBFF00000ull;

    static struct dt_info dt;
    int rc = dt_parse(buf, (uint32_t)n, &dt);
    if (rc)
        return printf("dt_parse failed: %d\n", rc), 1;
    printf("model      %s\ncompatible %s\n", dt.model, dt.compatible);
    printf("msm-id    ");
    for (uint32_t i = 0; i < dt.n_msm_id; i++)
        printf(" %#x", dt.msm_id[i]);
    printf("\nboard-id  ");
    for (uint32_t i = 0; i < dt.n_board_id; i++)
        printf(" %#x", dt.board_id[i]);
    printf("\n");
    for (int i = 0; i < dt.nram; i++)
        printf("ram        %#010llx +%#010llx\n", (unsigned long long)dt.ram[i].base, (unsigned long long)dt.ram[i].size);
    for (int i = 0; i < dt.nrsv; i++)
        printf("reserved   %#010llx +%#010llx %s\n", (unsigned long long)dt.rsv[i].base,
               (unsigned long long)dt.rsv[i].size, dt.rsv[i].label);
    if (dt.rsv_truncated)
        printf("reserved list TRUNCATED at %d\n", DT_MAX_RSV);

    if (dt.ndynamic)
        printf("dynamic    %d carve-out(s) with base 0 (placed by Linux; ignored)\n", dt.ndynamic);
    if (!dt.nram && argc > 3) {
        dt.ram[0].base = 0x80000000ull;
        dt.ram[0].size = strtoull(argv[3], 0, 0);
        dt.nram = 1;
        printf("ram        assumed %#010llx +%#010llx (LK fills /memory at boot)\n",
               (unsigned long long)dt.ram[0].base, (unsigned long long)dt.ram[0].size);
    }
    static struct memmap m;
    memmap_init(&m, &dt);
    int ov = memmap_overlap(&m, plog, 0x100000);
    printf("plog %#llx: %s%s\n", (unsigned long long)plog, ov < 0 ? "free" : "OVERLAPS ",
           ov < 0 ? "" : m.busy[ov].what);
    memmap_add_busy(&m, 0x80008000, 0x40000, "shim");
    memmap_add_busy(&m, plog, 0x100000, "plog");
    uint64_t b, s;
    if (memmap_largest_free(&m, 0x100000, &b, &s))
        printf("largest free %#010llx +%#010llx (%llu MiB)\n", (unsigned long long)b, (unsigned long long)s,
               (unsigned long long)(s >> 20));
    return 0;
}
