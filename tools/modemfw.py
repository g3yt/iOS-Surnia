#!/usr/bin/env python3
"""modemfw.py NON-HLOS.bin OUTDIR: the modem's firmware (mba.mbn, modem.mdt, modem.bNN) out of
the stock package's firmware partition, a sparse ext4 image. For docs/MODEM-PLAN.md; OUTDIR is
fw/modem, which is not in the repository. Run with python3 -I."""
import os
import re
import struct
import sys


def unsparse(d):
    if d[:4] != b"\x3a\xff\x26\xed":
        return d
    head, chead, bs, total, chunks = struct.unpack_from("<HHIII", d, 8)
    o, p = bytearray(), head
    for _ in range(chunks):
        kind, _, n, size = struct.unpack_from("<HHII", d, p)
        b = p + chead
        if kind == 0xCAC1:
            o += d[b:b + n * bs]
        elif kind == 0xCAC2:
            o += d[b:b + 4] * (n * bs // 4)
        elif kind == 0xCAC3:
            o += bytes(n * bs)
        p += size
    return bytes(o)


class Ext4:
    def __init__(self, d):
        s = 1024
        if struct.unpack_from("<H", d, s + 56)[0] != 0xEF53:
            sys.exit("not an ext4 image")
        self.d, self.bs = d, 1024 << struct.unpack_from("<I", d, s + 24)[0]
        self.ipg = struct.unpack_from("<I", d, s + 40)[0]
        self.isz = struct.unpack_from("<H", d, s + 88)[0]
        self.gdt = (struct.unpack_from("<I", d, s + 20)[0] + 1) * self.bs

    def extents(self, node):
        magic, n, _, depth = struct.unpack_from("<HHHH", node)
        if magic != 0xF30A:
            sys.exit("a file without extents")
        for i in range(n):
            e = node[12 + 12 * i:24 + 12 * i]
            if depth:
                b = struct.unpack_from("<I", e, 4)[0] * self.bs
                yield from self.extents(self.d[b:b + self.bs])
            else:
                yield struct.unpack("<IHHI", e)

    def read(self, ino):
        table = struct.unpack_from("<I", self.d, self.gdt + 32 * ((ino - 1) // self.ipg) + 8)[0]
        i = self.d[table * self.bs + (ino - 1) % self.ipg * self.isz:][:128]
        size = struct.unpack_from("<I", i, 4)[0]
        o = bytearray(size + self.bs)
        for block, n, _, start in self.extents(i[40:100]):
            o[block * self.bs:(block + n) * self.bs] = self.d[start * self.bs:(start + n) * self.bs]
        return bytes(o[:size])

    def walk(self, ino=2, path=""):
        d, p = self.read(ino), 0
        while p + 8 <= len(d):
            child, rec, nl, kind = struct.unpack_from("<IHBB", d, p)
            name = d[p + 8:p + 8 + nl].decode("latin1")
            if child and name not in (".", ".."):
                if kind == 2:
                    yield from self.walk(child, path + name + "/")
                elif kind == 1:
                    yield path + name, child
            p += rec


def main():
    fs = Ext4(unsparse(open(sys.argv[1], "rb").read()))
    os.makedirs(sys.argv[2], exist_ok=True)
    n = 0
    for path, ino in fs.walk():
        name = os.path.basename(path)
        if re.fullmatch(r"mba\.mbn|modem\.(mdt|b\d\d)", name):
            data = fs.read(ino)
            open(os.path.join(sys.argv[2], name), "wb").write(data)
            print(f"{len(data):9} {path}")
            n += 1
    if not n:
        sys.exit("no modem firmware in there")


if __name__ == "__main__":
    main()
