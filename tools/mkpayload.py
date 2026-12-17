#!/usr/bin/env python3
"""Build the surnia payload container (see shim/include/payload.h).

    mkpayload.py -o out/payload.bin config=payload/config build-info=out/build-info

The payload travels in the boot image's ramdisk slot; LK copies it to
ramdisk_addr and the shim finds it through /chosen linux,initrd-start/end.
"""
import argparse
import struct
import sys
import zlib

MAGIC = b"SRNPAYL1"
VERSION = 1
HDR_SIZE = 32
ENT_SIZE = 48
NAME_LEN = 32
ALIGN = 64
LZSS_MAGIC = b"SRNLZSS1"   # tools/host/lzss output; see shim/include/payload.h
F_LZSS = 0x100
LZMA_MAGIC = b"SRNLZMA1"   # tools/host/lzmapack output
F_LZMA = 0x200


def build(entries):
    """entries: list of (name, bytes, flags). Returns the container bytes."""
    names = set()
    for name, _, _ in entries:
        raw = name.encode("ascii")
        if not raw or len(raw) > NAME_LEN:
            raise ValueError(f"bad entry name {name!r} (1..{NAME_LEN} ASCII bytes)")
        if name in names:
            raise ValueError(f"duplicate entry {name!r}")
        names.add(name)

    def align(n):
        return (n + ALIGN - 1) // ALIGN * ALIGN

    table_end = HDR_SIZE + ENT_SIZE * len(entries)
    pos = align(table_end)
    layout = []
    for name, data, flags in entries:
        layout.append((name, pos, data, flags))
        pos = align(pos + len(data))
    total = pos

    table = b"".join(struct.pack("<32sIIII", name.encode("ascii"), off, len(data),
                                 zlib.crc32(data) & 0xFFFFFFFF, flags)
                     for name, off, data, flags in layout)
    hdr = struct.pack("<8sIIII8x", MAGIC, VERSION, len(entries), total,
                      zlib.crc32(table) & 0xFFFFFFFF)
    out = bytearray(total)
    out[0:HDR_SIZE] = hdr
    out[HDR_SIZE:table_end] = table
    for _, off, data, _ in layout:
        out[off:off + len(data)] = data
    return bytes(out)


def parse(blob):
    """Inverse of build(), for tests and `surnia_bootimg.py info`."""
    magic, ver, count, total, tcrc = struct.unpack_from("<8sIIII", blob, 0)
    if magic != MAGIC or ver != VERSION:
        raise ValueError("not a surnia payload")
    table = blob[HDR_SIZE:HDR_SIZE + ENT_SIZE * count]
    if zlib.crc32(table) & 0xFFFFFFFF != tcrc:
        raise ValueError("payload table CRC mismatch")
    out = []
    for i in range(count):
        name, off, size, crc, flags = struct.unpack_from("<32sIIII", table, i * ENT_SIZE)
        data = blob[off:off + size]
        out.append((name.rstrip(b"\0").decode("ascii"), data, flags,
                    zlib.crc32(data) & 0xFFFFFFFF == crc))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("entries", nargs="+", metavar="name=path")
    args = ap.parse_args(argv)

    entries = []
    for spec in args.entries:
        name, sep, path = spec.partition("=")
        if not sep:
            ap.error(f"expected name=path, got {spec!r}")
        with open(path, "rb") as f:
            data = f.read()
        entries.append((name, data, F_LZSS if data[:8] == LZSS_MAGIC else F_LZMA if data[:8] == LZMA_MAGIC else 0))
    blob = build(entries)
    with open(args.output, "wb") as f:
        f.write(blob)
    print(f"payload: {len(entries)} entries, {len(blob)} bytes -> {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
