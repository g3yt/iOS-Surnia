#!/usr/bin/env python3
"""Pictures out of a log of gpu/test/cambench.c: campic.py LOG OUTDIR -> CAMF.png ..."""
import re
import struct
import sys
import zlib


def png(path, w, h, rgb):
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    rows = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                           chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def main():
    text = open(sys.argv[1], "rb").read().decode("latin1")
    for tag in ("CAMF", "CAMR", "CAMS"):
        lines = dict((int(n), d) for n, d in re.findall(tag + r":(\d{3}):([0-9a-f]+)", text))
        if not lines:
            continue
        out, chroma = bytearray(), "8" * 160
        for y in range(120):
            d = lines.get(y, "0" * 160).ljust(160, "0")
            if len(d) >= 320:
                chroma = d[160:320]
            row = bytearray()
            for x in range(160):
                v = int(d[x], 16) * 17
                cb, cr = (int(chroma[x // 2 * 2 + k], 16) * 16 + 8 - 128 for k in (0, 1))
                for c in (v + 1.402 * cr, v - 0.344 * cb - 0.714 * cr, v + 1.772 * cb):
                    row += bytes([max(0, min(255, int(c)))]) * 1
            wide = b"".join(bytes(row[i:i + 3]) * 4 for i in range(0, len(row), 3))
            out += wide * 4
        png("%s/%s.png" % (sys.argv[2], tag), 640, 480, bytes(out))
        print(tag, len(lines), "rows")


main()
