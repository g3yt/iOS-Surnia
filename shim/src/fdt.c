/*
 * Flattened device tree reader for the tree LK hands over in r2.
 *
 * Portable and bounds-checked: the same code runs in the host tests
 * against synthetic trees shaped like the msm8916 downstream (3.10) and
 * mainline trees. All loads are byte-wide (see lib.c).
 */
#include "fdt.h"
#include "lib.h"

#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE   2u
#define FDT_PROP       3u
#define FDT_NOP        4u
#define FDT_END        9u

static uint32_t align4(uint32_t v) { return (v + 3u) & ~3u; }

int fdt_open(struct fdt *f, const void *blob, uint32_t max_size)
{
    const uint8_t *b = (const uint8_t *)blob;

    if (!b || max_size < 40)
        return -1;
    if (ld_be32(b) != FDT_MAGIC)
        return -2;
    uint32_t total = ld_be32(b + 4);
    if (total < 40 || total > max_size)
        return -3;
    uint32_t version = ld_be32(b + 20);
    uint32_t last_comp = ld_be32(b + 24);
    if (version < 16 || last_comp > 17)
        return -4;

    f->blob = b;
    f->totalsize = total;
    f->off_struct = ld_be32(b + 8);
    f->off_strings = ld_be32(b + 12);
    f->off_rsvmap = ld_be32(b + 16);
    f->size_strings = ld_be32(b + 32);
    f->size_struct = version >= 17 ? ld_be32(b + 36) : total - f->off_struct;

    if (f->off_struct > total || f->size_struct > total - f->off_struct)
        return -5;
    if (f->off_strings > total || f->size_strings > total - f->off_strings)
        return -6;
    if (f->off_rsvmap > total)
        return -7;
    return 0;
}

static int tag_at(const struct fdt *f, uint32_t off, uint32_t *tag)
{
    if (off + 4 > f->size_struct)
        return -1;
    *tag = ld_be32(f->blob + f->off_struct + off);
    return 0;
}

/* Offset just past a BEGIN_NODE header (token + padded name). */
static int node_body(const struct fdt *f, int node)
{
    uint32_t off = (uint32_t)node + 4;
    const uint8_t *s = f->blob + f->off_struct;
    while (off < f->size_struct && s[off])
        off++;
    if (off >= f->size_struct)
        return -1;
    return (int)align4(off + 1);
}

/* Offset of the next token after a PROP token at `off`. */
static int skip_prop(const struct fdt *f, uint32_t off)
{
    if (off + 12 > f->size_struct)
        return -1;
    uint32_t len = ld_be32(f->blob + f->off_struct + off + 4);
    if (len > f->size_struct - off - 12)
        return -1;
    return (int)align4(off + 12 + len);
}

/* Offset just past the END_NODE matching the node at `node`. */
static int skip_node(const struct fdt *f, int node)
{
    int off = node_body(f, node);
    int depth = 1;
    uint32_t tag;

    while (off >= 0 && depth > 0) {
        if (tag_at(f, (uint32_t)off, &tag))
            return -1;
        switch (tag) {
        case FDT_BEGIN_NODE:
            depth++;
            off = node_body(f, off);
            break;
        case FDT_END_NODE:
            depth--;
            off += 4;
            break;
        case FDT_PROP:
            off = skip_prop(f, (uint32_t)off);
            break;
        case FDT_NOP:
            off += 4;
            break;
        default:
            return -1;
        }
    }
    return off;
}

int fdt_root(const struct fdt *f)
{
    uint32_t off = 0, tag;
    while (!tag_at(f, off, &tag)) {
        if (tag == FDT_BEGIN_NODE)
            return (int)off;
        if (tag != FDT_NOP)
            return -1;
        off += 4;
    }
    return -1;
}

const char *fdt_node_name(const struct fdt *f, int node)
{
    if (node < 0 || node_body(f, node) < 0)
        return "";
    return (const char *)(f->blob + f->off_struct + (uint32_t)node + 4);
}

/* First BEGIN_NODE at or after `off` at the current depth, or -1 at END_NODE. */
static int next_node_from(const struct fdt *f, int off)
{
    uint32_t tag;
    while (off >= 0) {
        if (tag_at(f, (uint32_t)off, &tag))
            return -1;
        if (tag == FDT_BEGIN_NODE)
            return off;
        if (tag == FDT_PROP)
            off = skip_prop(f, (uint32_t)off);
        else if (tag == FDT_NOP)
            off += 4;
        else
            return -1;
    }
    return -1;
}

int fdt_first_child(const struct fdt *f, int node)
{
    if (node < 0)
        return -1;
    return next_node_from(f, node_body(f, node));
}

int fdt_next_sibling(const struct fdt *f, int node)
{
    if (node < 0)
        return -1;
    return next_node_from(f, skip_node(f, node));
}

static int name_matches(const char *node_name, const char *want)
{
    size_t n = k_strlen(want);
    return !k_strncmp(node_name, want, n) && (node_name[n] == '\0' || node_name[n] == '@');
}

int fdt_subnode(const struct fdt *f, int parent, const char *name)
{
    for (int c = fdt_first_child(f, parent); c >= 0; c = fdt_next_sibling(f, c))
        if (name_matches(fdt_node_name(f, c), name))
            return c;
    return -1;
}

const void *fdt_getprop(const struct fdt *f, int node, const char *name, uint32_t *len)
{
    if (node < 0)
        return 0;
    int off = node_body(f, node);
    uint32_t tag;

    while (off >= 0) {
        if (tag_at(f, (uint32_t)off, &tag))
            return 0;
        if (tag == FDT_NOP) {
            off += 4;
            continue;
        }
        if (tag != FDT_PROP)
            return 0; /* properties precede subnodes */
        const uint8_t *p = f->blob + f->off_struct + (uint32_t)off;
        uint32_t plen = ld_be32(p + 4);
        uint32_t nameoff = ld_be32(p + 8);
        int next = skip_prop(f, (uint32_t)off);
        if (next < 0 || nameoff >= f->size_strings)
            return 0;
        const char *pname = (const char *)(f->blob + f->off_strings + nameoff);
        /* The string must terminate inside the strings block. */
        uint32_t max = f->size_strings - nameoff;
        uint32_t i = 0;
        while (i < max && pname[i])
            i++;
        if (i < max && !k_strcmp(pname, name)) {
            if (len)
                *len = plen;
            return p + 12;
        }
        off = next;
    }
    return 0;
}

int fdt_getprop_num(const struct fdt *f, int node, const char *name, uint64_t *out)
{
    uint32_t len;
    const uint8_t *p = fdt_getprop(f, node, name, &len);
    if (!p)
        return 0;
    if (len == 4) {
        *out = ld_be32(p);
        return 1;
    }
    if (len == 8) {
        *out = ld_be64(p);
        return 1;
    }
    return 0;
}

int fdt_rsvmap_get(const struct fdt *f, int idx, uint64_t *addr, uint64_t *size)
{
    uint32_t off = f->off_rsvmap + (uint32_t)idx * 16u;
    if (idx < 0 || off + 16 > f->totalsize)
        return 0;
    *addr = ld_be64(f->blob + off);
    *size = ld_be64(f->blob + off + 8);
    return *addr || *size;
}

/* ---------------- dt_info extraction ---------------- */

static void copy_str(char *dst, uint32_t dstlen, const void *src, uint32_t srclen)
{
    const char *s = (const char *)src;
    uint32_t i = 0;
    if (!dstlen)
        return;
    for (; s && i + 1 < dstlen && i < srclen && s[i]; i++)
        dst[i] = s[i];
    dst[i] = '\0';
}

/*
 * The value of "key" (which ends in '=') in a kernel command line of len
 * bytes, up to the next space: searched in the whole property, so a value
 * past what bootargs keeps is still found. Empty if absent.
 */
static void cmdline_value(const char *s, uint32_t len, const char *key, char *dst, uint32_t dstlen)
{
    uint32_t klen = (uint32_t)k_strlen(key);
    dst[0] = '\0';
    for (uint32_t i = 0; i + klen <= len && s[i]; i++) {
        if ((i && s[i - 1] != ' ') || k_strncmp(s + i, key, klen))
            continue;
        uint32_t j = i + klen, n = 0;
        while (j < len && s[j] && s[j] != ' ' && n + 1 < dstlen)
            dst[n++] = s[j++];
        dst[n] = '\0';
        return;
    }
}

static uint32_t cells_of(const struct fdt *f, int node, const char *prop, uint32_t dflt)
{
    uint32_t len;
    const uint8_t *p = fdt_getprop(f, node, prop, &len);
    return (p && len == 4) ? ld_be32(p) : dflt;
}

static uint64_t read_cells(const uint8_t *p, uint32_t cells)
{
    uint64_t v = 0;
    for (uint32_t i = 0; i < cells; i++)
        v = (v << 32) | ld_be32(p + 4 * i);
    return v;
}

static int is_disabled(const struct fdt *f, int node)
{
    uint32_t len;
    const char *st = fdt_getprop(f, node, "status", &len);
    return st && len >= 4 && !k_strncmp(st, "disabled", 8);
}

/* Appends every (base,size) pair of node's "reg" to `arr`. */
static void add_regs(const struct fdt *f, int node, uint32_t ac, uint32_t sc,
                     struct mem_range *arr, int *n, int max, int *trunc,
                     const char *label)
{
    uint32_t len;
    const uint8_t *p = fdt_getprop(f, node, "reg", &len);
    uint32_t stride = 4 * (ac + sc);

    if (!p || !stride || ac > 2 || sc > 2)
        return;
    for (uint32_t off = 0; off + stride <= len; off += stride) {
        uint64_t size = read_cells(p + off + 4 * ac, sc);
        if (!size)
            continue;
        if (*n >= max) {
            if (trunc)
                *trunc = 1;
            return;
        }
        arr[*n].base = read_cells(p + off, ac);
        arr[*n].size = size;
        copy_str(arr[*n].label, sizeof(arr[*n].label), label, 0xFFFFFFFFu);
        (*n)++;
    }
}

static const char *node_label(const struct fdt *f, int node)
{
    uint32_t len;
    const char *l = fdt_getprop(f, node, "label", &len);
    return (l && len) ? l : fdt_node_name(f, node);
}

static void add_reserved_children(const struct fdt *f, int parent, struct dt_info *out,
                                  uint32_t ac_default, uint32_t sc_default)
{
    uint32_t ac = cells_of(f, parent, "#address-cells", ac_default);
    uint32_t sc = cells_of(f, parent, "#size-cells", sc_default);
    for (int c = fdt_first_child(f, parent); c >= 0; c = fdt_next_sibling(f, c)) {
        if (is_disabled(f, c))
            continue;
        int first = out->nrsv;
        add_regs(f, c, ac, sc, out->rsv, &out->nrsv, DT_MAX_RSV, &out->rsv_truncated,
                 node_label(f, c));
        /*
         * msm 3.10 trees declare some CMA pools with base 0 (secure_mem,
         * audio_mem, ...): Linux places them anywhere at boot. Nothing
         * owns that memory before Linux runs, so they are not reservations.
         */
        for (int i = first; i < out->nrsv;) {
            if (out->rsv[i].base == 0) {
                for (int j = i; j + 1 < out->nrsv; j++)
                    out->rsv[j] = out->rsv[j + 1];
                out->nrsv--;
                out->ndynamic++;
            } else {
                i++;
            }
        }
    }
}

int dt_parse(const void *blob, uint32_t max_size, struct dt_info *out)
{
    struct fdt f;
    int rc = fdt_open(&f, blob, max_size);
    k_memset(out, 0, sizeof(*out));
    if (rc)
        return rc;

    int root = fdt_root(&f);
    if (root < 0)
        return -10;

    uint32_t len;
    const void *p;
    if ((p = fdt_getprop(&f, root, "model", &len)))
        copy_str(out->model, sizeof(out->model), p, len);
    if ((p = fdt_getprop(&f, root, "compatible", &len)))
        copy_str(out->compatible, sizeof(out->compatible), p, len);
    if ((p = fdt_getprop(&f, root, "qcom,msm-id", &len)))
        for (uint32_t i = 0; i < 4 && 4 * i + 4 <= len; i++, out->n_msm_id++)
            out->msm_id[i] = ld_be32((const uint8_t *)p + 4 * i);
    if ((p = fdt_getprop(&f, root, "qcom,board-id", &len)))
        for (uint32_t i = 0; i < 4 && 4 * i + 4 <= len; i++, out->n_board_id++)
            out->board_id[i] = ld_be32((const uint8_t *)p + 4 * i);

    /* Devicetree spec defaults when the root omits them. */
    uint32_t ac = cells_of(&f, root, "#address-cells", 2);
    uint32_t sc = cells_of(&f, root, "#size-cells", 1);

    for (int c = fdt_first_child(&f, root); c >= 0; c = fdt_next_sibling(&f, c)) {
        const char *name = fdt_node_name(&f, c);
        uint32_t dl;
        const char *dt = fdt_getprop(&f, c, "device_type", &dl);
        int is_mem = name_matches(name, "memory") || (dt && dl >= 6 && !k_strncmp(dt, "memory", 6));

        if (is_mem) {
            /* RAM itself (LK rewrites this from the SMEM RAM partition table). */
            add_regs(&f, c, ac, sc, out->ram, &out->nram, DT_MAX_RAM, 0, "ram");
            /* msm 3.10 trees put the carve-outs (modem, splash, ...) under /memory. */
            add_reserved_children(&f, c, out, ac, sc);
        } else if (name_matches(name, "reserved-memory")) {
            add_reserved_children(&f, c, out, ac, sc);
        } else if (name_matches(name, "chosen")) {
            uint64_t v;
            if (fdt_getprop_num(&f, c, "linux,initrd-start", &v)) {
                out->initrd_start = v;
                if (fdt_getprop_num(&f, c, "linux,initrd-end", &v)) {
                    out->initrd_end = v;
                    out->has_initrd = out->initrd_end > out->initrd_start;
                }
            }
            if ((p = fdt_getprop(&f, c, "bootargs", &len))) {
                copy_str(out->bootargs, sizeof(out->bootargs), p, len);
                cmdline_value(p, len, "androidboot.serialno=", out->serialno, sizeof(out->serialno));
            }
        }
    }

    uint64_t a, s;
    for (int i = 0; fdt_rsvmap_get(&f, i, &a, &s) && i < 64; i++) {
        if (out->nrsv >= DT_MAX_RSV) {
            out->rsv_truncated = 1;
            break;
        }
        out->rsv[out->nrsv].base = a;
        out->rsv[out->nrsv].size = s;
        copy_str(out->rsv[out->nrsv].label, sizeof(out->rsv[0].label), "memreserve", 11);
        out->nrsv++;
    }
    return 0;
}
