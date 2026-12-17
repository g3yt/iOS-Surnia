#include "adt.h"
#include "lib.h"

#define ADT_MAX_DEPTH 16

static uint32_t align4(uint32_t n)
{
    return (n + 3u) & ~3u;
}

/* End offset of the node at off, or a negative error. */
static int64_t skip_node(const uint8_t *b, uint32_t avail, uint32_t off, int depth)
{
    if (depth > ADT_MAX_DEPTH)
        return ADT_EDEPTH;
    if (avail < 8 || off > avail - 8)
        return ADT_EBOUNDS;
    uint32_t nprops = ld_le32(b + off), nchildren = ld_le32(b + off + 4);
    off += 8;
    for (uint32_t i = 0; i < nprops; i++) {
        if (off > avail || avail - off < ADT_NAME_LEN + 4)
            return ADT_EBOUNDS;
        uint32_t len = ld_le32(b + off + ADT_NAME_LEN) & ~ADT_PLACEHOLDER;
        uint32_t next = off + ADT_NAME_LEN + 4;
        if (len > avail - next || align4(len) > avail - next + 3)
            return ADT_EBOUNDS;
        off = next + align4(len);
    }
    for (uint32_t i = 0; i < nchildren; i++) {
        int64_t e = skip_node(b, avail, off, depth + 1);
        if (e < 0)
            return e;
        off = (uint32_t)e;
    }
    return off;
}

int adt_open(struct adt *a, void *blob, uint32_t avail)
{
    a->base = blob;
    a->size = 0;
    int64_t e = skip_node(blob, avail, 0, 0);
    if (e < 0)
        return (int)e;
    if (e > avail)
        return ADT_EBOUNDS;
    a->size = (uint32_t)e;
    return 0;
}

static int name_eq(const uint8_t *field, const char *name)
{
    uint32_t i = 0;
    for (; i < ADT_NAME_LEN && name[i]; i++)
        if (field[i] != (uint8_t)name[i])
            return 0;
    return i < ADT_NAME_LEN ? field[i] == 0 : name[i] == 0;
}

int adt_prop(const struct adt *a, int node, const char *name)
{
    if (node < 0)
        return ADT_ENOENT;
    uint32_t off = (uint32_t)node;
    uint32_t nprops = ld_le32(a->base + off);
    off += 8;
    for (uint32_t i = 0; i < nprops; i++) {
        if (name_eq(a->base + off, name))
            return (int)off;
        uint32_t len = ld_le32(a->base + off + ADT_NAME_LEN) & ~ADT_PLACEHOLDER;
        off += ADT_NAME_LEN + 4 + align4(len);
    }
    return ADT_ENOENT;
}

uint32_t adt_prop_len(const struct adt *a, int prop)
{
    return ld_le32(a->base + prop + ADT_NAME_LEN) & ~ADT_PLACEHOLDER;
}

uint8_t *adt_prop_value(const struct adt *a, int prop)
{
    return a->base + prop + ADT_NAME_LEN + 4;
}

/* Does the node's "name" property equal [s, s+n)? */
static int node_named(const struct adt *a, int node, const char *s, uint32_t n)
{
    int p = adt_prop(a, node, "name");
    if (p < 0)
        return 0;
    uint32_t len = adt_prop_len(a, p);
    const uint8_t *v = adt_prop_value(a, p);
    if (len < n)
        return 0;
    for (uint32_t i = 0; i < n; i++)
        if (v[i] != (uint8_t)s[i])
            return 0;
    return len == n || v[n] == 0;
}

int adt_find(const struct adt *a, const char *path)
{
    int node = 0;
    const char *p = path;
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        const char *s = p;
        while (*p && *p != '/')
            p++;
        uint32_t n = (uint32_t)(p - s);

        uint32_t off = (uint32_t)node;
        uint32_t nprops = ld_le32(a->base + off), nchildren = ld_le32(a->base + off + 4);
        off += 8;
        for (uint32_t i = 0; i < nprops; i++)
            off += ADT_NAME_LEN + 4 + align4(ld_le32(a->base + off + ADT_NAME_LEN) & ~ADT_PLACEHOLDER);
        int found = -1;
        for (uint32_t i = 0; i < nchildren; i++) {
            if (node_named(a, (int)off, s, n)) {
                found = (int)off;
                break;
            }
            off = (uint32_t)skip_node(a->base, a->size, off, 0);
        }
        if (found < 0)
            return ADT_ENOENT;
        node = found;
    }
    return node;
}

int adt_set(struct adt *a, int node, const char *name, const void *v, uint32_t n)
{
    int p = adt_prop(a, node, name);
    if (p < 0)
        return p;
    uint32_t len = adt_prop_len(a, p);
    if (n > len)
        return ADT_ESIZE;
    uint8_t *dst = adt_prop_value(a, p);
    const uint8_t *src = v;
    for (uint32_t i = 0; i < len; i++)
        dst[i] = i < n ? src[i] : 0;
    return 0;
}

int adt_set_u32(struct adt *a, int node, const char *name, uint32_t v)
{
    uint8_t b[4];
    st_le32(b, v);
    return adt_set(a, node, name, b, 4);
}

int adt_set_u32x2(struct adt *a, int node, const char *name, uint32_t v0, uint32_t v1)
{
    uint8_t b[8];
    st_le32(b, v0);
    st_le32(b + 4, v1);
    return adt_set(a, node, name, b, 8);
}

int adt_rename(struct adt *a, int node, const char *old_name, const char *new_name)
{
    int p = adt_prop(a, node, old_name);
    if (p < 0)
        return p;
    uint32_t n = (uint32_t)k_strlen(new_name);
    if (n >= ADT_NAME_LEN)
        return ADT_ESIZE;
    uint8_t *f = a->base + p;
    for (uint32_t i = 0; i < ADT_NAME_LEN; i++)
        f[i] = i < n ? (uint8_t)new_name[i] : 0;
    st_le32(f + ADT_NAME_LEN, adt_prop_len(a, p));
    return 0;
}
