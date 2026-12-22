#!/usr/bin/env python3
"""Cortex-A53 errata 826319, 827319, 824069, 819472, 855873: no plain cache cleans.

    a53clean.py KERNELCACHE [-o OUT] [--check]

On the early Cortex-A53 (surnia's is r0p0) a data cache clean can deadlock the
core or lose data; Linux (arm64 cpu_errata.c) turns every clean into a clean
and invalidate on such cores. This does the same to the kernelcache, the
kernel's own code and the port's hooks: in the executable sections, MCR p15,
0, Rt, c7, c10, {1,2} (DCCMVAC, DCCSW) and c7, c11, 1 (DCCMVAU) become c7,
c14, {1,2} (DCCIMVAC, DCCISW). Same length, same registers; memory ends up
the same, the line just leaves the cache. --check: fail if any is left.
"""
import struct
import sys


def sections(d):
    if struct.unpack_from('<I', d, 0)[0] != 0xfeedface:
        raise SystemExit('not a 32-bit Mach-O')
    o = 28
    for _ in range(struct.unpack_from('<I', d, 16)[0]):
        cmd, size = struct.unpack_from('<II', d, o)
        if cmd == 1:
            for k in range(struct.unpack_from('<I', d, o + 48)[0]):
                q = o + 56 + k * 68
                name = d[q:q + 16].rstrip(b'\0').decode()
                seg = d[q + 16:q + 32].rstrip(b'\0').decode()
                addr, ln, off = struct.unpack_from('<3I', d, q + 32)
                yield seg, name, addr, ln, off
        o += size


def find(d):
    """(file offset of the halfword or word holding CRm, address, was, thumb)."""
    for seg, name, addr, ln, off in sections(d):
        if name != '__text' or not off:
            continue
        for p in range(off, off + ln - 3, 2):
            lo, hi = struct.unpack_from('<HH', d, p)
            for thumb, v in ((True, lo << 16 | hi), (False, hi << 16 | lo)):
                if not thumb and (addr + p - off) & 3:
                    continue
                # MCR p15, 0, Rt, c7, CRm, op2, always; Rt not pc or sp
                if v & 0xffff0f10 != 0xee070f10 or (v >> 12 & 15) in (13, 15):
                    continue
                crm, op2 = v & 15, v >> 5 & 7
                if (crm, op2) in ((10, 1), (10, 2), (11, 1)):
                    yield (p + 2 if thumb else p), addr + p - off, (crm, op2), thumb


def main(argv):
    args = [a for a in argv[1:] if a != '--check']
    out = None
    if '-o' in args:
        i = args.index('-o')
        out = args[i + 1]
        del args[i:i + 2]
    if len(args) != 1:
        raise SystemExit(__doc__)
    with open(args[0], 'rb') as f:
        d = bytearray(f.read())
    hits = list(find(d))
    if '--check' in argv:
        if hits:
            raise SystemExit('a53clean: %d plain cleans left, first at %08x' % (len(hits), hits[0][1]))
        print('a53clean: none left')
        return
    for p, addr, was, thumb in hits:
        d[p] = d[p] & 0xf0 | 14
    if list(find(d)):
        raise SystemExit('a53clean: some cleans did not change')
    with open(out or args[0], 'wb') as f:
        f.write(d)
    print('a53clean: %d cache cleans made clean-and-invalidate' % len(hits))


if __name__ == '__main__':
    main(sys.argv)
