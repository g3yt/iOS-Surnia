#!/usr/bin/env python3
"""Give apps on an iOS 6 root a 640x1136 ("-568h") launch image.

    tallapps.py ROOT [--dry-run]

iOS 6 runs an app letterboxed (320x480 points, black bars) when the app
ships a launch image but no "-568h" one; an app with no launch image at all
runs full height. The iPhone 4S root this port uses has every -568h image
stripped, so Settings (Default@2x~iphone.png) is letterboxed on surnia's
16:9 screen while Camera is not (2026-12-17).

For every ROOT/Applications/*.app/Default*@2x*.png without a -568h
counterpart this writes one: the 640x960 image (640x920 without the status
bar) made 176 rows taller (1136, or 1096) by
repeating a row band in the middle (the top 40% -- status and navigation
bars -- and the bottom 25% kept as they are). The name follows UIKit's
lookup: base + "-568h" + "@2x" + "~iphone" (e.g. Default-568h@2x~iphone.png).

Settings' wallpaper page too: on a tall screen its preview asks for frame
images only the iPhone 5 root has (OVERLAYS below) and takes its size from
them, so without them it was drawn 0x0 (2026-12-22).

Notification Center, the folder and app switcher and Weather too (PICTURES).

Apple's PNGs are "CgBI" (raw deflate, BGRA, premultiplied); this reads those
and plain PNGs and writes a plain RGBA PNG, which UIKit also loads.
Files are written with mode 0644; the caller (sd_update.sh, as root) owns
them. Nothing is overwritten. Python standard library only.
"""
import os
import re
import struct
import sys
import zlib

EXTRA = 1136 - 960   # rows a 4-inch screen adds (a 920-row image has no status bar)


def chunks(d):
    if d[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    p = 8
    while p + 8 <= len(d):
        n, t = struct.unpack(">I4s", d[p:p + 8])
        yield t, d[p + 8:p + 8 + n]
        p += 12 + n


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def unfilter(raw, w, h, bpp):
    stride = w * bpp
    out = bytearray(stride * h)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        ft = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        if ft == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif ft == 3:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 255
        elif ft == 4:
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                ul = prev[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + paeth(left, prev[i], ul)) & 255
        elif ft != 0:
            raise ValueError("bad filter %d" % ft)
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return out


def read_png(path):
    """(width, height, rows of RGBA bytes)"""
    d = open(path, "rb").read()
    cgbi, idat, ihdr, plte, trns = False, b"", None, b"", b""
    for t, body in chunks(d):
        if t == b"CgBI":
            cgbi = True
        elif t == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", body)
        elif t == b"IDAT":
            idat += body
        elif t == b"PLTE":
            plte = body
        elif t == b"tRNS":
            trns = body
    w, h, depth, ctype, _, _, interlace = ihdr
    if depth != 8 or interlace or ctype not in (0, 2, 3, 4, 6) or (cgbi and ctype not in (2, 6)):
        raise ValueError("unsupported PNG (depth %d, type %d, interlace %d)" % (depth, ctype, interlace))
    bpp = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(idat, -15) if cgbi else zlib.decompress(idat)
    px = unfilter(raw, w, h, bpp)
    rows = []
    for y in range(h):
        src = px[y * w * bpp:(y + 1) * w * bpp]
        row = bytearray(w * 4)
        for x in range(w):
            c = src[x * bpp:x * bpp + bpp]
            if cgbi:   # BGR(A), premultiplied
                b, g, r = c[0], c[1], c[2]
                a = c[3] if bpp == 4 else 255
                if 0 < a < 255:
                    r, g, b = (min(255, v * 255 // a) for v in (r, g, b))
            elif ctype in (0, 4):   # grey (and alpha)
                r = g = b = c[0]
                a = c[1] if ctype == 4 else 255
            elif ctype == 3:        # palette
                r, g, b = plte[3 * c[0]:3 * c[0] + 3]
                a = trns[c[0]] if c[0] < len(trns) else 255
            else:
                r, g, b = c[0], c[1], c[2]
                a = c[3] if bpp == 4 else 255
            row[x * 4:x * 4 + 4] = bytes((r, g, b, a))
        rows.append(bytes(row))
    return w, h, rows


def write_png(path, w, rows):
    raw = b"".join(b"\x00" + r for r in rows)

    def chunk(t, body):
        return struct.pack(">I", len(body)) + t + body + struct.pack(">I", zlib.crc32(t + body) & 0xFFFFFFFF)

    data = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, len(rows), 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))
    with open(path, "wb") as f:
        f.write(data)
    os.chmod(path, 0o644)


def stretch(rows, height):
    """Keep the top 40% and the bottom 25%; repeat the band between them."""
    h = len(rows)
    top, bottom = h * 2 // 5, h // 4
    mid = rows[top:h - bottom]
    need = height - top - bottom
    return rows[:top] + [mid[i * len(mid) // need] for i in range(need)] + rows[h - bottom:]


NAME = re.compile(r"^(Default[^@]*)@2x(~iphone)?\.png$")


PREVIEW = "System/Library/PreferenceBundles/Wallpaper.bundle"
OVERLAYS = {   # 226x328 (a 206x309 screen in a frame) -> 226x384 (206x365)
    "homeScreenFrameOverlay@2x.png": "homeScreenFrameOverlay_2only_-568h@2x~iphone.png",
    "lockScreenOverlay@2x~iphone.png": "lockScreenOverlay_2only_-568h@2x~iphone.png",
}


def overlays(root, dry):
    d = os.path.join(root, PREVIEW)
    for src, tall in OVERLAYS.items():
        a, b = os.path.join(d, src), os.path.join(d, tall)
        if os.path.exists(b) or not os.path.exists(a):
            continue
        w, h, rows = read_png(a)
        if (w, h) != (226, 328):
            print("tallapps: %s is %dx%d, skipped" % (a, w, h))
            continue
        if not dry:
            write_png(b, w, stretch(rows, 384))
        print("tallapps: %s/%s/%s" % ("would write " if dry else "", PREVIEW, tall))


# Pictures iOS asks for by a "-568h" name on a tall screen, that a 4S does not
# have (2026-12-22/23): Notification Center was see-through, Weather's cards black.
SB = "System/Library/CoreServices/SpringBoard.app"
PICTURES = (   # source, its size, the tall name, its size
    (SB, "BulletinListLinen@2x.png", (960, 960), ("BulletinListLinen-568h@2x.png",), (1136, 1136)),
    (SB, "FolderSwitcherBG@2x~iphone.png", (640, 720),
     ("FolderSwitcherBG-568h@2x~iphone.png", "FolderSwitcherBG-568h@2x.png"), (640, 896)),
    ("Applications/Weather.app", "day-glass@2x.png", (576, 750), ("day-glass-568h@2x.png",), (576, 926)),
    ("Applications/Weather.app", "night-glass@2x.png", (576, 750), ("night-glass-568h@2x.png",), (576, 926)),
)


def widen(rows, width):
    """More columns and rows by mirroring the picture at its edge: for cloth."""
    w = len(rows[0]) // 4
    rows = [r + b"".join(r[4 * (w - 1 - i):4 * (w - i)] for i in range(width - w)) for r in rows]
    return rows + rows[-1:-1 - (width - w):-1]


def card(rows, height):
    """Weather's card. The tall layout (BeltCityView) has the hours above the days, which
    start 236 pixels lower: the space above them grows, one day's row (74) goes."""
    top, day = 236, 74
    band = rows[140:top - 4]            # below the shine, above the first line
    need = 2 * top - 140 - 4
    grown = [band[i * len(band) // need] for i in range(need)]
    last = rows[top + 6 * day:]
    room = height - 2 * top - 5 * day
    foot = last[:30] + [last[30]] * (room - len(last)) + last[30:]
    return rows[:140] + grown + rows[top - 4:top + 5 * day] + foot


def pictures(root, dry):
    for d, src, size, names, tall in PICTURES:
        a = os.path.join(root, d, src)
        names = [n for n in names if not os.path.exists(os.path.join(root, d, n))]
        if not names or not os.path.exists(a):
            continue
        w, h, rows = read_png(a)
        if (w, h) != size:
            print("tallapps: %s is %dx%d, skipped" % (a, w, h))
            continue
        rows = widen(rows, tall[0]) if tall[0] != w else card(rows, tall[1]) if "glass" in src else stretch(rows, tall[1])
        for n in names:
            if not dry:
                write_png(os.path.join(root, d, n), tall[0], rows)
            print("tallapps: %s/%s/%s" % ("would write " if dry else "", d, n))


def plan(root):
    for app in sorted(os.listdir(os.path.join(root, "Applications"))):
        d = os.path.join(root, "Applications", app)
        if not app.endswith(".app") or not os.path.isdir(d):
            continue
        names = set(os.listdir(d))
        for n in sorted(names):
            m = NAME.match(n)
            if not m or m.group(1).endswith("-568h"):
                continue
            tall = "%s-568h@2x%s.png" % (m.group(1), m.group(2) or "")
            if tall not in names:
                yield os.path.join(d, n), os.path.join(d, tall)


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    dry = "--dry-run" in argv
    overlays(argv[1], dry)
    pictures(argv[1], dry)
    made = 0
    for src, dst in plan(argv[1]):
        try:
            w, h, rows = read_png(src)
        except (ValueError, KeyError, TypeError, IndexError, zlib.error) as e:
            print("tallapps: %s: %s, skipped" % (src, e))
            continue
        if w != 640 or h not in (960, 920):
            print("tallapps: %s is %dx%d, skipped" % (src, w, h))
            continue
        if not dry:
            write_png(dst, w, stretch(rows, h + EXTRA))
        print("tallapps: %s%s" % ("would write " if dry else "", dst[len(argv[1]):]))
        made += 1
    print("tallapps: %d launch image%s" % (made, "" if made == 1 else "s"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
