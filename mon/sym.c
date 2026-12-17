/* Symbol lookup for surniamon: see sym.h. */
#include "sym.h"

#include "lib.h"

#define LC_SEGMENT 0x1
#define LC_SYMTAB 0x2
#define LC_DYSYMTAB 0xb
#define N_STAB 0xe0
#define N_TYPE 0x0e
#define N_SECT 0x0e
#define NLIST_SIZE 12

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int in_file(const struct dsc *d, uint32_t off, uint32_t n)
{
    return off <= d->size && n <= d->size - off;
}

int dsc_init(struct dsc *d, const uint8_t *map, uint32_t size, struct dsc_image *img, uint32_t max_img)
{
    k_memset(d, 0, sizeof(*d));
    d->map = map;
    d->size = size;
    d->img = img;
    if (size < 0x60 || k_memcmp(map, "dyld_v1", 7) != 0)
        return DSC_EMAGIC;
    uint32_t moff = le32(map + 16), mcount = le32(map + 20);
    uint32_t ioff = le32(map + 24), icount = le32(map + 28);
    if (mcount < 1 || !in_file(d, moff, 32) || icount > max_img || !in_file(d, ioff, icount * 32))
        return DSC_EFORMAT;
    /* dyld_cache_mapping_info: u64 address, u64 size, u64 fileOffset, u32 maxProt, u32 initProt */
    d->text_lo = le32(map + moff);
    d->text_hi = d->text_lo + le32(map + moff + 8);
    d->text_fileoff = le32(map + moff + 16);
    if (d->text_hi < d->text_lo)
        return DSC_EFORMAT;
    if (moff >= 0x58 && le32(map + 0x48) && le32(map + 0x50)) {
        /* localSymbolsOffset (u64 at 0x48), localSymbolsSize (u64 at 0x50) */
        uint32_t ls = le32(map + 0x48);
        if (in_file(d, ls, 24)) {
            d->ls = ls;
            d->ls_nlist = ls + le32(map + ls);
            d->ls_nlist_count = le32(map + ls + 4);
            d->ls_strings = ls + le32(map + ls + 8);
            d->ls_strings_size = le32(map + ls + 12);
            d->ls_entries = ls + le32(map + ls + 16);
            d->ls_entries_count = le32(map + ls + 20);
            if (!in_file(d, d->ls_nlist, d->ls_nlist_count * NLIST_SIZE) ||
                !in_file(d, d->ls_strings, d->ls_strings_size) || !in_file(d, d->ls_entries, d->ls_entries_count * 12))
                d->ls = 0;
        }
    }
    /* dyld_cache_image_info: u64 address, u64 modTime, u64 inode, u32 pathFileOffset, u32 pad */
    for (uint32_t i = 0; i < icount; i++) {
        const uint8_t *e = map + ioff + i * 32;
        uint32_t addr = le32(e);
        if (addr < d->text_lo || addr >= d->text_hi)
            continue;
        uint32_t hdr = addr - d->text_lo + d->text_fileoff;
        if (!in_file(d, hdr, 28) || le32(map + hdr) != 0xfeedface)
            continue;
        uint32_t ncmds = le32(map + hdr + 16), cmd_off = hdr + 28;
        uint32_t start = 0, end = 0;
        for (uint32_t c = 0; c < ncmds && in_file(d, cmd_off, 8); c++) {
            uint32_t cmd = le32(map + cmd_off), csz = le32(map + cmd_off + 4);
            if (csz < 8 || !in_file(d, cmd_off, csz))
                break;
            if (cmd == LC_SEGMENT && csz >= 56 && k_memcmp(map + cmd_off + 8, "__TEXT\0", 7) == 0) {
                start = le32(map + cmd_off + 24);
                end = start + le32(map + cmd_off + 28);
            }
            cmd_off += csz;
        }
        if (end <= start)
            continue;
        struct dsc_image *m = &img[d->nimg++];
        m->start = start;
        m->end = end;
        m->hdr = hdr;
        m->path = le32(e + 24);
    }
    /* Sorted by start, for the binary search. */
    for (uint32_t i = 1; i < d->nimg; i++) {
        struct dsc_image t = img[i];
        uint32_t j = i;
        while (j > 0 && img[j - 1].start > t.start) {
            img[j] = img[j - 1];
            j--;
        }
        img[j] = t;
    }
    return 0;
}

uint32_t dsc_base(const struct dsc *d)
{
    return d->text_lo;
}

static const struct dsc_image *find_image(const struct dsc *d, uint32_t a)
{
    uint32_t lo = 0, hi = d->nimg;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (d->img[mid].start <= a)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return NULL;
    const struct dsc_image *m = &d->img[lo - 1];
    return a < m->end ? m : NULL;
}

struct best {
    uint32_t value;
    const char *name;
    uint32_t name_max;
};

/* The closest defined, non-debug symbol at or below a among n nlists. */
static void scan_nlist(const struct dsc *d, uint32_t nl, uint32_t n, uint32_t strs, uint32_t strsize, uint32_t a,
                       uint32_t lo, struct best *b)
{
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = d->map + nl + i * NLIST_SIZE;
        uint8_t type = e[4];
        if ((type & N_STAB) || (type & N_TYPE) != N_SECT)
            continue;
        uint32_t v = le32(e + 8) & ~1u;
        if (v > a || v < lo || (b->name && v <= b->value))
            continue;
        uint32_t strx = le32(e);
        if (strx >= strsize)
            continue;
        const char *s = (const char *)d->map + strs + strx;
        if (k_strncmp(s, "<redacted>", 10) == 0)
            continue;
        b->value = v;
        b->name = s;
        b->name_max = strsize - strx;
    }
}

static void put_name(char *out, uint32_t outlen, const char *s, uint32_t max, uint32_t off)
{
    char name[96];
    uint32_t n = 0;
    if (*s == '_' && max > 1) {
        s++;
        max--;
    }
    while (n < sizeof(name) - 1 && n < max && s[n])
        name[n] = s[n], n++;
    name[n] = 0;
    if (off)
        k_snprintf(out, outlen, "%s+%x", name, (unsigned)off);
    else
        k_snprintf(out, outlen, "%s", name);
}

int dsc_symbolize(const struct dsc *d, uint32_t addr, char *out, uint32_t outlen)
{
    uint32_t a = (addr & ~1u) - d->slide;
    if (a < d->text_lo || a >= d->text_hi)
        return -1;
    const struct dsc_image *m = find_image(d, a);
    if (!m) {
        k_snprintf(out, outlen, "cache+%x", (unsigned)(a - d->text_lo));
        return 0;
    }
    struct best b = { 0, NULL, 0 };
    /* The image's own table: exported symbols (LC_DYSYMTAB's external range). */
    uint32_t ncmds = le32(d->map + m->hdr + 16), cmd_off = m->hdr + 28;
    uint32_t symoff = 0, nsyms = 0, stroff = 0, strsize = 0, iext = 0, next = 0;
    int have_dysym = 0;
    for (uint32_t c = 0; c < ncmds && in_file(d, cmd_off, 8); c++) {
        uint32_t cmd = le32(d->map + cmd_off), csz = le32(d->map + cmd_off + 4);
        if (csz < 8 || !in_file(d, cmd_off, csz))
            break;
        if (cmd == LC_SYMTAB && csz >= 24) {
            symoff = le32(d->map + cmd_off + 8);
            nsyms = le32(d->map + cmd_off + 12);
            stroff = le32(d->map + cmd_off + 16);
            strsize = le32(d->map + cmd_off + 20);
        } else if (cmd == LC_DYSYMTAB && csz >= 80) {
            iext = le32(d->map + cmd_off + 16);
            next = le32(d->map + cmd_off + 20);
            have_dysym = 1;
        }
        cmd_off += csz;
    }
    if (nsyms && in_file(d, symoff, nsyms * NLIST_SIZE) && in_file(d, stroff, strsize)) {
        uint32_t first = 0, count = nsyms;
        if (have_dysym && iext <= nsyms && next <= nsyms - iext)
            first = iext, count = next;
        scan_nlist(d, symoff + first * NLIST_SIZE, count, stroff, strsize, a, m->start, &b);
    }
    /* The cache's local symbols for this image. */
    if (d->ls) {
        for (uint32_t i = 0; i < d->ls_entries_count; i++) {
            const uint8_t *e = d->map + d->ls_entries + i * 12;
            if (le32(e) != m->hdr)
                continue;
            uint32_t start = le32(e + 4), count = le32(e + 8);
            if (start <= d->ls_nlist_count && count <= d->ls_nlist_count - start)
                scan_nlist(d, d->ls_nlist + start * NLIST_SIZE, count, d->ls_strings, d->ls_strings_size, a,
                           m->start, &b);
            break;
        }
    }
    if (b.name) {
        put_name(out, outlen, b.name, b.name_max, a - b.value);
        return 0;
    }
    /* No symbol: the image's file name. */
    const char *path = "?";
    uint32_t max = 1;
    if (m->path < d->size) {
        path = (const char *)d->map + m->path;
        max = d->size - m->path;
        const char *slash = path;
        for (uint32_t i = 0; i < max && path[i]; i++)
            if (path[i] == '/')
                slash = path + i + 1;
        max -= (uint32_t)(slash - path);
        path = slash;
    }
    char name[48];
    uint32_t n = 0;
    while (n < sizeof(name) - 1 && n < max && path[n])
        name[n] = path[n], n++;
    name[n] = 0;
    k_snprintf(out, outlen, "%s+%x", name, (unsigned)(a - m->start));
    return 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

uint32_t ks_init(struct ksyms *k, const char *text, uint32_t len, struct ksym *sym, uint32_t max)
{
    k->text = text;
    k->len = len;
    k->sym = sym;
    k->n = 0;
    uint32_t i = 0;
    while (i < len && k->n < max) {
        uint32_t line = i, addr = 0;
        int digits = 0, h;
        while (i < len && (h = hexval(text[i])) >= 0)
            addr = (addr << 4) | (uint32_t)h, i++, digits++;
        /* "ADDR T _name": text symbols only (the frames are code addresses). */
        if (digits == 8 && i + 3 < len && text[i] == ' ' && (text[i + 1] == 'T' || text[i + 1] == 't') &&
            text[i + 2] == ' ') {
            sym[k->n].addr = addr;
            sym[k->n].name = i + 3;
            if (k->n == 0 || sym[k->n - 1].addr <= addr)
                k->n++;
        }
        (void)line;
        while (i < len && text[i] != '\n')
            i++;
        i++;
    }
    return k->n;
}

int ks_symbolize(const struct ksyms *k, uint32_t addr, uint32_t max_off, char *out, uint32_t outlen)
{
    uint32_t a = addr & ~1u, lo = 0, hi = k->n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (k->sym[mid].addr <= a)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0 || a - k->sym[lo - 1].addr > max_off)
        return -1;
    const struct ksym *s = &k->sym[lo - 1];
    uint32_t n = 0;
    while (s->name + n < k->len && k->text[s->name + n] != '\n')
        n++;
    put_name(out, outlen, k->text + s->name, n, a - s->addr);
    return 0;
}
