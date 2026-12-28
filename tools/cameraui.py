#!/usr/bin/env python3
"""The Camera app's 4-inch pictures, made on the card from its own 3.5-inch ones.

  cameraui.py ROOT [--remove]

On a 640x1136 screen PhotoLibrary uses a taller bar and a large round shutter
button ("..._2only_-568h@2x.png"). An iPhone 4S's iOS has none of those
pictures: the bar was black and the shutter button invisible (2026-12-27).
Sizes from the code: bar 96 points high, shutter 84 x 84 (+[PLCameraLarge
ShutterButton defaultFrame]); the switch and the picture well keep theirs.
Files that exist and were not made here are left alone.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tallapps import read_png, write_png  # noqa: E402

FRAMEWORK = "System/Library/PrivateFrameworks/PhotoLibrary.framework"
TALL = "_2only_-568h@2x.png"
LIST = "surnia-camera-pictures.txt"     # what was made here, for the next run and --remove


def scaled(w, rows, nw, nh):
    """Bilinear, RGBA, on premultiplied values: no dark fringes."""
    h, out = len(rows), []
    for y in range(nh):
        fy = min(max((y + 0.5) * h / nh - 0.5, 0), h - 1)
        y0 = int(fy)
        a, b, ty = rows[y0], rows[min(y0 + 1, h - 1)], fy - y0
        row = bytearray()
        for x in range(nw):
            fx = min(max((x + 0.5) * w / nw - 0.5, 0), w - 1)
            x0 = int(fx)
            x1, tx = min(x0 + 1, w - 1), fx - x0
            p = [(a, x0, (1 - tx) * (1 - ty)), (a, x1, tx * (1 - ty)), (b, x0, (1 - tx) * ty), (b, x1, tx * ty)]
            al = sum(r[4 * i + 3] * k for r, i, k in p)
            for c in range(3):
                row.append(min(255, round(sum(r[4 * i + c] * r[4 * i + 3] * k for r, i, k in p) / al)) if al else 0)
            row.append(min(255, round(al)))
        out.append(bytes(row))
    return nw, out


def disc(w, rows, size):
    """A round button with the shading of an oblong one's middle column."""
    h, mid, out = len(rows), w // 2, []
    solid = [y for y in range(h) if rows[y][4 * mid + 3] > 250]
    top, bottom = solid[0] + 3, solid[-1] - 3
    c, edge = size / 2, size / 2 - 1.5
    for y in range(size):
        t = min(max((y - 5) / (size - 11), 0), 1)
        s = rows[round(top + t * (bottom - top))][4 * mid:4 * mid + 3]
        row = bytearray()
        for x in range(size):
            r = ((x + 0.5 - c) ** 2 + (y + 0.5 - c) ** 2) ** 0.5
            inside = min(max(edge - r + 0.5, 0), 1)         # the outline, smooth
            face = min(max(edge - 3 - r + 0.5, 0), 1)       # a dark rim 3 pixels wide
            row += bytes(round(v * face + 38 * (1 - face)) for v in s) + bytes([round(255 * inside)])
        out.append(bytes(row))
    return size, out


def make(folder):
    def src(name):
        w, _, rows = read_png(os.path.join(folder, name + "@2x.png"))
        return w, rows

    def same(name):
        return src(name)

    def bigger(name, k):
        w, rows = src(name)
        return scaled(w, rows, round(w * k), round(len(rows) * k))

    def high(name, h):
        w, rows = src(name)
        return scaled(w, rows, w, h)

    big, icon = "PLCameraLargeShutterButton", 1.5
    yield "PLCameraButtonBarTall", lambda: high("PLCameraButtonBarSilver", 192)
    for new, old in (("", "ButtonSilver"), ("Pressed", "ButtonSilverPressed"), ("Video", "ButtonBlack"), ("VideoPressed", "ButtonBlackPressed"),
                     ("PanoOff", "ButtonSilver"), ("PanoOffPressed", "ButtonSilverPressed"), ("PanoOn", "SheetDoneButton"),
                     ("PanoOnPressed", "SheetDoneButtonPressed"), ("PanoOnBlank", "SheetDoneButton"),
                     ("PanoOnBlankPressed", "SheetDoneButtonPressed")):
        yield big + new, lambda old=old: disc(*src("PLCamera" + old), size=168)
    yield big + "Photo", lambda: bigger("PLCameraButtonIcon", icon)
    yield big + "PhotoLandscape", lambda: bigger("PLCameraButtonIconLandscape", icon)
    yield big + "RecordOff", lambda: bigger("PLCameraButtonRecordOff", icon)
    yield big + "RecordOn", lambda: bigger("PLCameraButtonRecordOn", icon)
    for new, old in (("PreviewWell", "PreviewWell"), ("PreviewWellVideo", "PreviewWell"), ("SwitchHandleTallVideo", "SwitchHandle"),
                     ("SwitchHandleTallVideoPressed", "SwitchHandlePressed"), ("SwitchPhotoIconVideo", "SwitchPhotoIcon"),
                     ("SwitchVideoIconVideo", "SwitchVideoIcon"), ("SwitchWellTallPhoto", "SwitchWell"),
                     ("SwitchWellTallVideo", "SwitchWell"), ("VideoStillCaptureIcon", "SwitchPhotoIcon"),
                     ("VideoStillCaptureIconPressed", "SwitchPhotoIcon"), ("SheetPanoButton", "SheetButton"),
                     ("SheetPanoButtonPressed", "SheetButtonPressed"), ("SheetPanoDoneButton", "SheetDoneButton"),
                     ("SheetPanoDoneButtonPressed", "SheetDoneButtonPressed")):
        yield "PLCamera" + new, lambda old=old: same("PLCamera" + old)
    yield "PLCameraClosedIrisSmall-Portrait", lambda: high("PLCameraClosedIrisSmall-Portrait", 1136)


def main():
    root = sys.argv[1]
    folder = os.path.join(root, FRAMEWORK)
    note = os.path.join(root, "private/var", LIST)
    ours = set(open(note).read().split()) if os.path.exists(note) else set()
    if "--remove" in sys.argv:
        for n in ours:
            if n.endswith(TALL) and "/" not in n and os.path.exists(os.path.join(folder, n)):
                os.remove(os.path.join(folder, n))
        if os.path.exists(note):
            os.remove(note)
        print("camera pictures: %d removed" % len(ours))
        return
    made = 0
    for name, draw in make(folder):
        path = os.path.join(folder, name + TALL)
        if os.path.exists(path):
            continue
        w, rows = draw()
        write_png(path, w, rows)
        os.chmod(path, 0o644)
        ours.add(name + TALL)
        made += 1
    with open(note, "w") as f:
        f.write("\n".join(sorted(ours)) + "\n")
    print("camera pictures for the tall screen: %d made, %d in all" % (made, len(ours)))


if __name__ == "__main__":
    main()
