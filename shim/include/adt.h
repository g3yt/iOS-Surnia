/*
 * Apple flattened device tree (iOS 4-9), edited in place.
 *
 *   node:     u32 nprops, u32 nchildren, props..., children...
 *   property: char name[32], u32 length, value padded to 4 bytes
 *
 * Bit 31 of length marks an iBoot placeholder. Edits never change a
 * property's size, so the tree's layout (and every offset) stays valid;
 * this is how iBoot fills /chosen/memory-map and friends.
 */
#ifndef SURNIA_ADT_H
#define SURNIA_ADT_H
#include <stdint.h>

#define ADT_NAME_LEN 32u
#define ADT_PLACEHOLDER 0x80000000u

struct adt {
    uint8_t *base;
    uint32_t size;     /* bytes the tree actually occupies (set by adt_open) */
};

#define ADT_EBOUNDS  (-1)
#define ADT_EDEPTH   (-2)
#define ADT_ENOENT   (-3)
#define ADT_ESIZE    (-4)   /* value does not fit the property */

int adt_open(struct adt *a, void *blob, uint32_t avail);
/* Node offset for a path such as "/chosen/memory-map" ("/" = root). */
int adt_find(const struct adt *a, const char *path);
/* Offset of the property header (name field) in node, or ADT_ENOENT. */
int adt_prop(const struct adt *a, int node, const char *name);
uint32_t adt_prop_len(const struct adt *a, int prop);
uint8_t *adt_prop_value(const struct adt *a, int prop);

/* Write n bytes at the start of the value (rest zeroed); n <= length. */
int adt_set(struct adt *a, int node, const char *name, const void *v, uint32_t n);
int adt_set_u32(struct adt *a, int node, const char *name, uint32_t v);
int adt_set_u32x2(struct adt *a, int node, const char *name, uint32_t v0, uint32_t v1);
/* Rename a property (new name < 32 bytes); clears the placeholder bit. */
int adt_rename(struct adt *a, int node, const char *old_name, const char *new_name);

#endif
