#!/usr/bin/env python3
"""Pack the msmfb kext ELF (linked by kext/msmfb/kext.ld) into a prelinked kext.

    mkkext.py IN.elf OUT.macho OUT.json

OUT.macho is what goes into the kernelcache's __PRELINK_TEXT at the ELF's
link address: an MH_KEXT_BUNDLE for CPU_TYPE_ARM / ARM_V7, laid out like the
prelinked Apple kexts of iOS 6.1.3 (AppleH4PCLCD, IOMobileGraphicsFamily):

  __TEXT  r-x  header page, then __text and __const (file offset 0)
  __DATA  rw-  __data, __mod_init_func (S_MOD_INIT_FUNC_POINTERS),
               __mod_term_func, __bss (zerofill, but inside the file image)

Offsets in the load commands are relative to the kext's first byte, and
each segment's file size equals its memory size, so the image is the
kext's memory exactly. There is no __LINKEDIT and no symbol table: the
kext is linked already, and OSKext only frees a __LINKEDIT when one exists.

kmod_info's address and size fields are filled in, as kextcache does.

OUT.json records what the kernelcache's info dictionary needs:
load address, size and the address of kmod_info.
"""
import hashlib
import json
import struct
import sys

PAGE = 0x1000
KMOD_INFO_SIZE = 168   # struct kmod_info (32-bit)
KMOD_ADDRESS = 0x94    # address, size, hdr_size
KMOD_START = 0xa0
MH_MAGIC = 0xFEEDFACE
CPU_TYPE_ARM = 12
CPU_SUBTYPE_ARM_V7 = 9
MH_KEXT_BUNDLE = 11
MH_NOUNDEFS = 0x1
LC_SEGMENT = 0x1
LC_UUID = 0x1B
S_REGULAR = 0x0
S_ZEROFILL = 0x1
S_CSTRING_LITERALS = 0x2
S_MOD_INIT_FUNC_POINTERS = 0x9
S_MOD_TERM_FUNC_POINTERS = 0xA
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400
VM_R, VM_W, VM_X = 1, 2, 4

# ELF section -> (segment, Mach-O section, flags, alignment log2)
SECTIONS = [
    (".text", "__TEXT", "__text", S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS, 2),
    (".rodata", "__TEXT", "__const", S_REGULAR, 2),
    (".data", "__DATA", "__data", S_REGULAR, 2),
    (".mod_init_func", "__DATA", "__mod_init_func", S_MOD_INIT_FUNC_POINTERS, 2),
    (".mod_term_func", "__DATA", "__mod_term_func", S_MOD_TERM_FUNC_POINTERS, 2),
    (".bss", "__DATA", "__bss", S_ZEROFILL, 2),
]


class Elf:
    def __init__(self, data):
        if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
            raise SystemExit("not a 32-bit little-endian ELF")
        (e_type, e_machine, _, _, _, e_shoff, _, _, _, _, e_shentsize, e_shnum,
         e_shstrndx) = struct.unpack_from("<HHIIIIIHHHHHH", data, 16)
        if e_machine != 40:
            raise SystemExit("not an ARM ELF")
        if e_type != 2:
            raise SystemExit("not a linked executable (ET_EXEC)")
        self.data = data
        raw = [struct.unpack_from("<IIIIIIIIII", data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
        strtab = raw[e_shstrndx]
        names = data[strtab[4]:strtab[4] + strtab[5]]
        self.sections = {}
        self.symtab = None
        for sh in raw:
            name = names[sh[0]:names.index(b"\0", sh[0])].decode()
            self.sections[name] = sh
            if sh[1] == 2:  # SHT_SYMTAB
                self.symtab = sh
        self.strtab_sh = raw[self.symtab[6]] if self.symtab else None
        self.rels = [n for n, sh in self.sections.items() if sh[1] in (4, 9)]

    def section(self, name):
        """(addr, size, bytes or None for NOBITS) or None."""
        sh = self.sections.get(name)
        if not sh or sh[5] == 0:
            return None
        addr, off, size = sh[3], sh[4], sh[5]
        if sh[1] == 8:  # SHT_NOBITS
            return addr, size, None
        return addr, size, self.data[off:off + size]

    def symbols(self):
        out = {}
        if not self.symtab:
            return out
        off, size, ent = self.symtab[4], self.symtab[5], self.symtab[9]
        so = self.strtab_sh[4]
        for i in range(size // ent):
            st_name, st_value, st_size, st_info, _, st_shndx = struct.unpack_from("<IIIBBH", self.data, off + i * ent)
            if st_name:
                n = self.data[so + st_name:self.data.index(b"\0", so + st_name)].decode()
                out[n] = (st_value, st_size, st_info, st_shndx)
        return out


def build(elf):
    syms = elf.symbols()
    for need in ("__kext_start", "__text_end", "__data_start", "__kext_end", "kmod_info"):
        if need not in syms:
            raise SystemExit("ELF lacks symbol %s (not linked with kext/msmfb/kext.ld?)" % need)
    if elf.rels:
        raise SystemExit("ELF has relocation sections %s: a prelinked kext must be fully linked" % elf.rels)
    base = syms["__kext_start"][0]
    data_start = syms["__data_start"][0]
    end = syms["__kext_end"][0]
    if base % PAGE or data_start % PAGE or end % PAGE:
        raise SystemExit("kext segments are not page aligned")
    text_end = syms["__text_end"][0]
    if text_end > data_start:
        raise SystemExit("__TEXT overlaps __DATA")

    image = bytearray(end - base)
    secs = {"__TEXT": [], "__DATA": []}
    for ename, seg, mname, flags, align in SECTIONS:
        s = elf.section(ename)
        if not s:
            continue
        addr, size, body = s
        lo, hi = (base, data_start) if seg == "__TEXT" else (data_start, end)
        if addr < lo or addr + size > hi:
            raise SystemExit("%s at %#x+%#x is outside %s" % (ename, addr, size, seg))
        if body is not None:
            image[addr - base:addr - base + size] = body
        off = 0 if flags == S_ZEROFILL else addr - base
        secs[seg].append((mname, seg, addr, size, off, align, flags))
    for name, sh in elf.sections.items():
        known = [s[0] for s in SECTIONS] + [".machheader"]
        if sh[2] & 2 and sh[5] and name not in known:  # SHF_ALLOC
            raise SystemExit("unexpected allocated ELF section %s" % name)
    if not any(s[0] == "__mod_init_func" for s in secs["__DATA"]):
        raise SystemExit("no .mod_init_func: the metaclasses would never be registered")

    # kmod_info's address and size, as kextcache fills them for every
    # prelinked kext (e.g. AppleARMPlatform: address = load address, size =
    # executable size, hdr_size 0). OSKext::initWithPrelinkedInfoDict takes
    # them as they are, and the kernel uses address as the kext's Mach-O
    # header (jettisonLinkeditSegment, backtraces, kext summaries): left 0,
    # loading the kext faulted at address 0x10 (run 53).
    ki = syms["kmod_info"][0]
    if not data_start <= ki <= end - KMOD_INFO_SIZE:
        raise SystemExit("kmod_info at %#x is not in __DATA" % ki)
    ko = ki - base
    if any(image[ko + KMOD_ADDRESS:ko + KMOD_ADDRESS + 12]):
        raise SystemExit("kmod_info address/size/hdr_size are already set")
    if not struct.unpack_from("<I", image, ko + KMOD_START)[0]:
        raise SystemExit("kmod_info has no start routine")
    struct.pack_into("<III", image, ko + KMOD_ADDRESS, base, end - base, 0)

    segs = [("__TEXT", base, data_start - base, VM_R | VM_X), ("__DATA", data_start, end - data_start, VM_R | VM_W)]
    cmds = []
    for name, va, size, prot in segs:
        body = b""
        for (mname, sname, addr, ssize, off, align, flags) in secs[name]:
            body += struct.pack("<16s16sIIIIIIIII", mname.encode(), sname.encode(), addr, ssize, off, align, 0, 0,
                                flags, 0, 0)
        n = len(secs[name])
        cmds.append(struct.pack("<II16sIIIIiiII", LC_SEGMENT, 56 + 68 * n, name.encode(), va, size, va - base, size,
                                prot, prot, n, 0) + body)
    uuid = hashlib.sha256(bytes(image[PAGE:])).digest()[:16]
    cmds.append(struct.pack("<II16s", LC_UUID, 24, uuid))
    lc = b"".join(cmds)
    header = struct.pack("<7I", MH_MAGIC, CPU_TYPE_ARM, CPU_SUBTYPE_ARM_V7, MH_KEXT_BUNDLE, len(cmds), len(lc),
                         MH_NOUNDEFS)
    if len(header) + len(lc) > PAGE:
        raise SystemExit("load commands do not fit the header page")
    if any(image[:PAGE]):
        raise SystemExit("something is linked into the header page")
    image[:len(header) + len(lc)] = header + lc
    info = {
        "load_addr": base,
        "size": end - base,
        "kmod_info": syms["kmod_info"][0],
        "uuid": uuid.hex(),
    }
    return bytes(image), info


def main(argv):
    if len(argv) != 4:
        raise SystemExit(__doc__)
    elf = Elf(open(argv[1], "rb").read())
    image, info = build(elf)
    open(argv[2], "wb").write(image)
    with open(argv[3], "w") as f:
        json.dump(info, f, indent=1)
        f.write("\n")
    print("kext: %d bytes at %#x, kmod_info %#x" % (len(image), info["load_addr"], info["kmod_info"]))


if __name__ == "__main__":
    main(sys.argv)
