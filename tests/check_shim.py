#!/usr/bin/env python3
"""Static checks on the built shim: check_shim.py shim.elf shim.bin 0x80008000

What LK and the CPU will see, checked before anything goes near the phone:
  - the zImage-style header LK parses (magic at 0x24, size at 0x2c)
  - the marker tools/surnia_bootimg.py requires, and no "ARMd" at 0x38
    (LK would take that for an arm64 Image and switch to AArch64)
  - ELF entry = link address = the boot image's kernel_addr
  - no VFP/NEON instructions (the FPU is off) and nothing objdump cannot
    decode as ARMv7
  - the vector table is 32-byte aligned (VBAR requirement)
"""
import re
import struct
import subprocess
import sys


def main():
    elf, binf, base = sys.argv[1], sys.argv[2], int(sys.argv[3], 0)
    blob = open(binf, "rb").read()
    errors = []

    magic, start, end = struct.unpack_from("<III", blob, 0x24)
    if magic != 0x016F2818:
        errors.append(f"zImage magic at 0x24 is {magic:#x}")
    if start != 0 or end != len(blob):
        errors.append(f"zImage start/end {start:#x}/{end:#x}, file is {len(blob):#x} bytes")
    if blob[0x34:0x3C] != b"SRNSHIM1":
        errors.append("SRNSHIM1 marker missing at 0x34")
    if blob[0x38:0x3C] == b"ARMd":
        errors.append("0x38 reads ARMd: LK would boot this as arm64")
    if struct.unpack_from("<I", blob, 0x20)[0] >> 24 != 0xEA:
        errors.append("no branch at 0x20")

    hdr = open(elf, "rb").read(0x34)
    entry = struct.unpack_from("<I", hdr, 0x18)[0]
    if entry != base:
        errors.append(f"ELF entry {entry:#x} != SHIM_BASE {base:#x}")

    nm = subprocess.run(["arm-none-eabi-nm", elf], capture_output=True, text=True, check=True).stdout
    syms = {m.group(2): int(m.group(1), 16) for m in re.finditer(r"^([0-9a-f]+) \w (\S+)$", nm, re.M)}
    if syms.get("vectors", 1) % 32:
        errors.append(f"vectors at {syms.get('vectors', 0):#x} is not 32-byte aligned")
    if syms.get("__image_size") != len(blob):
        errors.append(f"__image_size {syms.get('__image_size', 0):#x} != bin size {len(blob):#x}")

    dis = subprocess.run(["arm-none-eabi-objdump", "-d", elf], capture_output=True, text=True, check=True).stdout
    fp = [l for l in dis.splitlines()
          if re.search(r"\t(v[a-z]{2,}[\w.]*|fmrx|fmxr|fldm\w*|fstm\w*)\s", l)]
    if fp:
        errors.append(f"{len(fp)} VFP/NEON instructions, e.g. {fp[0].strip()}")
    undef = [l for l in dis.splitlines() if "UNDEFINED" in l]
    if undef:
        errors.append(f"{len(undef)} undecodable instructions, e.g. {undef[0].strip()}")

    if errors:
        for e in errors:
            print("check_shim: " + e)
        return 1
    print(f"check_shim: ok ({len(blob)} bytes, entry {entry:#x}, vectors {syms['vectors']:#x})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
