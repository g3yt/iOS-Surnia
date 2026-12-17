/* Read-only flattened device tree access (portable, bounds-checked). */
#ifndef SURNIA_FDT_H
#define SURNIA_FDT_H

#include <stdint.h>

#define FDT_MAGIC 0xD00DFEEDu

struct fdt {
    const uint8_t *blob;
    uint32_t totalsize;
    uint32_t off_struct, size_struct;
    uint32_t off_strings, size_strings;
    uint32_t off_rsvmap;
};

/* Returns 0 on success, negative on a malformed or foreign blob. */
int fdt_open(struct fdt *f, const void *blob, uint32_t max_size);

/* Nodes are identified by their offset in the struct block; -1 = none. */
int fdt_root(const struct fdt *f);
const char *fdt_node_name(const struct fdt *f, int node);
int fdt_first_child(const struct fdt *f, int node);
int fdt_next_sibling(const struct fdt *f, int node);
/* Child whose name is `name` or starts with `name@`. */
int fdt_subnode(const struct fdt *f, int parent, const char *name);
const void *fdt_getprop(const struct fdt *f, int node, const char *name, uint32_t *len);
/* Reads a 1- or 2-cell big-endian number; returns 0 if the property is absent/odd. */
int fdt_getprop_num(const struct fdt *f, int node, const char *name, uint64_t *out);

int fdt_rsvmap_get(const struct fdt *f, int idx, uint64_t *addr, uint64_t *size);

/* ---- what the shim needs from LK's tree ---- */

#define DT_MAX_RAM 8
#define DT_MAX_RSV 40

struct mem_range {
    uint64_t base;
    uint64_t size;
    char label[28];
};

struct dt_info {
    char model[64];
    char compatible[64];
    uint32_t msm_id[4];
    uint32_t n_msm_id;
    uint32_t board_id[4];
    uint32_t n_board_id;
    struct mem_range ram[DT_MAX_RAM];
    int nram;
    struct mem_range rsv[DT_MAX_RSV];
    int nrsv;
    int rsv_truncated;
    int ndynamic;           /* carve-outs with base 0: placed by Linux at boot, not reserved */
    uint64_t initrd_start, initrd_end;
    int has_initrd;
    char bootargs[512];
    char serialno[40];      /* LK's androidboot.serialno= value, from the whole cmdline */
};

int dt_parse(const void *blob, uint32_t max_size, struct dt_info *out);

#endif
