#include "macho.h"
#include "lib.h"

#define MH_MAGIC          0xFEEDFACEu
#define CPU_TYPE_ARM      12u
#define MH_EXECUTE        2u
#define LC_SEGMENT        0x1u
#define LC_UNIXTHREAD     0x5u
#define ARM_THREAD_STATE  1u
#define ARM_THREAD_COUNT  17u   /* r0-r12, sp, lr, pc, cpsr */

const char *macho_strerror(int rc)
{
    switch (rc) {
    case MACHO_EMAGIC: return "not a 32-bit Mach-O";
    case MACHO_ECPU: return "not an ARM executable";
    case MACHO_EBOUNDS: return "truncated or corrupt";
    case MACHO_ENOENTRY: return "no entry point";
    case MACHO_ETOOMANY: return "too many segments";
    case MACHO_ENOSYM: return "symbol not found";
    default: return "ok";
    }
}

int macho_parse(const uint8_t *b, uint32_t size, struct macho_image *out)
{
    k_memset(out, 0, sizeof(*out));
    if (size < 28 || ld_le32(b) != MH_MAGIC)
        return MACHO_EMAGIC;
    if (ld_le32(b + 4) != CPU_TYPE_ARM || ld_le32(b + 12) != MH_EXECUTE)
        return MACHO_ECPU;
    uint32_t ncmds = ld_le32(b + 16), sizeofcmds = ld_le32(b + 20);
    if (sizeofcmds > size - 28)
        return MACHO_EBOUNDS;

    int have_entry = 0;
    uint32_t off = 28, end = 28 + sizeofcmds;
    out->vm_lo = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (end - off < 8)
            return MACHO_EBOUNDS;
        uint32_t cmd = ld_le32(b + off), csz = ld_le32(b + off + 4);
        if (csz < 8 || csz > end - off)
            return MACHO_EBOUNDS;
        const uint8_t *c = b + off;
        if (cmd == LC_SEGMENT) {
            if (csz < 56)
                return MACHO_EBOUNDS;
            uint32_t vmaddr = ld_le32(c + 24), vmsize = ld_le32(c + 28);
            uint32_t fileoff = ld_le32(c + 32), filesize = ld_le32(c + 36);
            if (filesize > vmsize || fileoff > size || filesize > size - fileoff ||
                vmaddr + vmsize < vmaddr)
                return MACHO_EBOUNDS;
            if (vmsize) {
                if (out->nseg >= MACHO_MAX_SEGS)
                    return MACHO_ETOOMANY;
                struct macho_seg *s = &out->seg[out->nseg++];
                k_memcpy(s->name, c + 8, 16);
                s->name[16] = '\0';
                s->vmaddr = vmaddr;
                s->vmsize = vmsize;
                s->fileoff = fileoff;
                s->filesize = filesize;
                if (vmaddr < out->vm_lo)
                    out->vm_lo = vmaddr;
                if (vmaddr + vmsize > out->vm_hi)
                    out->vm_hi = vmaddr + vmsize;
            }
        } else if (cmd == LC_UNIXTHREAD) {
            /* flavor, count, then the state; several flavors may follow. */
            uint32_t p = 8;
            while (p + 8 <= csz) {
                uint32_t flavor = ld_le32(c + p), count = ld_le32(c + p + 4);
                if (count > (csz - p - 8) / 4)
                    return MACHO_EBOUNDS;
                if (flavor == ARM_THREAD_STATE && count >= ARM_THREAD_COUNT) {
                    out->entry = ld_le32(c + p + 8 + 15 * 4);
                    have_entry = 1;
                }
                p += 8 + count * 4;
            }
        }
        off += csz;
    }
    if (!out->nseg)
        return MACHO_EBOUNDS;
    if (!have_entry)
        return MACHO_ENOENTRY;
    return 0;
}

#define LC_SYMTAB 0x2u

int macho_symbol(const uint8_t *b, uint32_t size, const char *name, uint32_t *value)
{
    if (size < 28 || ld_le32(b) != MH_MAGIC)
        return MACHO_EMAGIC;
    uint32_t ncmds = ld_le32(b + 16), sizeofcmds = ld_le32(b + 20);
    if (sizeofcmds > size - 28)
        return MACHO_EBOUNDS;
    uint32_t off = 28, end = 28 + sizeofcmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (end - off < 8)
            return MACHO_EBOUNDS;
        uint32_t cmd = ld_le32(b + off), csz = ld_le32(b + off + 4);
        if (csz < 8 || csz > end - off)
            return MACHO_EBOUNDS;
        if (cmd == LC_SYMTAB) {
            if (csz < 24)
                return MACHO_EBOUNDS;
            uint32_t symoff = ld_le32(b + off + 8), nsyms = ld_le32(b + off + 12);
            uint32_t stroff = ld_le32(b + off + 16), strsize = ld_le32(b + off + 20);
            if (symoff > size || nsyms > (size - symoff) / 12 || stroff > size || strsize > size - stroff)
                return MACHO_EBOUNDS;
            uint32_t nlen = (uint32_t)k_strlen(name);
            for (uint32_t s = 0; s < nsyms; s++) {
                const uint8_t *nl = b + symoff + s * 12;
                uint32_t strx = ld_le32(nl);
                if (strx >= strsize || strsize - strx <= nlen)
                    continue;
                /* N_STAB entries (debug) are not symbols. */
                if (nl[4] & 0xE0u)
                    continue;
                const char *sn = (const char *)b + stroff + strx;
                if (!k_strncmp(sn, name, nlen) && sn[nlen] == '\0') {
                    *value = ld_le32(nl + 8);
                    return 0;
                }
            }
            return MACHO_ENOSYM;
        }
        off += csz;
    }
    return MACHO_ENOSYM;
}
