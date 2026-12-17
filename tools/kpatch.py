#!/usr/bin/env python3
"""Apply a checked patch list to a 32-bit Mach-O kernelcache.

    kpatch.py PATCHES.kpatch IN.macho -o OUT.macho

Each patch line is "<vmaddr> <expected> <new> [comment]" (hex words, little
endian). The vmaddr is translated through the Mach-O LC_SEGMENT file offsets.
Every expected word must match before anything is written: a patch list made
for another build fails loudly instead of corrupting the kernel.
"""
import argparse
import struct
import sys

MH_MAGIC = 0xFEEDFACE
LC_SEGMENT = 0x1


def segments(blob):
    magic, _cpu, _sub, _ft, ncmds, _sz, _fl = struct.unpack_from("<7I", blob, 0)
    if magic != MH_MAGIC:
        raise ValueError("not a 32-bit Mach-O")
    off, segs = 28, []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", blob, off)
        if cmd == LC_SEGMENT:
            name = blob[off + 8:off + 24].split(b"\0")[0].decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4I", blob, off + 24)
            segs.append((name, vmaddr, vmsize, fileoff, filesize))
        off += size
    return segs


def va_to_off(segs, va):
    for name, vmaddr, _vmsize, fileoff, filesize in segs:
        if filesize and vmaddr <= va and va + 4 <= vmaddr + filesize:
            return fileoff + (va - vmaddr)
    raise ValueError(f"{va:#x} is not in any file-backed segment")


def load_patches(path):
    out = []
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split(None, 3)
            if len(parts) < 3:
                raise ValueError(f"{path}:{n}: need <vmaddr> <expected> <new>")
            out.append((int(parts[0], 16), int(parts[1], 16), int(parts[2], 16),
                        parts[3] if len(parts) > 3 else "", n))
    return out


def apply(blob, patches):
    blob = bytearray(blob)
    segs = segments(blob)
    located = []
    for va, old, new, why, n in patches:
        off = va_to_off(segs, va)
        cur = struct.unpack_from("<I", blob, off)[0]
        if cur != old:
            raise ValueError(f"line {n}: {va:#x} holds {cur:08x}, expected {old:08x} ({why})")
        located.append((off, new))
    for off, new in located:
        struct.pack_into("<I", blob, off, new)
    return bytes(blob)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("patches")
    ap.add_argument("kernel")
    ap.add_argument("-o", "--output", required=True)
    args = ap.parse_args(argv)
    with open(args.kernel, "rb") as f:
        blob = f.read()
    patches = load_patches(args.patches)
    try:
        out = apply(blob, patches)
    except ValueError as e:
        raise SystemExit(f"kpatch: {e}")
    with open(args.output, "wb") as f:
        f.write(out)
    print(f"kpatch: {len(patches)} patches applied -> {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
