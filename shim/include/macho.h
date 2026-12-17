/*
 * 32-bit Mach-O reader for the iOS kernelcache (MH_EXECUTE, CPU_TYPE_ARM).
 * Only what loading needs: file-backed segments and the LC_UNIXTHREAD pc.
 */
#ifndef SURNIA_MACHO_H
#define SURNIA_MACHO_H
#include <stdint.h>

#define MACHO_MAX_SEGS 16

struct macho_seg {
    char name[17];
    uint32_t vmaddr, vmsize;
    uint32_t fileoff, filesize;
};

struct macho_image {
    uint32_t nseg;                       /* segments with vmsize > 0 */
    struct macho_seg seg[MACHO_MAX_SEGS];
    uint32_t entry;                      /* LC_UNIXTHREAD pc (virtual) */
    uint32_t vm_lo, vm_hi;               /* span of all segments */
};

#define MACHO_EMAGIC   (-1)   /* not a 32-bit little-endian Mach-O */
#define MACHO_ECPU     (-2)   /* not ARM / not MH_EXECUTE */
#define MACHO_EBOUNDS  (-3)   /* a command or segment runs past the file */
#define MACHO_ENOENTRY (-4)   /* no ARM LC_UNIXTHREAD */
#define MACHO_ETOOMANY (-5)
#define MACHO_ENOSYM   (-6)   /* no LC_SYMTAB, or the name is not in it */

int macho_parse(const uint8_t *blob, uint32_t size, struct macho_image *out);
const char *macho_strerror(int rc);
/* The value of a symbol ("_kernproc") from LC_SYMTAB. */
int macho_symbol(const uint8_t *blob, uint32_t size, const char *name, uint32_t *value);

#endif
