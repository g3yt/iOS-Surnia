#!/usr/bin/env python3
"""The picture the loader shows while iOS starts, from the user's own iOS files.

    bootlogo.py PICTURE.png OUT [--png PREVIEW.png]

PICTURE is iBoot's own logo (the restore image's applelogo img3, decrypted with
tools/img3.py: "iBootIm", LZSS, grey) or an 8-bit RGBA PNG, Apple's CgBI kind
too (raw deflate, BGRA, premultiplied). OUT is the payload entry
"logo" (shim/src/fb.c, fb_logo): "LOGO", width and height (16 bits, little
endian), then a byte a pixel, how bright it is on black. Apple's picture: OUT
stays out of the repository.
"""
import argparse
import struct
import sys
import zlib


def read_png(b):
    if b[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, cgbi, hdr = 8, b"", False, None
    while pos + 8 <= len(b):
        n, kind = struct.unpack_from(">I4s", b, pos)
        body = b[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b"CgBI":
            cgbi = True
        elif kind == b"IHDR":
            hdr = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat += body
    if not hdr or hdr[2:] != (8, 6, 0, 0, 0) or not 0 < hdr[0] <= 1024 or not 0 < hdr[1] <= 1024:
        raise ValueError(f"want 8-bit RGBA, not interlaced, at most 1024x1024: {hdr}")
    w, h = hdr[:2]
    raw = zlib.decompressobj(-15 if cgbi else 15).decompress(idat, (w * 4 + 1) * h)
    if len(raw) != (w * 4 + 1) * h:
        raise ValueError("picture data too short")
    rows, prev = [], bytearray(w * 4)
    for y in range(h):
        f, line = raw[y * (w * 4 + 1)], bytearray(raw[y * (w * 4 + 1) + 1:(y + 1) * (w * 4 + 1)])
        for i in range(w * 4):
            a, up, c = line[i - 4] if i >= 4 else 0, prev[i], prev[i - 4] if i >= 4 else 0
            if f == 4:
                p = a + up - c
                pa, pb, pc = abs(p - a), abs(p - up), abs(p - c)
                add = a if pa <= pb and pa <= pc else up if pb <= pc else c
            else:
                add = (0, a, up, (a + up) // 2)[f]
            line[i] = (line[i] + add) & 255
        rows.append(line)
        prev = line
    return w, h, rows, cgbi


def read_ibootim(b):
    """-> width, height, brightness. Grey pictures are two bytes a pixel: grey and transparency."""
    if b[:8] != b"iBootIm\0" or b[12:20] != b"sszlyerg":
        raise ValueError(f"not a grey LZSS iBootIm: {b[:20]!r}")
    w, h = struct.unpack_from("<HH", b, 20)
    if not 0 < w <= 1024 or not 0 < h <= 1024:
        raise ValueError(f"size {w}x{h}")
    want, src, i, out, ring, r, flags = w * h * 2, b[64:], 0, bytearray(), bytearray(b" " * 4096), 4078, 0
    while len(out) < want and i < len(src):
        flags >>= 1
        if not flags & 0x100:
            flags = src[i] | 0xFF00
            i += 1
        if flags & 1:
            run = src[i:i + 1]
            i += 1
        else:
            if i + 1 >= len(src):
                break
            at, n = src[i] | (src[i + 1] & 0xF0) << 4, (src[i + 1] & 15) + 3
            i += 2
            run = None
        for k in range(1 if run is not None else n):
            c = run[0] if run else ring[(at + k) & 4095]
            out.append(c)
            ring[r] = c
            r = (r + 1) & 4095
    if len(out) < want:
        raise ValueError("picture data too short")
    return w, h, out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("picture")
    ap.add_argument("out")
    ap.add_argument("--png")
    a = ap.parse_args()
    data = open(a.picture, "rb").read()
    grey, rows, cgbi = bytearray(), [], False
    if data[:7] == b"iBootIm":
        w, h, px = read_ibootim(data)
        grey = bytearray(px[i] * (255 - px[i + 1]) // 255 for i in range(0, w * h * 2, 2))
    else:
        w, h, rows, cgbi = read_png(data)
    for r in rows:
        for x in range(0, w * 4, 4):
            v = (r[x] + 2 * r[x + 1] + r[x + 2]) // 4
            grey.append(v if cgbi else v * r[x + 3] // 255)
    open(a.out, "wb").write(b"LOGO" + struct.pack("<HH", w, h) + grey)
    if a.png:
        def ch(k, d):
            return struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d))
        lines = b"".join(b"\0" + bytes(grey[y * w:(y + 1) * w]) for y in range(h))
        open(a.png, "wb").write(b"\x89PNG\r\n\x1a\n" + ch(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0)) +
                                ch(b"IDAT", zlib.compress(lines)) + ch(b"IEND", b""))
    print(f"{a.out}: {w}x{h}, brightest {max(grey)}")


if __name__ == "__main__":
    sys.exit(main())
