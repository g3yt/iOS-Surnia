#!/usr/bin/env python3
"""Read the iOS 6 dyld_shared_cache_armv7 (old-format cache) on the Mac.

  dsc.py CACHE images [substr]        list images (address, path)
  dsc.py CACHE syms IMAGE [substr]    defined external symbols of one image
  dsc.py CACHE undef IMAGE [substr]   undefined (imported) symbols of one image
  dsc.py CACHE strings IMAGE substr   C strings in the image's __TEXT containing substr

IMAGE is a path suffix, e.g. IMGSGX543GLDriver. Read-only; nothing is written.
"""
import struct
import sys


class Cache:
    def __init__(self, path):
        self.f = open(path, 'rb')
        self.b = self.f.read()
        if not self.b.startswith(b'dyld_v1'):
            raise SystemExit('not a dyld shared cache')
        moff, mcnt, ioff, icnt = struct.unpack_from('<IIII', self.b, 16)
        self.maps = []
        for i in range(mcnt):
            addr, size, off, _mp, _ip = struct.unpack_from('<QQQII', self.b, moff + 32 * i)
            self.maps.append((addr, size, off))
        self.images = []
        for i in range(icnt):
            addr, _mt, _ino, poff, _pad = struct.unpack_from('<QQQII', self.b, ioff + 32 * i)
            path = self.b[poff:self.b.index(b'\0', poff)].decode()
            self.images.append((addr, path))

    def off(self, va):
        for addr, size, off in self.maps:
            if addr <= va < addr + size:
                return off + va - addr
        raise ValueError('va %x not mapped' % va)

    def find(self, suffix):
        hits = [im for im in self.images if im[1].endswith(suffix) or suffix in im[1].rsplit('/', 1)[-1]]
        if not hits:
            raise SystemExit('no image matching %s' % suffix)
        return hits[0]

    def macho(self, va):
        o = self.off(va)
        magic, _ct, _cs, _ft, ncmds, _sz, _fl = struct.unpack_from('<IiiIIII', self.b, o)
        if magic != 0xfeedface:
            raise SystemExit('bad magic %x' % magic)
        p = o + 28
        cmds = []
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', self.b, p)
            cmds.append((cmd, p, size))
            p += size
        return cmds

    def symtab(self, va):
        cmds = self.macho(va)
        st = next(c for c in cmds if c[0] == 0x2)
        symoff, nsyms, stroff, _strsize = struct.unpack_from('<IIII', self.b, st[1] + 8)
        dy = next((c for c in cmds if c[0] == 0xb), None)
        out = []
        if dy:
            f = struct.unpack_from('<18I', self.b, dy[1] + 8)
            ranges = {'ext': (f[2], f[3]), 'undef': (f[4], f[5])}
        else:
            ranges = {'ext': (0, nsyms), 'undef': (0, 0)}
        for kind, (first, n) in ranges.items():
            for i in range(first, first + n):
                strx, ntype, _sect, _desc, value = struct.unpack_from('<IBBhI', self.b, symoff + 12 * i)
                name = self.b[stroff + strx:self.b.index(b'\0', stroff + strx)].decode('latin1')
                out.append((kind, value, name))
        return out

    def text_strings(self, va, needle):
        cmds = self.macho(va)
        res = []
        for cmd, p, _size in cmds:
            if cmd != 0x1:
                continue
            segname = self.b[p + 8:p + 24].rstrip(b'\0')
            if segname != b'__TEXT':
                continue
            vmaddr, vmsize = struct.unpack_from('<II', self.b, p + 24)
            blob = self.b[self.off(vmaddr):self.off(vmaddr) + vmsize]
            for s in blob.split(b'\0'):
                if needle.encode() in s and len(s) < 300:
                    res.append(s.decode('latin1'))
        return res


def main(argv):
    if len(argv) < 3:
        raise SystemExit(__doc__)
    c = Cache(argv[1])
    op = argv[2]
    if op == 'images':
        sub = argv[3] if len(argv) > 3 else ''
        for addr, path in c.images:
            if sub in path:
                print('%08x %s' % (addr, path))
        return
    addr, path = c.find(argv[3])
    sub = argv[4] if len(argv) > 4 else ''
    print('# %s @ %08x' % (path, addr))
    if op in ('syms', 'undef'):
        want = 'ext' if op == 'syms' else 'undef'
        for kind, value, name in c.symtab(addr):
            if kind == want and sub in name:
                print('%08x %s' % (value, name) if want == 'ext' else name)
    elif op == 'strings':
        for s in dict.fromkeys(c.text_strings(addr, sub)):
            print(s)
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main(sys.argv)
