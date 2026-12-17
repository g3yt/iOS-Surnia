#!/usr/bin/env python3
"""Pack a static ARM ELF (linked by mon/mon.ld) into an iOS 6 armv7 Mach-O executable.

    mkmacho.py IN.elf OUT

The output is MH_EXECUTE for CPU_TYPE_ARM / CPU_SUBTYPE_ARM_V7 with no dyld:
__PAGEZERO (0-0x4000, no access), __TEXT (0x4000: the header and load commands
on its first page, then the ELF's executable PT_LOAD, file offset 0), __DATA
(the writable PT_LOAD and its bss) and LC_UNIXTHREAD with the ELF entry point
as pc (ARM state; sp left 0 so the kernel builds the usual argc/argv stack).
Segments are page aligned in the file and in memory (4 KiB on iOS 6 armv7).
There is no code signature: the kernel must be booted to allow unsigned code
(see mon/main.c).
"""
import struct
import sys

PAGE = 0x1000
TEXT_VM = 0x4000
MH_MAGIC = 0xFEEDFACE
CPU_TYPE_ARM = 12
CPU_SUBTYPE_ARM_V7 = 9
MH_EXECUTE = 2
MH_NOUNDEFS = 0x1
LC_SEGMENT = 0x1
LC_UNIXTHREAD = 0x5
ARM_THREAD_STATE = 1
ARM_THREAD_STATE_COUNT = 17
VM_PROT_R, VM_PROT_W, VM_PROT_X = 1, 2, 4
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400
S_ZEROFILL = 0x1


def align(v, a=PAGE):
    return (v + a - 1) & ~(a - 1)


def read_elf(path):
    d = open(path, "rb").read()
    if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 1:
        raise SystemExit(f"{path}: not a 32-bit little-endian ELF")
    (e_type, e_machine, _ver, e_entry, e_phoff, _shoff, _flags, _ehsize, e_phentsize,
     e_phnum) = struct.unpack_from("<HHIIIIIHHH", d, 16)
    if e_machine != 40:
        raise SystemExit(f"{path}: not ARM")
    loads = []
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, p_flags, _align = struct.unpack_from(
            "<IIIIIIII", d, e_phoff + i * e_phentsize)
        if p_type == 1 and p_memsz:
            loads.append((p_vaddr, d[p_offset:p_offset + p_filesz], p_memsz, p_flags))
    return e_entry, loads


def segment(name, vmaddr, vmsize, fileoff, filesize, prot, sections=()):
    cmd = struct.pack("<II16sIIIIiiII", LC_SEGMENT, 56 + 68 * len(sections), name.encode(), vmaddr, vmsize,
                      fileoff, filesize, prot, prot, len(sections), 0)
    for sectname, addr, size, offset, flags in sections:
        cmd += struct.pack("<16s16sIIIIIIIII", sectname.encode(), name.encode(), addr, size, offset, 2, 0, 0,
                           flags, 0, 0)
    return cmd


def build(entry, loads):
    text = [l for l in loads if l[3] & 1]          # PF_X
    data = [l for l in loads if not l[3] & 1]
    if len(text) != 1 or len(data) > 1:
        raise SystemExit("expected one executable PT_LOAD and at most one writable one")
    tv, tbytes, tmem, _ = text[0]
    if tv != TEXT_VM + PAGE or tmem != len(tbytes):
        raise SystemExit(f"text must be linked at {TEXT_VM + PAGE:#x} with no bss")
    if entry & 1 or not tv <= entry < tv + tmem:
        raise SystemExit(f"entry {entry:#x} is not ARM code in the text")
    text_fsize = align(PAGE + len(tbytes))
    cmds = [segment("__PAGEZERO", 0, TEXT_VM, 0, 0, 0)]
    cmds.append(segment("__TEXT", TEXT_VM, text_fsize, 0, text_fsize, VM_PROT_R | VM_PROT_X,
                        [("__text", tv, len(tbytes), PAGE, S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)]))
    body = bytearray(text_fsize)
    body[PAGE:PAGE + len(tbytes)] = tbytes
    if data:
        dv, dbytes, dmem, _ = data[0]
        if dv & (PAGE - 1) or dv < TEXT_VM + text_fsize:
            raise SystemExit(f"data at {dv:#x} must start on a page after the text")
        dfile = align(len(dbytes)) if dbytes else 0
        secs = [("__data", dv, len(dbytes), text_fsize if dbytes else 0, 0)]
        if dmem > len(dbytes):
            secs.append(("__bss", dv + len(dbytes), dmem - len(dbytes), 0, S_ZEROFILL))
        cmds.append(segment("__DATA", dv, align(dmem), text_fsize if dfile else 0, dfile, VM_PROT_R | VM_PROT_W,
                            secs))
        body += dbytes + bytes(dfile - len(dbytes))
    state = [0] * ARM_THREAD_STATE_COUNT
    state[15] = entry                                  # pc; r0-r12, sp, lr, cpsr 0
    cmds.append(struct.pack("<IIII", LC_UNIXTHREAD, 16 + 4 * ARM_THREAD_STATE_COUNT, ARM_THREAD_STATE,
                            ARM_THREAD_STATE_COUNT) + struct.pack("<17I", *state))
    lc = b"".join(cmds)
    header = struct.pack("<IiiIIII", MH_MAGIC, CPU_TYPE_ARM, CPU_SUBTYPE_ARM_V7, MH_EXECUTE, len(cmds), len(lc),
                         MH_NOUNDEFS)
    if len(header) + len(lc) > PAGE:
        raise SystemExit("load commands do not fit in the first page")
    body[:len(header) + len(lc)] = header + lc
    return bytes(body)


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    entry, loads = read_elf(sys.argv[1])
    out = build(entry, loads)
    with open(sys.argv[2], "wb") as f:
        f.write(out)
    print(f"{sys.argv[2]}: {len(out)} bytes, entry {entry:#x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
