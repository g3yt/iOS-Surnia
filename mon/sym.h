/*
 * Address -> name for surniamon's reports.
 *
 * dsc_*: the iOS 6 dyld shared cache ("dyld_v1   armv7"), read from the cache
 * file. Every process maps it at the same slid address, so one slide (where
 * shared_region_check_np says the first mapping is, minus its unslid address)
 * serves all of them. A name comes from the containing image's exported
 * symbols (its LC_SYMTAB, external range from LC_DYSYMTAB) or from the
 * cache's local symbols area, whichever is closer below the address.
 *
 * ks_*: kernel symbols, from a text file of "ADDR T _name" lines sorted by
 * address (fw/n94/kernel.syms, copied into the root filesystem at build).
 */
#ifndef SURNIAMON_SYM_H
#define SURNIAMON_SYM_H

#include <stdint.h>

struct dsc_image {
    uint32_t start, end;     /* unslid __TEXT range */
    uint32_t hdr;            /* file offset of the Mach-O header */
    uint32_t path;           /* file offset of the install name */
};

struct dsc {
    const uint8_t *map;
    uint32_t size;
    uint32_t slide;
    uint32_t text_lo, text_hi;           /* unslid range of the first (r-x) mapping */
    uint32_t text_fileoff;
    struct dsc_image *img;
    uint32_t nimg;
    uint32_t ls;                          /* local symbols info, file offset (0: none) */
    uint32_t ls_nlist, ls_nlist_count, ls_strings, ls_strings_size, ls_entries, ls_entries_count;
};

#define DSC_EMAGIC (-1)
#define DSC_EFORMAT (-2)

/* map: the whole cache file; img: room for every image. */
int dsc_init(struct dsc *d, const uint8_t *map, uint32_t size, struct dsc_image *img, uint32_t max_img);
/* The unslid address of the first mapping (to compute the slide with). */
uint32_t dsc_base(const struct dsc *d);
/* addr is a runtime address. Writes "name+0x1c" (or "Image+0x1234" without
 * a symbol) and returns 0, or returns -1 if addr is outside the cache. */
int dsc_symbolize(const struct dsc *d, uint32_t addr, char *out, uint32_t outlen);

struct ksym {
    uint32_t addr;
    uint32_t name;           /* offset into the text */
};

struct ksyms {
    const char *text;
    uint32_t len;
    struct ksym *sym;
    uint32_t n;
};

/* Parses up to max lines; returns the number of symbols. */
uint32_t ks_init(struct ksyms *k, const char *text, uint32_t len, struct ksym *sym, uint32_t max);
/* "name+0x1c" for the nearest symbol below addr within max_off, else -1. */
int ks_symbolize(const struct ksyms *k, uint32_t addr, uint32_t max_off, char *out, uint32_t outlen);

#endif
